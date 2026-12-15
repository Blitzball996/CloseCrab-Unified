#pragma once

#include <string>
#include <map>
#include <set>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <cctype>
#include "../permissions/PermissionEngine.h"
#include "CostTracker.h"

namespace closecrab {

// ============================================================
// Model usage tracking
// ============================================================

struct ModelUsage {
    int64_t inputTokens = 0;
    int64_t outputTokens = 0;
    int64_t cacheReadTokens = 0;
    int64_t cacheWriteTokens = 0;
    double costUSD = 0.0;
};

// ============================================================
// Thinking configuration
// ============================================================

struct ThinkingConfig {
    bool enabled = false;
    int budgetTokens = 10000;
    // Codex-style selection. Provider adapters resolve UI aliases such as
    // "ultra" and "persistent" to model/API-specific values.
    std::string effort = "xhigh";
};

// Normalize a user-supplied effort string without resolving model-dependent
// aliases. Provider adapters do that when building the API request.
// Returns "" for malformed values. Besides presets, accept bounded model-defined
// effort identifiers so model catalogs can add levels without a core release.
inline std::string normalizeEffortLevel(std::string level) {
    for (auto& c : level) c = (char)std::tolower((unsigned char)c);
    if (level == "ultracode") return "ultra";
    if (level == "extra high" || level == "extra-high") return "xhigh";
    if (level == "none" || level == "minimal" || level == "low" || level == "medium" || level == "high" ||
        level == "xhigh" || level == "max" || level == "ultra" || level == "persistent") return level;
    if (!level.empty() && level.size() <= 40 &&
        std::isalpha((unsigned char)level.front()) &&
        std::all_of(level.begin(), level.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_';
        })) return level;
    return "";
}

// Apply an already-normalized level. Native effort drives reasoning depth on
// capable models and the legacy thinking block is NOT sent alongside it (the
// two conflict), so budgetTokens here is only the fallback for models without
// native effort support. Shared by /effort, config.yaml and --effort so all
// three paths set exactly the same state.
inline void applyEffortLevel(ThinkingConfig& tc, const std::string& level) {
    tc.effort = level;
    if (level == "minimal")    tc.budgetTokens = 1024;
    else if (level == "low")   tc.budgetTokens = 5000;
    else if (level == "medium") tc.budgetTokens = 10000;
    else if (level == "high")   tc.budgetTokens = 20000;
    else                        tc.budgetTokens = 32000;  // xhigh / max / ultra
    if (level == "none" || level == "persistent") tc.budgetTokens = 0;
    tc.enabled = (level != "none" && level != "persistent");
}

// ============================================================
// AppState — 全局应用状态
// 对标 JackProAi BootstrapState + AppState
// ============================================================

struct AppState {
    // Project / Session
    std::string originalCwd;
    std::string projectRoot;
    std::string sessionId;
    std::string parentSessionId;

    // Model
    std::string currentModel;
    std::string fallbackModel;

    // Absolute path of the loaded config.yaml (so /api and the banner can show it
    // and write back to the right file on every OS).
    std::string configPath;

    // Cost tracking
    std::atomic<double> totalCostUSD{0.0};
    std::atomic<double> totalAPIDuration{0.0};
    std::atomic<double> totalToolDuration{0.0};
    std::map<std::string, ModelUsage> modelUsage;
    std::mutex usageMutex;

    // Modes
    PermissionMode permissionMode = PermissionMode::DEFAULT;
    bool planMode = false;
    bool fastMode = false;
    bool priorityProcessing = false;
    bool explicitEffort = false;
    bool vimMode = false;
    bool voiceEnabled = false;
    bool coordinatorMode = false;  // claude-code coordinator: orchestrate workers only
    ThinkingConfig thinkingConfig;

    // Limits
    int maxTurns = 0;          // 0 = unlimited
    double maxBudgetUsd = 0.0; // 0 = unlimited

    // Flags
    bool verbose = false;
    bool bypassPermissionsAvailable = false;

    // CLAUDE.md content (cached)
    std::string claudeMdContent;

    // ---- Methods ----

    void trackUsage(const std::string& model, int64_t inputTokens, int64_t outputTokens,
                    int64_t cacheRead = 0, int64_t cacheWrite = 0) {
        std::lock_guard<std::mutex> lock(usageMutex);
        auto& u = modelUsage[model];
        u.inputTokens += inputTokens;
        u.outputTokens += outputTokens;
        u.cacheReadTokens += cacheRead;
        u.cacheWriteTokens += cacheWrite;

        // Also track in CostTracker for pricing calculation
        CostTracker::getInstance().track(model, inputTokens, outputTokens, cacheRead, cacheWrite);
        totalCostUSD.store(CostTracker::getInstance().getTotalCost());
    }

    double getTotalCost() const {
        return totalCostUSD.load();
    }
};

} // namespace closecrab
