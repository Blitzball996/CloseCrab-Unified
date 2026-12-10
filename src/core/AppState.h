#pragma once

#include <string>
#include <map>
#include <set>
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
    // Reasoning effort level. GPT-compatible APIs also accept "none" and
    // "minimal". Claude effort-capable models receive output_config.effort.
    std::string effort = "xhigh";
};

// Normalize a user-supplied effort string. Accepts any case plus the
// "ultra"/"ultracode" aliases (Claude Code's ultracode runs at xhigh).
// Returns "" for unsupported values.
inline std::string normalizeEffortLevel(std::string level) {
    for (auto& c : level) c = (char)std::tolower((unsigned char)c);
    if (level == "ultra" || level == "ultracode" || level == "extra high" ||
        level == "extra-high") return "xhigh";
    if (level == "none" || level == "minimal" || level == "low" || level == "medium" || level == "high" ||
        level == "xhigh" || level == "max") return level;
    return "";
}

// Apply an already-normalized level. Native effort drives reasoning depth on
// capable models and the legacy thinking block is NOT sent alongside it (the
// two conflict), so budgetTokens here is only the fallback for models without
// native effort support. Shared by /effort, config.yaml and --effort so all
// three paths set exactly the same state.
inline void applyEffortLevel(ThinkingConfig& tc, const std::string& level) {
    tc.effort = level;
    if (level == "low")         tc.budgetTokens = 5000;
    else if (level == "medium") tc.budgetTokens = 10000;
    else if (level == "high")   tc.budgetTokens = 20000;
    else                        tc.budgetTokens = 32000;  // xhigh / max
    if (level == "none" || level == "minimal") tc.budgetTokens = 0;
    tc.enabled = (level != "none" && level != "minimal" && level != "low");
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
