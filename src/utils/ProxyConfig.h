#pragma once
// Shared HTTP proxy resolution for ALL outbound curl requests.
//
// PROBLEM this fixes: only RemoteAPIClient and LicenseGate honored the proxy
// setting. WebSearch/WebFetch/UpdateChecker/Bridge/OpenAI-compat did NOT — so on
// a network behind the GFW (or any corporate proxy), those features time out
// (e.g. api.duckduckgo.com is blocked in mainland China → "Search failed:
// Timeout was reached"). Centralizing it here means every curl call can opt in
// with one line and they all behave consistently.
//
// Priority: CLOSECRAB_PROXY > https_proxy > HTTPS_PROXY > http_proxy > HTTP_PROXY
//           > config.yaml `proxy:`. Set CLOSECRAB_NO_PROXY=1 to force-disable.
#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <cstdlib>
#include "../config/Config.h"

namespace closecrab {

inline bool proxyForceDisabled() {
    const char* v = std::getenv("CLOSECRAB_NO_PROXY");
    if (v && (std::string(v) == "1" || std::string(v) == "true")) return true;

    // Desktop connection profiles use this value to disable inherited proxy
    // settings for one session without changing the user's core config.
    std::string configured = Config::getInstance().getString("proxy", "");
    std::transform(configured.begin(), configured.end(), configured.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return configured == "direct";
}

inline std::string resolveProxyUrl() {
    if (proxyForceDisabled()) return "";
    const char* envVars[] = {
        "CLOSECRAB_PROXY", "https_proxy", "HTTPS_PROXY", "http_proxy", "HTTP_PROXY"
    };
    for (const char* var : envVars) {
        const char* val = std::getenv(var);
        if (val && val[0] != '\0') return val;
    }
    // Fallback: config.yaml `proxy:`
    std::string cfgProxy = Config::getInstance().getString("proxy", "");
    if (!cfgProxy.empty()) return cfgProxy;
    return "";
}

// Return true only when this attempt was configured to go through a proxy.
inline bool applyProxyToCurl(CURL* curl, bool forceDirect = false) {
    if (!curl) return false;
    if (forceDirect || proxyForceDisabled()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, "");      // ignore env-inherited proxy
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        return false;
    }
    std::string proxy = resolveProxyUrl();
    if (!proxy.empty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, proxy.c_str());
        return true;
    }
    return false;
}

// An absent HTTP status alone does not prove a POST was never sent.
inline bool proxyFailedBeforeUpload(CURL* curl, CURLcode result, long httpStatus) {
    if (httpStatus || (result != CURLE_SSL_CONNECT_ERROR && result != CURLE_COULDNT_CONNECT &&
                       result != CURLE_OPERATION_TIMEDOUT && result != CURLE_COULDNT_RESOLVE_PROXY &&
                       result != CURLE_SEND_ERROR && result != CURLE_RECV_ERROR)) return false;
    curl_off_t uploaded = 0;
    long tunnelStatus = 0;
    return curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &uploaded) == CURLE_OK && uploaded == 0 &&
           curl_easy_getinfo(curl, CURLINFO_HTTP_CONNECTCODE, &tunnelStatus) == CURLE_OK &&
           (tunnelStatus == 0 || tunnelStatus == 200);
}

} // namespace closecrab
