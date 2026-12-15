#pragma once

#include <atomic>
#include <nlohmann/json.hpp>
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
    PAYMENT_REQUIRED,
    BALANCE_RESERVED,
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
        case APIErrorType::PAYMENT_REQUIRED: return "PaymentRequired";
        case APIErrorType::BALANCE_RESERVED: return "BALANCE_RESERVED";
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
        case 402: return APIErrorType::PAYMENT_REQUIRED;
        case 413: return APIErrorType::CONTEXT_TOO_LONG;
        case 429: return APIErrorType::RATE_LIMIT;
        case 500: case 502: case 503: case 504: return APIErrorType::SERVER_ERROR;
        case 529: return APIErrorType::OVERLOADED;
        default:
            if (httpStatus >= 500) return APIErrorType::SERVER_ERROR;
            return APIErrorType::UNKNOWN;
    }
}

// Only explicit reservations may clear as other requests finish.
inline APIError decodeHttpError(int status, const std::string& body) {
    const auto root = nlohmann::json::parse(body, nullptr, false);
    const auto& detail = root.contains("error") && root["error"].is_object() ? root["error"] : root;
    if (status == 402) {
        nlohmann::json money=nlohmann::json::object();
        // Only allow explicit decimal amounts and currency. Never include
        // raw errors, token counts or a service's internal quota units.
        auto collect = [&](const nlohmann::json& data) {
            if(!data.is_object())return;
            if(data.contains("currency") && data["currency"].is_string()){
                auto c=data["currency"].get<std::string>();
                if(c.size()==3 && c.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")==std::string::npos)
                    money["currency"]=c;
            }
            for (const auto* field : {"balance","available_balance","reserved_amount","reserved_balance",
                                      "required_amount","estimated_cost","shortfall","deficit"}) {
                if(!data.contains(field))continue;
                const auto& item=data.at(field);
                auto val=item.is_number()?item.dump():item.is_string()?item.get<std::string>():"";
                auto dot=val.find('.');
                if(val.empty() || val.size()>26 || val.find_first_not_of("0123456789.")!=std::string::npos ||
                   dot==0 || dot==val.size()-1 || dot!=val.rfind('.'))continue;
                money[field]=val;
            }
        };
        for (const auto* obj : {&root,&detail}) {
            collect(*obj);
            for(const auto* key:{"data","details","billing","metadata"})
                if(obj->contains(key))collect(obj->at(key));
        }
        const std::string info=money.empty()?"":"\nBilling: "+money.dump();
        if ((root.contains("code") && root["code"] == "BALANCE_RESERVED") ||
            (detail.contains("code") && detail["code"] == "BALANCE_RESERVED"))
            return {APIErrorType::BALANCE_RESERVED, status,
                    "Other requests have reserved the available balance. Wait for them to finish, then continue."+info};
        return {APIErrorType::PAYMENT_REQUIRED, status,
                "Payment required. Check your API provider's balance and billing settings."+info};
    }
    std::string message = "HTTP " + std::to_string(status);
    for (const auto* item : {&detail, &root}) {
        if (item->contains("message") && (*item)["message"].is_string()) {
            message = (*item)["message"].get<std::string>().substr(0, 1024);
            break;
        }
    }
    return {classifyHttpStatus(status), status, message};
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
    return type == APIErrorType::BALANCE_RESERVED
        || type == APIErrorType::RATE_LIMIT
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
            const int limit = e.type == APIErrorType::BALANCE_RESERVED ? (std::min)(2, maxRetries) : maxRetries;
            if (!isRetryable(e.type) || attempt > limit || (canRetry && !canRetry())) {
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
                         e.what(), attempt, limit, delayMs);
            if (onRetry) onRetry(attempt, limit, delayMs, e.type);
            if (!waitForRetry(delayMs, abortFlag)) return;
        }
    }
}

} // namespace closecrab
