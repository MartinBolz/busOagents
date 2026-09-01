#include "../include/LLMConfig.h"

#include <cerrno>
#include <cstdlib>

namespace {

// std::getenv returns nullptr when unset; treat unset and "" the same.
std::string env_or_empty(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

} // namespace

LLMConfigResult load_llm_config_from_env() {
    LLMConfigResult result;

    std::string base_url = env_or_empty("LLM_BASE_URL");
    std::string model = env_or_empty("LLM_MODEL");

    // Neither set: the system runs in offline mode (agents route messages
    // but do no model calls). This is intentional, not an error.
    if (base_url.empty() && model.empty()) {
        return result;
    }

    if (base_url.empty()) {
        result.error = "LLM_MODEL is set but LLM_BASE_URL is missing";
        return result;
    }
    if (model.empty()) {
        result.error = "LLM_BASE_URL is set but LLM_MODEL is missing";
        return result;
    }

    LLMConfig config;
    const std::string raw_base_url = base_url;
    while (!base_url.empty() && base_url.back() == '/') {
        base_url.pop_back();
    }
    // A value made only of slashes normalizes to nothing; reject it here so
    // misconfiguration fails at startup, not on every request.
    if (base_url.empty()) {
        result.error = "LLM_BASE_URL must be a non-empty URL, got: " + raw_base_url;
        return result;
    }
    config.base_url = base_url;
    config.model = model;
    config.api_key = env_or_empty("LLM_API_KEY");

    std::string timeout = env_or_empty("LLM_TIMEOUT_MS");
    if (!timeout.empty()) {
        char* end = nullptr;
        errno = 0;
        long value = std::strtol(timeout.c_str(), &end, 10);
        // errno catches out-of-range values, which strtol otherwise clamps
        // to LONG_MAX/LONG_MIN while still consuming the whole string.
        if (errno == ERANGE || *end != '\0' || value <= 0) {
            result.error = "LLM_TIMEOUT_MS must be a positive integer, got: " + timeout;
            return result;
        }
        config.timeout_ms = value;
    }

    result.config = config;
    return result;
}
