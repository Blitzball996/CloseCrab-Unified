#pragma once

#include "APIClient.h"
#include "StreamParser.h"
#include <string>
#include <set>

namespace closecrab {

// Anthropic Claude API client (/v1/messages with SSE streaming)
class RemoteAPIClient : public APIClient {
public:
    RemoteAPIClient(const std::string& apiKey,
                    const std::string& baseUrl = "https://api.anthropic.com",
                    const std::string& model = "claude-opus-4-7");

    void streamChat(
        const std::vector<Message>& messages,
        const std::string& systemPrompt,
        const ModelConfig& config,
        StreamCallback callback
    ) override;

    int countTokens(const std::string& text) const override;
    std::string getModelName() const override { return model_; }
    bool isLocal() const override { return false; }
    bool supportsToolUse() const override { return true; }
    bool supportsThinking() const override { return true; }

    void setFallbackModel(const std::string& model) { fallbackModel_ = model; }

    // Runtime mutators — used by /profile to hot-swap without restart.
    void setApiKey(const std::string& k)  { apiKey_  = k; }
    void setBaseUrl(const std::string& u) { baseUrl_ = u; }
    void setModel(const std::string& m)   { model_   = m; }

    // Query the upstream API for available models (GET /v1/models).
    // Returns a list of model id strings, empty on error.
    // Runs synchronously (blocking) — call from a non-UI thread or accept the brief freeze.
    std::vector<std::string> listModels() const;

    // Effective prompt-cache TTL in minutes. Set to match the proxy's real cache
    // lifetime (MEASURED: yikoulian honors only 5 min and ignores ttl:1h; the
    // official Anthropic API honors 1h). Drives BOTH the cache_control ttl field
    // AND the P1 time-based microcompact gap threshold so they stay consistent.
    void setCacheTtlMinutes(int m) { cacheTtlMinutes_ = m; }

private:
    nlohmann::json buildRequestBody(const std::vector<Message>& messages,
                                     const std::string& systemPrompt,
                                     const ModelConfig& config,
                                     const std::string& modelOverride = "") const;
    // `streamedAnything` (optional) is set to true as soon as this stream has
    // emitted user-visible content, so the retry loop can avoid replaying a turn
    // whose output is already on screen.
    void handleSSEEvent(const StreamParser::SSEEvent& event, StreamCallback& callback,
                        std::string& currentToolName, std::string& currentToolId,
                        std::string& currentToolJson, bool& finished, bool& messageStopped,
                        bool* streamedAnything = nullptr,
                        int* streamErrorStatus = nullptr,
                        std::string* streamErrorType = nullptr,
                        std::string* streamErrorMessage = nullptr) const;

    std::string apiKey_;
    std::string baseUrl_;
    std::string model_;
    std::string fallbackModel_;

    // §3 deterministic microcompact (JackProAi ContentReplacementState.seenIds):
    // once a tool_result is cleared for the context budget, its tool_use_id is
    // recorded here and it stays cleared on EVERY subsequent request with the
    // SAME stub bytes. This keeps the message prefix byte-stable so the
    // server-side prompt cache survives compaction (the old in-place rewrite
    // re-decided each turn → cache miss → the 77K-per-request billing bug).
    // mutable because buildRequestBody is const but must freeze decisions.
    mutable std::set<std::string> clearedToolUseIds_;

    // P1 time-based microcompact (JackProAi timeBasedMCConfig.ts). Tracks when the
    // last request was built; if the gap exceeds the cache TTL the server-side
    // prompt cache has expired anyway, so we proactively clear old tool results
    // before the (inevitably rewritten) request to shrink it. 0 = never sent yet.
    mutable int64_t lastRequestEpochMs_ = 0;

    // Effective cache TTL (minutes). Default 5 = the measured yikoulian cap.
    // Official Anthropic API users can set 60. Used for cache_control ttl + P1.
    int cacheTtlMinutes_ = 5;
};

} // namespace closecrab
