#include <cstdio>
#include <cstdlib>

#include "../include/LLMConfig.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

static void clear_env() {
    unsetenv("LLM_BASE_URL");
    unsetenv("LLM_API_KEY");
    unsetenv("LLM_MODEL");
    unsetenv("LLM_TIMEOUT_MS");
}

int main() {
    // Nothing set: offline mode, no config and no error.
    clear_env();
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(r.error.empty());
    }

    // Fully configured: config returned, trailing slash stripped,
    // default timeout applied, key optional (empty).
    clear_env();
    setenv("LLM_BASE_URL", "http://localhost:11434/v1/", 1);
    setenv("LLM_MODEL", "llama3.1:8b", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(r.error.empty());
        CHECK(r.config.has_value());
        CHECK(r.config->base_url == "http://localhost:11434/v1");
        CHECK(r.config->model == "llama3.1:8b");
        CHECK(r.config->api_key.empty());
        CHECK(r.config->timeout_ms == 30000);
    }

    // API key and explicit timeout are picked up.
    setenv("LLM_API_KEY", "sk-test", 1);
    setenv("LLM_TIMEOUT_MS", "5000", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(r.config.has_value());
        CHECK(r.config->api_key == "sk-test");
        CHECK(r.config->timeout_ms == 5000);
    }

    // Partial config is an error, not offline mode.
    clear_env();
    setenv("LLM_MODEL", "llama3.1:8b", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(!r.error.empty());
    }

    clear_env();
    setenv("LLM_BASE_URL", "http://localhost:11434/v1", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(!r.error.empty());
    }

    // Garbage timeout is an error.
    clear_env();
    setenv("LLM_BASE_URL", "http://localhost:11434/v1", 1);
    setenv("LLM_MODEL", "llama3.1:8b", 1);
    setenv("LLM_TIMEOUT_MS", "soon", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(!r.error.empty());
    }

    // Out-of-range timeout is an error, not silently clamped to LONG_MAX.
    clear_env();
    setenv("LLM_BASE_URL", "http://localhost:11434/v1", 1);
    setenv("LLM_MODEL", "llama3.1:8b", 1);
    setenv("LLM_TIMEOUT_MS", "99999999999999999999999", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(!r.error.empty());
    }

    // A base URL that is only slashes normalizes to empty: startup error,
    // not a config whose every request would hit "/chat/completions".
    clear_env();
    setenv("LLM_BASE_URL", "/", 1);
    setenv("LLM_MODEL", "llama3.1:8b", 1);
    {
        LLMConfigResult r = load_llm_config_from_env();
        CHECK(!r.config.has_value());
        CHECK(!r.error.empty());
    }

    if (failures == 0) {
        std::printf("llm_config_test: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
