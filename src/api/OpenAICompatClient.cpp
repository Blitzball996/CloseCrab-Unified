#include "OpenAICompatClient.h"
#include "APIError.h"
#include "StreamTimeout.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <vector>
#include <curl/curl.h>
#include <spdlog/spdlog.h>
#include "../utils/ProxyConfig.h"

namespace closecrab {

OpenAICompatClient::OpenAICompatClient(const std::string& apiKey,
                                         const std::string& baseUrl,
                                         const std::string& model)
    : apiKey_(apiKey), baseUrl_(baseUrl), model_(model) {}

bool OpenAICompatClient::isLocal() const {
    return baseUrl_.find("127.0.0.1") != std::string::npos ||
           baseUrl_.find("localhost") != std::string::npos;
}

nlohmann::json OpenAICompatClient::buildRequestBody(
    const std::vector<Message>& messages,
    const std::string& systemPrompt,
    const ModelConfig& config
) const {
    nlohmann::json body;
    body["model"] = model_;
    const bool reasoningModel = model_.rfind("gpt-5", 0) == 0 || model_.rfind("gpt-6", 0) == 0 ||
        model_.rfind("o1", 0) == 0 || model_.rfind("o3", 0) == 0 ||
        model_.rfind("o4", 0) == 0;
    if (reasoningModel) {
        body["max_completion_tokens"] = config.maxTokens;
        if (!config.effort.empty()) {
            const std::string effort = config.effort == "persistent" ? "none"
                : config.effort == "ultra" ? "xhigh" : config.effort;
            body["reasoning_effort"] = effort;
        }
    } else {
        body["max_tokens"] = config.maxTokens;
        body["temperature"] = config.temperature;
    }
    body["stream"] = config.stream;

    // Build messages array in OpenAI format
    nlohmann::json msgs = nlohmann::json::array();

    if (!systemPrompt.empty()) {
        msgs.push_back({{"role", "system"}, {"content", systemPrompt}});
    }

    nlohmann::json deferredToolImages = nlohmann::json::array();
    auto flushToolImages = [&]() {
        if (!deferredToolImages.empty()) {
            msgs.push_back({{"role", "user"}, {"content", std::move(deferredToolImages)}});
            deferredToolImages = nlohmann::json::array();
        }
    };

    for (const auto& msg : messages) {
        if (!msg.isToolUseResult) flushToolImages();
        nlohmann::json m;
        m["role"] = (msg.role == MessageRole::USER) ? "user" : "assistant";

        const std::string text = msg.getText();
        nlohmann::json visualContent = nlohmann::json::array();
        if (!text.empty()) visualContent.push_back({{"type", "text"}, {"text", text}});

        // Tool calls (assistant)
        if (msg.role == MessageRole::ASSISTANT) {
            nlohmann::json toolCalls = nlohmann::json::array();
            for (const auto& block : msg.content) {
                if (block.type == ContentBlockType::TOOL_USE) {
                    nlohmann::json tc;
                    tc["id"] = block.toolUseId;
                    tc["type"] = "function";
                    tc["function"]["name"] = block.toolName;
                    tc["function"]["arguments"] = block.toolInput.dump();
                    toolCalls.push_back(std::move(tc));
                }
            }
            if (!toolCalls.empty()) {
                m["tool_calls"] = std::move(toolCalls);
            }
        }

        // Tool results (user)
        if (msg.isToolUseResult) {
            for (const auto& block : msg.content) {
                if (block.type == ContentBlockType::TOOL_RESULT) {
                    nlohmann::json toolResult = {
                        {"role", "tool"},
                        {"tool_call_id", block.toolUseId},
                        {"content", block.toolResult.is_string()
                            ? block.toolResult.get<std::string>()
                            : block.toolResult.dump()}
                    };
                    msgs.push_back(std::move(toolResult));

                    // Keep the function result as a standard tool message, then
                    // attach any returned image in a separate user message. This
                    // works with Chat Completions servers that only accept text
                    // in role=tool messages.
                    if (!block.base64Data.empty()) {
                        deferredToolImages.push_back({{"type", "text"},
                            {"text", "Visual result returned by " + block.toolUseId + "."}});
                        deferredToolImages.push_back({{"type", "image_url"},
                            {"image_url", {{"url", "data:" +
                                (block.mediaType.empty() ? std::string("image/jpeg") : block.mediaType) +
                                ";base64," + block.base64Data}}}});
                    }
                }
            }
            continue;
        }

        if (m.value("role", "") != "tool" && msg.role == MessageRole::USER) {
            for (const auto& block : msg.content) {
                if (block.type != ContentBlockType::IMAGE || block.base64Data.empty()) continue;
                visualContent.push_back({{"type", "image_url"},
                    {"image_url", {{"url", "data:" +
                        (block.mediaType.empty() ? std::string("image/jpeg") : block.mediaType) +
                        ";base64," + block.base64Data}}}});
            }
        }

        if (m.value("role", "") != "tool") {
            const bool hasImages = std::any_of(visualContent.begin(), visualContent.end(),
                [](const nlohmann::json& block) { return block.value("type", "") == "image_url"; });
            m["content"] = (msg.role == MessageRole::USER && hasImages)
                ? std::move(visualContent)
                : nlohmann::json(text);
        }

        msgs.push_back(std::move(m));
    }
    flushToolImages();
    body["messages"] = std::move(msgs);

    // Tools (OpenAI function calling format)
    if (supportsTools_ && !config.tools.empty() && config.tools.is_array()) {
        nlohmann::json tools = nlohmann::json::array();
        for (const auto& t : config.tools) {
            nlohmann::json func;
            func["type"] = "function";
            func["function"]["name"] = t.value("name", "");
            func["function"]["description"] = t.value("description", "");
            func["function"]["parameters"] = t.value("input_schema", nlohmann::json::object());
            tools.push_back(std::move(func));
        }
        body["tools"] = std::move(tools);
    }

    return body;
}

// CURL callback
} // namespace closecrab (close before CURL)

