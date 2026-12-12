#include "OpenAICompatClient.h"
#include "APIError.h"
#include "StreamTimeout.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <exception>
#include <set>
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
    const bool& done;
    std::exception_ptr failure;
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
        // Some gateways send [DONE] but keep the HTTP response open.
        if (ctx->done) return 0;
    } catch (...) {
        ctx->failure = std::current_exception();
        return 0;
    }
    return n;
}

static void performOAICurl(
    const std::string& url,
    const std::string& bodyStr,
    const std::string& apiKey,
    OAIStreamCtx& curlCtx,
    const std::atomic<bool>* abortFlag,
    bool forceDirect = false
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
    const bool proxyConfigured = closecrab::applyProxyToCurl(curl, forceDirect);

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    const bool retryDirect = proxyConfigured && closecrab::proxyFailedBeforeUpload(curl, res, httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (abortFlag && abortFlag->load()) return;

    if (retryDirect) {
        spdlog::warn("Proxy connection failed before HTTP response; retrying this request directly");
        performOAICurl(url, bodyStr, apiKey, curlCtx, abortFlag, true);
        return;
    }

    if (curlCtx.failure) std::rethrow_exception(curlCtx.failure);

    if (res != CURLE_OK && !(res == CURLE_WRITE_ERROR && curlCtx.done)) {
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

namespace {
void throwStreamError(const nlohmann::json& error) {
    const auto code = error.is_object() ? error.value("code", nlohmann::json()) : nlohmann::json();
    const std::string type = error.is_object() && error.contains("type") && error["type"].is_string()
        ? error["type"].get<std::string>() : "";
    const std::string name = code.is_string() ? code.get<std::string>() : type;
    int status = code.is_number_integer() ? code.get<int>() : 0;
    if (name == "server_error" || type == "server_error") status = 500;
    else if (name == "rate_limit_exceeded" || type == "rate_limit_error") status = 429;
    else if (name == "overloaded_error") status = 529;
    else if (name == "invalid_api_key") status = 401;
    else if (name == "invalid_request_error" || type == "invalid_request_error") status = 400;
    const std::string message = error.is_object() && error.contains("message") && error["message"].is_string()
        ? error["message"].get<std::string>() : "OpenAI stream error";
    throw APIError(classifyHttpStatus(status), status, message);
}

// State belongs to one HTTP attempt. Only validated, complete batches reach the
// tool dispatcher, even if a later fragment in a parallel batch is malformed.
struct OpenAIResponse {
    StreamCallback& callback;
    bool& delivered;
    struct ToolCall {
        std::string id;
        std::string name;
        std::string arguments;
    };
    std::map<int, ToolCall> tools;
    std::string reason;
    bool done = false;

    void receive(const StreamParser::SSEEvent& event) {
        if (done || event.data.empty()) return;
        if (event.data == "[DONE]") {
            done = true;
            return;
        }
        try {
            const auto chunk = nlohmann::json::parse(event.data);
            if (chunk.contains("error") && !chunk["error"].is_null()) throwStreamError(chunk["error"]);
            if (event.event == "error") throwStreamError(chunk);
            if (chunk.contains("usage") && chunk["usage"].is_object()) {
                StreamEvent usage{StreamEvent::EVT_USAGE_UPDATE, ""};
                usage.usage.inputTokens = chunk["usage"].value("prompt_tokens", 0);
                usage.usage.outputTokens = chunk["usage"].value("completion_tokens", 0);
                callback(usage);
            }
            if (!chunk.contains("choices") || chunk["choices"].empty()) return;
            const auto& choice = chunk["choices"].at(0);
            if (choice.contains("finish_reason") && choice["finish_reason"].is_string())
                reason = choice["finish_reason"].get<std::string>();
            if (!choice.contains("delta") || choice["delta"].is_null()) return;
            const auto& delta = choice["delta"];
            if (delta.contains("content") && delta["content"].is_string() && !delta["content"].empty()) {
                delivered = true;
                callback(StreamEvent::text(delta["content"].get<std::string>()));
            }
            if (!delta.contains("tool_calls") || delta["tool_calls"].is_null()) return;
            for (const auto& fragment : delta["tool_calls"]) {
                auto& tool = tools[fragment.value("index", 0)];
                if (fragment.contains("id") && !fragment["id"].is_null())
                    tool.id = fragment["id"].get<std::string>();
                if (!fragment.contains("function")) continue;
                const auto& fn = fragment["function"];
                if (fn.contains("name") && !fn["name"].is_null()) tool.name += fn["name"].get<std::string>();
                if (fn.contains("arguments") && !fn["arguments"].is_null())
                    tool.arguments += fn["arguments"].get<std::string>();
            }
        } catch (const nlohmann::json::exception&) {
            throw APIError(APIErrorType::NETWORK_ERROR, 0, "Malformed OpenAI stream fragment");
        }
    }

    void finish() {
        if (reason == "length" || reason == "content_filter")
            throw APIError(APIErrorType::INCOMPLETE_RESPONSE, 200, "Generation stopped: " + reason);
        if (!done && reason.empty())
            throw APIError(APIErrorType::NETWORK_ERROR, 0, "OpenAI stream ended before the final event");
        if (tools.empty() && (!delivered || reason == "tool_calls"))
            throw APIError(APIErrorType::NETWORK_ERROR, 0, "OpenAI stream returned no usable response");

        std::vector<StreamEvent> batch;
        std::set<std::string> ids;
        for (const auto& entry : tools) {
            const auto& tool = entry.second;
            StreamEvent call{StreamEvent::EVT_TOOL_USE, ""};
            call.toolName = tool.name;
            call.toolUseId = tool.id;
            call.toolInput = nlohmann::json::parse(tool.arguments, nullptr, false);
            if (tool.name.empty() || tool.id.empty() || !ids.insert(tool.id).second || !call.toolInput.is_object())
                throw APIError(APIErrorType::NETWORK_ERROR, 0, "Incomplete OpenAI tool call");
            batch.push_back(std::move(call));
        }
        delivered = true;
        for (const auto& call : batch) callback(call);
        callback(StreamEvent::stop(tools.empty() ? "end_turn" : "tool_use"));
    }
};
} // namespace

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
        bool deliveredOutput = false;
        try {
            withRetry([&]() {
                OpenAIResponse response{callback, deliveredOutput};
                StreamParser parser([&](const StreamParser::SSEEvent& event) {
                    response.receive(event);
                });
                OAIStreamCtx curlCtx{&parser, response.done};
                performOAICurl(url, bodyStr, apiKey_, curlCtx, config.abortFlag);
                if (config.abortFlag && config.abortFlag->load()) return;
                parser.finish();
                response.finish();
            }, 3, [&]() { return !deliveredOutput; }, config.abortFlag,
            [&](int attempt, int maximum, int delayMs, APIErrorType type) {
                StreamEvent retry{StreamEvent::EVT_RETRY, apiErrorTypeName(type)};
                retry.retryAttempt = attempt;
                retry.retryMax = maximum;
                retry.retryDelayMs = delayMs;
                callback(retry);
            });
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
