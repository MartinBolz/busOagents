#include "../include/LLMClient.h"

#include <curl/curl.h>

#include <memory>
#include <mutex>
#include <utility>

#include "../include/vendor/json.hpp"

using nlohmann::json;

namespace {

// RAII wrappers so every curl resource is freed on every exit path.
struct CurlHandleDeleter {
    void operator()(CURL* handle) const { curl_easy_cleanup(handle); }
};
using CurlHandle = std::unique_ptr<CURL, CurlHandleDeleter>;

struct CurlSlistDeleter {
    void operator()(curl_slist* list) const { curl_slist_free_all(list); }
};
using CurlHeaderList = std::unique_ptr<curl_slist, CurlSlistDeleter>;

// curl_global_init must run exactly once per process, before any handle
// is created; call_once makes that safe no matter how many clients exist.
void ensure_curl_initialized() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// libcurl hands the response body to us in chunks; append them to the
// std::string passed via userdata. Exceptions must never unwind through
// libcurl's C frames (that is undefined behavior), so an allocation failure
// is reported as a short count, which makes curl abort with a write error.
size_t write_body(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    try {
        out->append(data, size * nmemb);
    } catch (...) {
        return 0;
    }
    return size * nmemb;
}

// Keep error messages readable when a server returns a page of HTML.
std::string truncate_for_error(const std::string& text) {
    constexpr size_t kMaxLength = 200;
    if (text.size() <= kMaxLength) {
        return text;
    }
    return text.substr(0, kMaxLength) + "...";
}

} // namespace

LLMClient::LLMClient(LLMConfig config) : config_(std::move(config)) {
    ensure_curl_initialized();
}

std::string LLMClient::build_request_body(const std::string& model,
                                          const std::string& prompt) {
    json body = {
        {"model", model},
        {"messages", json::array({
            {{"role", "user"}, {"content", prompt}},
        })},
    };
    // error_handler_t::replace swaps invalid UTF-8 bytes for U+FFFD instead
    // of throwing; prompts are arbitrary caller bytes, not guaranteed UTF-8.
    return body.dump(-1, ' ', false, json::error_handler_t::replace);
}

LLMClient::Result LLMClient::parse_response(long http_status,
                                            const std::string& body) {
    Result result;

    if (http_status < 200 || http_status >= 300) {
        result.error = "HTTP " + std::to_string(http_status) + ": " +
                       truncate_for_error(body);
        return result;
    }

    // Non-throwing parse: a malformed body must never crash the bus.
    json parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded()) {
        result.error = "response was not valid JSON: " + truncate_for_error(body);
        return result;
    }

    const auto choices = parsed.find("choices");
    if (choices == parsed.end() || !choices->is_array() || choices->empty()) {
        result.error = "response had no choices: " + truncate_for_error(body);
        return result;
    }

    const json& first_choice = (*choices)[0];
    if (!first_choice.is_object()) {
        result.error = "response choice was not an object: " + truncate_for_error(body);
        return result;
    }

    const json& message = first_choice.value("message", json::object());
    if (!message.contains("content") || !message["content"].is_string()) {
        result.error = "response had no message content: " + truncate_for_error(body);
        return result;
    }

    result.ok = true;
    result.content = message["content"].get<std::string>();
    return result;
}

LLMClient::Result LLMClient::complete(const std::string& prompt) const {
    Result result;

    CurlHandle handle(curl_easy_init());
    if (!handle) {
        result.error = "failed to initialize curl handle";
        return result;
    }

    const std::string url = config_.base_url + "/chat/completions";
    const std::string body = build_request_body(config_.model, prompt);

    CurlHeaderList headers(
        curl_slist_append(nullptr, "Content-Type: application/json"));
    if (!headers) {
        result.error = "failed to build request headers";
        return result;
    }
    if (!config_.api_key.empty()) {
        const std::string auth = "Authorization: Bearer " + config_.api_key;
        // On failure curl_slist_append returns nullptr and leaves the input
        // list intact, which `headers` still owns — never send the request
        // with the Authorization header silently missing.
        curl_slist* extended = curl_slist_append(headers.get(), auth.c_str());
        if (!extended) {
            result.error = "failed to build request headers";
            return result;
        }
        headers.release();
        headers.reset(extended);
    }

    std::string response_body;

    curl_easy_setopt(handle.get(), CURLOPT_URL, url.c_str());
    // COPYPOSTFIELDS makes curl take its own copy of the body, so there is
    // no dangling-pointer risk if this code is ever reorganized.
    curl_easy_setopt(handle.get(), CURLOPT_COPYPOSTFIELDS, body.c_str());
    curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT_MS, config_.timeout_ms);
    curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &response_body);
    // Required for timeouts to be safe in multi-threaded programs (issue #2).
    curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L);

    const CURLcode code = curl_easy_perform(handle.get());
    if (code != CURLE_OK) {
        result.error = std::string("request failed: ") + curl_easy_strerror(code);
        return result;
    }

    long http_status = 0;
    curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &http_status);
    return parse_response(http_status, response_body);
}