struct OAIStreamCtx {
    closecrab::StreamParser* parser;
    bool failed = false;       // set if a C++ exception escaped the parse/callback chain
    std::string errorMsg;      // captured exception text for the post-perform throw
    std::string responseBody;  // retained for actionable HTTP errors
};

// libcurl WRITEFUNCTION — a C ABI callback. An exception MUST NOT unwind out of
// here: doing so would propagate through libcurl's C stack frames (undefined
// behavior), which on MSVC manifests as 0xE06D7363 hitting the top-level
// unhandled-exception filter and killing the process ("用着用着闪退"). feed()
// drives the SSE parser, which synchronously calls back into QueryEngine
// (push_back, json, OutputPersistence...) — any of those can throw. Catch it
// here, flag the context, and return a short count so curl aborts the transfer
// cleanly (CURLE_WRITE_ERROR); performOAICurl then turns it into an APIError that
// the existing retry/error path handles.
static size_t oaiCurlCallback(char* ptr, size_t size, size_t nmemb, void* userdata) noexcept {
    auto* ctx = static_cast<OAIStreamCtx*>(userdata);
    const size_t n = size * nmemb;
    try {
        if (ctx->responseBody.size() < 16384) {
            const size_t remaining = 16384 - ctx->responseBody.size();
            ctx->responseBody.append(ptr, n < remaining ? n : remaining);
        }
        ctx->parser->feed(std::string(ptr, n));
    } catch (const std::exception& e) {
        ctx->failed = true;
        ctx->errorMsg = e.what();
        return 0;  // != n → curl stops with CURLE_WRITE_ERROR
    } catch (...) {
        ctx->failed = true;
        ctx->errorMsg = "unknown exception in stream callback";
        return 0;
    }
    return n;
}

static void performOAICurl(
    const std::string& url,
    const std::string& bodyStr,
    const std::string& apiKey,
    OAIStreamCtx& curlCtx,
    const std::atomic<bool>* abortFlag
) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw closecrab::APIError(closecrab::APIErrorType::NETWORK_ERROR, 0, "Failed to initialize CURL");
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Authorization: Bearer " + apiKey).c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: text/event-stream");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyStr.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, oaiCurlCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &curlCtx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, closecrab::streamIdleTimeoutSeconds());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (abortFlag) {
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, abortFlag);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
            +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<const std::atomic<bool>*>(flag)->load() ? 1 : 0;
            });
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }
    closecrab::applyProxyToCurl(curl);   // honor proxy / CLOSECRAB_NO_PROXY (墙内可达性)

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (abortFlag && abortFlag->load()) return;

    // A C++ exception was caught inside the write callback (and converted to a
    // CURLE_WRITE_ERROR abort). Surface the REAL cause, not curl's generic
    // "write error", so retry/logging see what actually happened.
    if (curlCtx.failed) {
        throw closecrab::APIError(closecrab::APIErrorType::UNKNOWN,
                                   static_cast<int>(httpCode),
                                   "Stream callback error: " + curlCtx.errorMsg);
    }

    if (res != CURLE_OK) {
        throw closecrab::APIError(closecrab::APIErrorType::NETWORK_ERROR,
                                   static_cast<int>(httpCode),
                                   std::string(curl_easy_strerror(res)));
    }

    if (httpCode >= 400) {
        auto errType = closecrab::classifyHttpStatus(httpCode);
        std::string errorMessage = "HTTP " + std::to_string(httpCode);
        if (!curlCtx.responseBody.empty()) errorMessage += ": " + curlCtx.responseBody;
        throw closecrab::APIError(errType, static_cast<int>(httpCode), std::move(errorMessage));
    }
}

