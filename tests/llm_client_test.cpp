#include <cstdio>
#include <string>

#include "../include/LLMClient.h"
#include "../include/vendor/json.hpp"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

static bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

int main() {
    // build_request_body round-trips awkward characters safely.
    {
        std::string prompt = "Line one\nLine \"two\" with \\ backslash";
        std::string body = LLMClient::build_request_body("test-model", prompt);
        nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
        CHECK(!parsed.is_discarded());
        CHECK(parsed["model"] == "test-model");
        CHECK(parsed["messages"].size() == 1);
        CHECK(parsed["messages"][0]["role"] == "user");
        CHECK(parsed["messages"][0]["content"] == prompt);
    }

    // Happy path: OpenAI-compatible response shape.
    {
        std::string body = R"({"choices":[{"message":{"role":"assistant","content":"hello there"}}]})";
        LLMClient::Result r = LLMClient::parse_response(200, body);
        CHECK(r.ok);
        CHECK(r.content == "hello there");
        CHECK(r.error.empty());
    }

    // Non-2xx: error carries the status code, never throws.
    {
        LLMClient::Result r = LLMClient::parse_response(401, R"({"error":{"message":"bad key"}})");
        CHECK(!r.ok);
        CHECK(contains(r.error, "401"));
    }

    // 2xx but not JSON: parse failure reported, never thrown.
    {
        LLMClient::Result r = LLMClient::parse_response(200, "<html>proxy error</html>");
        CHECK(!r.ok);
        CHECK(!r.error.empty());
    }

    // 2xx JSON but wrong shape: reported, never thrown.
    {
        LLMClient::Result r = LLMClient::parse_response(200, R"({"choices":[]})");
        CHECK(!r.ok);
        CHECK(!r.error.empty());
    }

    // 2xx JSON but choices[0] is not an object: reported, never thrown.
    {
        LLMClient::Result r = LLMClient::parse_response(200, R"({"choices":["x"]})");
        CHECK(!r.ok);
        CHECK(!r.error.empty());
    }

    // 2xx JSON, choices[0] is an object but message has no content: reported, never thrown.
    {
        LLMClient::Result r = LLMClient::parse_response(200, R"({"choices":[{"message":{}}]})");
        CHECK(!r.ok);
        CHECK(!r.error.empty());
    }

    // build_request_body never throws on invalid UTF-8 in the prompt, and the
    // resulting body is still parseable JSON.
    {
        std::string prompt = std::string("bad \xFF byte");
        std::string body = LLMClient::build_request_body("test-model", prompt);
        nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
        CHECK(!parsed.is_discarded());
    }

    if (failures == 0) {
        std::printf("llm_client_test: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
