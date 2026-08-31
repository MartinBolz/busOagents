#include "../include/LLMConfig.h"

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
    while (!base_url.empty() && base_url.back() == '/') {
        base_url.pop_back();
    }
    config.base_url = base_url;
    config.model = model;
    config.api_key = env_or_empty("LLM_API_KEY");

    std::string timeout = env_or_empty("LLM_TIMEOUT_MS");
    if (!timeout.empty()) {
        char* end = nullptr;
        long value = std::strtol(timeout.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || value <= 0) {
            result.error = "LLM_TIMEOUT_MS must be a positive integer, got: " + timeout;
            return result;
        }
        config.timeout_ms = value;
    }

    result.config = config;
    return result;
}
