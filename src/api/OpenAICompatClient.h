#pragma once

#include "APIClient.h"
#include "StreamParser.h"
#include <string>
#include <memory>

namespace closecrab {

// OpenAI-compatible API client (/v1/chat/completions)
// Supports: LM Studio, SiliconFlow, vLLM, Ollama, etc.
class OpenAICompatClient : public APIClient {
public:
    OpenAICompatClient(const std::string& apiKey,
                       const std::string& baseUrl,
                       const std::string& model, bool responses = false);

    void streamChat(
        const std::vector<Message>& messages,
        const std::string& systemPrompt,
        const ModelConfig& config,
        StreamCallback callback
    ) override;

    std::string getModelName() const override { return model_; }
    bool isLocal() const override;
    bool supportsToolUse() const override { return supportsTools_; }
    bool supportsThinking() const override { return false; }

    void setSupportsTools(bool v) { supportsTools_ = v; }
    bool usesResponses() const { return responses_; }
    std::shared_ptr<OpenAICompatClient> withModel(const std::string& model) const {
        auto client = std::make_shared<OpenAICompatClient>(apiKey_, baseUrl_, model, responses_);
        client->setSupportsTools(supportsTools_);
        return client;
    }

private:
    nlohmann::json buildRequestBody(const std::vector<Message>& messages,
                                     const std::string& systemPrompt,
                                     const ModelConfig& config) const;

    std::string apiKey_;
    std::string baseUrl_;
    std::string model_;
    // OpenAI-compatible APIs commonly expose function calling. Keep it enabled
    // by default so tools are available to non-Anthropic models as well.
    bool supportsTools_ = true;
    bool responses_ = false;
};

} // namespace closecrab
