#ifndef LLMCLIENT_H
#define LLMCLIENT_H

#include <string>

#include "LLMConfig.h"

/*
Blocking HTTP client for OpenAI-compatible chat completion endpoints
(POST {base_url}/chat/completions). This one wire format is spoken by
Ollama, vLLM, LM Studio, OpenRouter, OpenAI, and the OpenAI-compatibility
endpoints of Anthropic and Gemini, so a single code path covers them all.

complete() is virtual so tests can substitute a fake and never touch the
network. NOTE: vendor/json.hpp is deliberately only included in the .cpp.
*/

class LLMClient {
public:
    struct Result {
        bool ok = false;
        std::string content;  // model output when ok
        std::string error;    // human-readable failure otherwise
    };

    explicit LLMClient(LLMConfig config);
    virtual ~LLMClient() = default;

    // Sends the prompt to the configured model and blocks until the
    // response arrives or the configured timeout expires. Never throws.
    virtual Result complete(const std::string& prompt) const;

    // Pure helpers, exposed for unit testing without a network.
    static std::string build_request_body(const std::string& model,
                                          const std::string& prompt);
    static Result parse_response(long http_status, const std::string& body);

private:
    LLMConfig config_;
};

#endif