namespace closecrab { // reopen

void OpenAICompatClient::streamChat(
    const std::vector<Message>& messages,
    const std::string& systemPrompt,
    const ModelConfig& config,
    StreamCallback callback
) {
    std::string url = baseUrl_;
    // Ensure URL ends with /v1/chat/completions
    if (url.back() == '/') url.pop_back();
    if (url.find("/v1/chat/completions") == std::string::npos) {
        if (url.find("/v1") == std::string::npos) url += "/v1";
        url += "/chat/completions";
    }

    struct ToolCallState {
        std::string id;
        std::string name;
        std::string arguments;
    };
    const bool codexUltra = config.effort == "ultra";
    const std::vector<std::string> effortCandidates = codexUltra
        ? std::vector<std::string>{"max", "xhigh", "high", "medium"}
        : std::vector<std::string>{config.effort};

    auto isEffortRejection = [](const APIError& error) {
        if (error.type != APIErrorType::INVALID_REQUEST) return false;
        std::string message = error.what();
        std::transform(message.begin(), message.end(), message.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return message.find("reasoning_effort") != std::string::npos ||
               message.find("reasoning effort") != std::string::npos;
    };

    for (size_t candidateIndex = 0; candidateIndex < effortCandidates.size(); ++candidateIndex) {
        ModelConfig attemptConfig = config;
        if (codexUltra) attemptConfig.effort = effortCandidates[candidateIndex];
        auto body = buildRequestBody(messages, systemPrompt, attemptConfig);
        const std::string bodyStr = body.dump();
        std::map<int, ToolCallState> toolCalls;
        bool deliveredOutput = false;

        auto handleEvent = [&](const StreamParser::SSEEvent& event) {
            if (event.data == "[DONE]") {
                StreamEvent stop;
                stop.type = StreamEvent::EVT_STOP;
                stop.stopReason = toolCalls.empty() ? "end_turn" : "tool_use";

                for (const auto& [index, state] : toolCalls) {
                    if (state.name.empty()) continue;
                    StreamEvent toolEvent;
                    toolEvent.type = StreamEvent::EVT_TOOL_USE;
                    toolEvent.toolName = state.name;
                    toolEvent.toolUseId = state.id;
                    try {
                        toolEvent.toolInput = nlohmann::json::parse(state.arguments);
                    } catch (...) {
                        toolEvent.toolInput = nlohmann::json::object();
                    }
                    deliveredOutput = true;
                    callback(toolEvent);
                }
                toolCalls.clear();

                deliveredOutput = true;
                callback(stop);
                return;
            }

            try {
                auto j = nlohmann::json::parse(event.data);
                if (!j.contains("choices") || j["choices"].empty()) return;

                auto& choice = j["choices"][0];
                auto delta = choice.value("delta", nlohmann::json::object());

                if (delta.contains("content") && !delta["content"].is_null()) {
                    std::string text = delta["content"].get<std::string>();
                    if (!text.empty()) {
                        deliveredOutput = true;
                        callback({StreamEvent::EVT_TEXT, text});
                    }
                }

                if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                    for (const auto& tc : delta["tool_calls"]) {
                        const int index = tc.value("index", 0);
                        auto& state = toolCalls[index];
                        if (tc.contains("id")) state.id = tc["id"].get<std::string>();
                        if (tc.contains("function")) {
                            if (tc["function"].contains("name"))
                                state.name += tc["function"]["name"].get<std::string>();
                            if (tc["function"].contains("arguments"))
                                state.arguments += tc["function"]["arguments"].get<std::string>();
                        }
                    }
                }

                if (j.contains("usage")) {
                    StreamEvent usageEvent;
                    usageEvent.type = StreamEvent::EVT_USAGE_UPDATE;
                    usageEvent.usage.inputTokens = j["usage"].value("prompt_tokens", 0);
                    usageEvent.usage.outputTokens = j["usage"].value("completion_tokens", 0);
                    callback(usageEvent);
                }
            } catch (const std::exception& e) {
                spdlog::warn("Failed to parse OpenAI SSE: {}", e.what());
            }
        };

        StreamParser parser(handleEvent);
        OAIStreamCtx curlCtx{&parser};

        try {
            withRetry([&]() {
                toolCalls.clear();
                parser = StreamParser(handleEvent);
                curlCtx = OAIStreamCtx{&parser};
                performOAICurl(url, bodyStr, apiKey_, curlCtx, config.abortFlag);
            }, 3, [&]() { return !deliveredOutput; });
            parser.finish();
            return;
        } catch (const APIError& error) {
            if (!codexUltra || deliveredOutput || candidateIndex + 1 >= effortCandidates.size() ||
                !isEffortRejection(error)) {
                throw;
            }
            spdlog::info("Provider rejected Codex ultra effort {}; retrying with {}",
                         effortCandidates[candidateIndex], effortCandidates[candidateIndex + 1]);
        }
    }
}

} // namespace closecrab
