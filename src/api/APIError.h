#pragma once

#include <atomic>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <chrono>
#include <thread>
#include <functional>
#include <spdlog/spdlog.h>

namespace closecrab {

enum class APIErrorType {
    AUTH_ERROR,         // 401, 403
    RATE_LIMIT,         // 429
    OVERLOADED,         // 529
    SERVER_ERROR,       // 500, 502, 503, 504
    NETWORK_ERROR,      // Connection failed, timeout
    INVALID_REQUEST,    // 400
    CONTEXT_TOO_LONG,   // 413 or specific error message
    INCOMPLETE_RESPONSE,
    UNKNOWN
};

inline std::string apiErrorTypeName(APIErrorType t) {
    switch (t) {
        case APIErrorType::AUTH_ERROR: return "AuthError";
        case APIErrorType::RATE_LIMIT: return "RateLimitError";
        case APIErrorType::OVERLOADED: return "OverloadedError";
        case APIErrorType::SERVER_ERROR: return "ServerError";
        case APIErrorType::NETWORK_ERROR: return "NetworkError";
        case APIErrorType::INVALID_REQUEST: return "InvalidRequestError";
        case APIErrorType::CONTEXT_TOO_LONG: return "ContextTooLongError";
        case APIErrorType::INCOMPLETE_RESPONSE: return "IncompleteResponse";
        default: return "UnknownError";
    }
}

struct APIError : std::runtime_error {
    APIErrorType type;
    int httpStatus;

    APIError(APIErrorType type, int httpStatus, const std::string& message)
        : std::runtime_error(apiErrorTypeName(type) + " (" + std::to_string(httpStatus) + "): " + message)
        , type(type), httpStatus(httpStatus) {}
};

inline APIErrorType classifyHttpStatus(long httpStatus) {
    switch (httpStatus) {
        case 400: return APIErrorType::INVALID_REQUEST;
        case 401: case 403: return APIErrorType::AUTH_ERROR;
        case 413: return APIErrorType::CONTEXT_TOO_LONG;
        case 429: return APIErrorType::RATE_LIMIT;
        case 500: case 502: case 503: case 504: return APIErrorType::SERVER_ERROR;
        case 529: return APIErrorType::OVERLOADED;
        default:
            if (httpStatus >= 500) return APIErrorType::SERVER_ERROR;
            return APIErrorType::UNKNOWN;
    }
}

inline int anthropicStreamErrorHttpStatus(const std::string& errorType) {
    if (errorType == "authentication_error") return 401;
    if (errorType == "permission_error") return 403;
    if (errorType == "invalid_request_error") return 400;
    if (errorType == "not_found_error") return 404;
    if (errorType == "request_too_large") return 413;
    if (errorType == "rate_limit_error") return 429;
    if (errorType == "api_error") return 500;
    if (errorType == "timeout_error") return 504;
    if (errorType == "overloaded_error") return 529;
    return 0;
}

inline bool isRetryable(APIErrorType type) {
    return type == APIErrorType::RATE_LIMIT
        || type == APIErrorType::OVERLOADED
        || type == APIErrorType::SERVER_ERROR
        || type == APIErrorType::NETWORK_ERROR;
}

inline bool waitForRetry(int delayMs, const std::atomic<bool>* abortFlag) {
    while (delayMs > 0) {
        if (abortFlag && abortFlag->load()) return false;
        const int step = (std::min)(delayMs, 100);
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
        delayMs -= step;
    }
    return !abortFlag || !abortFlag->load();
}

template<typename Fn>
void withRetry(Fn fn, int maxRetries = 5, std::function<bool()> canRetry = {},
               const std::atomic<bool>* abortFlag = nullptr,
               std::function<void(int, int, int, APIErrorType)> onRetry = {}) {
    int attempt = 0;
    while (true) {
        if (abortFlag && abortFlag->load()) return;
        try {
            fn();
            return; // Success
        } catch (const APIError& e) {
            attempt++;
            if (!isRetryable(e.type) || attempt > maxRetries || (canRetry && !canRetry())) {
                throw; // Non-retryable or exhausted retries
            }
            // Exponential backoff: 2s, 4s, 8s, 16s, 32s
            int delayMs = 2000 * (1 << (attempt - 1));
            if (e.type == APIErrorType::RATE_LIMIT) {
                delayMs = std::max(delayMs, 5000);
            }
            if (e.type == APIErrorType::OVERLOADED || e.type == APIErrorType::SERVER_ERROR) {
                delayMs = std::max(delayMs, 8000);
            }
            delayMs = std::min(delayMs, 60000); // Cap at 60s
            spdlog::warn("{} (attempt {}/{}), retrying in {}ms...",
                         e.what(), attempt, maxRetries, delayMs);
            if (onRetry) onRetry(attempt, maxRetries, delayMs, e.type);
            if (!waitForRetry(delayMs, abortFlag)) return;
        }
    }
}

} // namespace closecrab
