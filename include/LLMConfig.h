#ifndef LLMCONFIG_H
#define LLMCONFIG_H

#include <optional>
#include <string>

/*
LLM endpoint configuration, read from environment variables:
  LLM_BASE_URL   e.g. http://localhost:11434/v1 (Ollama) or https://api.openai.com/v1
  LLM_MODEL      e.g. llama3.1:8b, gpt-4o-mini
  LLM_API_KEY    optional; local servers don't need one
  LLM_TIMEOUT_MS optional; defaults to 30000

The same build works against open-source and hosted providers because they
all speak the OpenAI-compatible chat completions API.
*/

struct LLMConfig {
    std::string base_url;  // normalized: no trailing slash
    std::string api_key;   // empty means "send no Authorization header"
    std::string model;
    long timeout_ms = 30000;
};

// Three outcomes:
//  - not configured (offline mode): config empty, error empty
//  - configured:                    config set,   error empty
//  - misconfigured:                 config empty, error explains what to fix
struct LLMConfigResult {
    std::optional<LLMConfig> config;
    std::string error;
};

LLMConfigResult load_llm_config_from_env();

#endif
