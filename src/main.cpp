#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <dbghelp.h>
#ifdef ERROR
#undef ERROR
#endif
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>   // _NSGetExecutablePath
#elif defined(__linux__)
#include <unistd.h>        // readlink
#endif

// Version string — injected by CMake (target_compile_definitions). Fallback keeps
// non-CMake builds compiling; CMake is the single source of truth.
#ifndef CLOSECRAB_VERSION
#define CLOSECRAB_VERSION "dev"
#endif

#include <iostream>
#include <string>
#include <memory>
#include <vector>
#include <fstream>
#include <filesystem>
#include <csignal>
#include <cstdlib>
#include <sstream>
#include <iomanip>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <CLI/CLI.hpp>

#include "core/QueryEngine.h"
#include "core/AppState.h"
#include "core/SessionManager.h"
#include "core/TranscriptStore.h"
#include "core/SessionRouter.h"
#include "core/ThreadPool.h"
#include "memory/MemorySystem.h"
#include "llm/LLMEngine.h"
#include "config/Config.h"
#include "config/SettingsManager.h"
#include "tools/ToolRegistry.h"
#include "commands/CommandRegistry.h"
#include "permissions/PermissionEngine.h"
#include "core/PermissionManager.h"
#include "api/APIClient.h"
#include "api/LocalLLMClient.h"
#include "api/RemoteAPIClient.h"
#include "api/OpenAICompatClient.h"
#include "core/GoalSession.h"
#include "utils/StringUtils.h"
#include "utils/UUID.h"
#include "api/SwitchableAPIClient.h"
#include "moe/MoELLMClient.h"

// Tools
// FileReadTool: when built with USE_ENHANCED_FILE_READ (default ON), the
// enhanced variant adds native image (stb), PDF, Jupyter notebook, security
// checks and smart error hints. USE_ASYNC_FILE_READ swaps in the thread-pool
// batch variant. Both fall back to the base tool when the flags are off.
#if defined(CLOSECRAB_ASYNC_FILE_READ)
#include "tools/FileReadTool/FileReadTool_Async.h"
#elif defined(CLOSECRAB_ENHANCED_FILE_READ)
#include "tools/FileReadTool/FileReadTool_Enhanced.h"
#else
#include "tools/FileReadTool/FileReadTool.h"
#endif
#include "tools/FileWriteTool/FileWriteTool.h"
#include "tools/FileEditTool/FileEditTool.h"
#include "tools/GlobTool/GlobTool.h"
#include "tools/GrepTool/GrepTool.h"
#include "tools/BashTool/BashTool.h"
#include "tools/AskUserQuestionTool/AskUserQuestionTool.h"
#include "tools/TodoWriteTool/TodoWriteTool.h"
#include "tools/TaskTools/TaskTools.h"
#include "tools/WebTools/WebTools.h"
#include "tools/MiscTools/MiscTools.h"
#include "tools/AgentTool/AgentTool.h"
#include "tools/ToolSearchTool/ToolSearchTool.h"
#include "agents/AgentManager.h"
#include "services/AgentProgress.h"
#include "tools/WorkflowTools/WorkflowTools.h"
#include "tools/CronTools/CronTools.h"
#include "tools/MCPTools/MCPTools.h"
#include "tools/SkillTool/SkillTool.h"
#include "tools/NotebookEditTool/NotebookEditTool.h"
#include "tools/LSPTool/LSPTool.h"
#include "tools/PowerShellTool/PowerShellTool.h"
#include "tools/REPLTool/REPLTool.h"
#include "tools/TeamTools/TeamTools.h"
#include "tools/ConfigTool/ConfigTool.h"
#include "tools/SystemTools/SystemTools.h"
#include "tools/DiscoverSkillsTool/DiscoverSkillsTool.h"
#include "tools/SnipTool/SnipTool.h"
#include "tools/VerifyPlanTool/VerifyPlanTool.h"
#include "tools/WebBrowserTool/WebBrowserTool.h"
#include "tools/MonitorTool/MonitorTool.h"
#include "tools/ReverseTool/ReverseTool.h"
#include "tools/ImageInputTool/ImageInputTool.h"
#include "tools/DebuggerTool/DebuggerTool.h"
#include "tools/SystemInfoTool/SystemInfoTool.h"
#ifdef _WIN32
#include "tools/ComputerUseTool/ComputerUseTool.h"
#endif
#include "tools/ExtraTools/ExtraTools.h"
#include "mcp/MCPClient.h"
#include "mcp/MCPElicitationHandler.h"
#include "plugins/PluginManager.h"
#include "core/CostTracker.h"
#include "core/PolicyLimits.h"
#include "git/GitManager.h"
#include "voice/VoiceEngine.h"
#include "hooks/HookManager.h"
#include "memory/MemoryExtractor.h"
#include "ui/TerminalUI.h"
#include "ui/VimMode.h"
#include "network/HttpServer.h"
#include "network/MobileWebSocket.h"
#include "ui/KeyboardSelector.h"
#include "ui/OutputCollapse.h"
#include "utils/SyntaxHighlight.h"

// Commands
#include "commands/GitCommands.h"
#include "commands/SessionCommands.h"
#include "services/SessionAutoSave.h"
#include "commands/AdvancedCommands.h"
#include "commands/ExtendedCommands.h"

#include <curl/curl.h>
#include "license/LicenseGate.h"
#include "update/Updater.h"
#include "ui/ConsoleInputGuard.h"
#include "ui/PosixTty.h"
#include "network/LocalDesktopBridge.h"

#ifdef _WIN32
#include <windows.h>
#include <conio.h>
#pragma comment(lib, "ws2_32.lib")
#endif
#include <thread>
#include <atomic>
#include <deque>
#include <mutex>

namespace fs = std::filesystem;
using namespace closecrab;

static std::unique_ptr<QueryEngine> g_queryEngine;

// Console-input ownership is now tracked by the shared ConsoleInputGuard
// (ui/ConsoleInputGuard.h): consoleInputBusy() is true while ANY interactive
// prompt (permission prompt, AskUserQuestion — both via KeyboardSelector) is
// reading the console. The per-turn key-watcher checks it and yields so two
// threads never call _getch() on the same console (that races and hard-crashes
// — the "typing during AI generation" 闪退). See KeyboardSelector::select.

static void signalHandler(int) {
    if (g_queryEngine) g_queryEngine->interrupt();
}

#ifdef _WIN32
// Console control handler — fires on window-close (the X button / CTRL_CLOSE_EVENT),
// logoff, shutdown, and Ctrl-C/Ctrl-Break. The normal end-of-main save path only
// runs on /exit, so without this an abrupt close lost the current session. The
// JSONL transcript is append-only, so all we must do is flush the not-yet-written
// delta. Windows gives a close handler only ~5s and runs it on a separate thread,
// so we do the MINIMUM: flush the transcript, nothing else (no MCP teardown, etc).
static BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            // Interactive interrupt: just abort the current turn, keep running.
            if (g_queryEngine) g_queryEngine->interrupt();
            return TRUE;
        case CTRL_CLOSE_EVENT:   // window X
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            // Process is about to die — persist current progress before it does.
            if (g_queryEngine) {
                try { g_queryEngine->flushTranscript(); } catch (...) {}
            }
            return TRUE;
        default:
            return FALSE;
    }
}
#endif

// Register built-in commands
static void registerBuiltinCommands(CommandRegistry& reg) {
    reg.registerCommand(std::make_unique<SimpleCommand>(
        "help", "Show available commands",
        [](const std::string&, CommandContext& ctx) {
            auto& reg = CommandRegistry::getInstance();
            ctx.print(reg.getHelpText());
            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "quit", "Exit the program",
        [](const std::string&, CommandContext&) {
            return CommandResult::quit();
        },
        std::vector<std::string>{"exit", "q"}
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "clear", "Clear conversation history",
        [](const std::string&, CommandContext& ctx) {
            if (ctx.queryEngine) ctx.queryEngine->clearMessages();
            ctx.print("Conversation cleared.\n");
            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "model", "Show / change model  (/model <name> persists to config.yaml)",
        [](const std::string& args, CommandContext& ctx) {
            if (args.empty()) {
                ctx.print("Current model: " + ctx.appState->currentModel + "\n\n");
                // Try to list upstream models via the live API client
                auto* connection=dynamic_cast<closecrab::SwitchableAPIClient*>(ctx.apiClient);
                auto pinned=connection?connection->snapshot():std::shared_ptr<closecrab::APIClient>{};
                auto* remote = dynamic_cast<closecrab::RemoteAPIClient*>(pinned?pinned.get():ctx.apiClient);
                if (remote) {
                    ctx.print("Fetching models from upstream ...\n");
                    auto models = remote->listModels();
                    if (!models.empty()) {
                        ctx.print("Available models:\n");
                        for (const auto& m : models) ctx.print("  " + m + "\n");
                    } else {
                        ctx.print("(upstream did not return a model list — common models:)\n");
                        ctx.print("  claude-opus-4-8\n");
                        ctx.print("  claude-sonnet-5\n");
                        ctx.print("  claude-haiku-4-5-20251001\n");
                    }
                }
                ctx.print("\nTo switch:  /model <model-id>\n");
            } else {
                ctx.appState->currentModel = args;
                // Also update the live API client so the change is immediate
                auto* connection=dynamic_cast<closecrab::SwitchableAPIClient*>(ctx.apiClient);
                auto pinned=connection?connection->snapshot():std::shared_ptr<closecrab::APIClient>{};
                auto* remote = dynamic_cast<closecrab::RemoteAPIClient*>(pinned?pinned.get():ctx.apiClient);
                if (remote) remote->setModel(args);
                // Persist to config.yaml so the change survives restart
                bool saved = Config::getInstance().setString("api.model", args);
                if (saved) {
                    ctx.print("Model set to: " + args + " (saved to config)\n");
                } else {
                    ctx.print("Model set to: " + args + " (session only -- config not writable)\n");
                }
            }
            return CommandResult::ok();
        }
    ));

    // /profile [<name>]  — list profiles or switch url+api_key+model in one command.
    // Profiles are defined in config.yaml under the `profiles:` key.
    reg.registerCommand(std::make_unique<SimpleCommand>(
        "profile", "Show or switch provider profile (url + api_key + model in one shot)",
        [](const std::string& args, CommandContext& ctx) {
            auto& cfg = Config::getInstance();
            if (args.empty()) {
                ctx.print("Defined profiles (switch with /profile <name>):\n");
                // Use getMapKeys to enumerate ALL profiles the user defined in config.yaml
                auto profiles = cfg.getMapKeys("profiles");
                if (profiles.empty()) {
                    ctx.print("  (none found -- add a profiles: block to config.yaml)\n");
                    ctx.print("  Example:\n");
                    ctx.print("    profiles:\n");
                    ctx.print("      myproxy:\n");
                    ctx.print("        url: \"https://my-proxy.example.com/\"\n");
                    ctx.print("        api_key: \"sk-...\"\n");
                    ctx.print("        model: \"claude-opus-4-8\"\n");
                } else {
                    for (const auto& name : profiles) {
                        std::string url   = cfg.getString("profiles." + name + ".url");
                        std::string model = cfg.getString("profiles." + name + ".model");
                        ctx.print("  " + name + "  ->  " + url + "  [" + model + "]\n");
                    }
                }
                ctx.print("\nCurrent model: " + ctx.appState->currentModel + "\n");
                return CommandResult::ok();
            }

            // Look up the profile
            std::string profileUrl   = cfg.getString("profiles." + args + ".url");
            std::string profileKey   = cfg.getString("profiles." + args + ".api_key");
            std::string profileModel = cfg.getString("profiles." + args + ".model");

            if (profileUrl.empty()) {
                ctx.print("Profile '" + args + "' not found in config.yaml.\n");
                ctx.print("Run /profile to see available profiles.\n");
                return CommandResult::fail("profile not found");
            }

            // Apply to live client
            auto* connection=dynamic_cast<closecrab::SwitchableAPIClient*>(ctx.apiClient);
            auto pinned=connection?connection->snapshot():std::shared_ptr<closecrab::APIClient>{};
            auto* remote = dynamic_cast<closecrab::RemoteAPIClient*>(pinned?pinned.get():ctx.apiClient);
            if (remote) {
                remote->setBaseUrl(profileUrl);
                if (!profileKey.empty())   remote->setApiKey(profileKey);
                if (!profileModel.empty()) remote->setModel(profileModel);
            }

            // Apply to AppState
            if (!profileModel.empty()) ctx.appState->currentModel = profileModel;

            // Persist the three values back to config.yaml (active defaults)
            cfg.setString("api.base_url", profileUrl);
            if (!profileKey.empty())   cfg.setString("api.api_key", profileKey);
            if (!profileModel.empty()) cfg.setString("api.model",   profileModel);

            ctx.print("Switched to profile: " + args + "\n");
            ctx.print("  URL:   " + profileUrl + "\n");
            ctx.print("  Model: " + (profileModel.empty() ? "(unchanged)" : profileModel) + "\n");
            ctx.print("(saved to config.yaml)\n");
            return CommandResult::ok();
        }
    ));
    // /update — same logic as --update but inline in the REPL (doesn't exit)
    reg.registerCommand(std::make_unique<SimpleCommand>(
        "update", "Check for a newer release and self-update",
        [](const std::string&, CommandContext& ctx) {
            ctx.print("Checking for updates ...\n");
            auto info = closecrab::checkForUpdate();
            if (!info.errorMsg.empty()) {
                ctx.print("Update check failed: " + info.errorMsg + "\n");
                return CommandResult::fail(info.errorMsg);
            }
            ctx.print("Current: v" + info.currentVersion + "\n");
            ctx.print("Latest:  v" + info.latestVersion  + "\n");
            if (!info.hasUpdate) {
                ctx.print("Already up to date.\n");
                return CommandResult::ok();
            }
            ctx.print("Downloading " + info.assetName + " ...\n");
            if (closecrab::installUpdate(info)) {
                ctx.print("Updated to v" + info.latestVersion +
                          ". Restart CloseCrab to apply.\n");
            } else {
                ctx.print("Update failed: " + info.errorMsg + "\n");
            }
            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "status", "Show session status",
        [](const std::string&, CommandContext& ctx) {
            TableFormatter table;
            table.addRow({"Property", "Value"});
            table.addRow({"Session", ctx.queryEngine->getSessionId()});
            table.addRow({"Model", ctx.appState->currentModel});
            table.addRow({"Messages", std::to_string(ctx.queryEngine->getMessages().size())});

            std::ostringstream cost;
            cost << std::fixed << std::setprecision(4) << "$" << ctx.appState->getTotalCost();
            table.addRow({"Cost", cost.str()});
            table.addRow({"Permissions", PermissionEngine::getInstance().getModeName()});
            table.addRow({"Plan mode", ctx.appState->planMode ? "ON" : "OFF"});
            table.addRow({"Thinking", ctx.appState->thinkingConfig.enabled ? "ON" : "OFF"});
            ctx.print(table.render());
            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "permissions", "Show or change permission mode (default/auto/bypass)",
        [](const std::string& args, CommandContext& ctx) {
            auto& pe = PermissionEngine::getInstance();
            if (args.empty()) {
                ctx.print("Permission mode: " + pe.getModeName() + "\n");
            } else if (args == "default") {
                pe.setMode(PermissionMode::DEFAULT);
                ctx.print("Permission mode set to: default\n");
            } else if (args == "auto") {
                pe.setMode(PermissionMode::AUTO);
                ctx.print("Permission mode set to: auto\n");
            } else if (args == "bypass") {
                pe.setMode(PermissionMode::BYPASS);
                ctx.print("Permission mode set to: bypass\n");
            } else {
                ctx.print("Usage: /permissions [default|auto|bypass]\n");
            }
            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "tools", "List available tools",
        [](const std::string&, CommandContext& ctx) {
            ctx.print(ctx.toolRegistry->toSystemPromptDescription());
            return CommandResult::ok();
        },
        std::vector<std::string>{"skills"}
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "cost", "Show API cost summary",
        [](const std::string&, CommandContext& ctx) {
            auto& tracker = CostTracker::getInstance();

            TableFormatter table;
            table.addRow({"Model", "Input", "Output", "Cost"});

            std::lock_guard<std::mutex> lock(ctx.appState->usageMutex);
            for (const auto& [model, usage] : ctx.appState->modelUsage) {
                std::ostringstream cost;
                cost << std::fixed << std::setprecision(4) << "$" << usage.costUSD;
                table.addRow({
                    model,
                    std::to_string(usage.inputTokens) + " tok",
                    std::to_string(usage.outputTokens) + " tok",
                    cost.str()
                });
            }

            std::ostringstream total;
            total << std::fixed << std::setprecision(4) << "$" << tracker.getTotalCost();
            table.addRow({"TOTAL", "", "", total.str()});

            ctx.print(table.render());

            // Show context usage estimate
            int msgTokens = 0;
            for (const auto& m : ctx.queryEngine->getMessages()) {
                msgTokens += (int)m.getText().size() / 4;
            }
            ctx.print("\nContext: ~" + std::to_string(msgTokens) + " tokens in " +
                      std::to_string(ctx.queryEngine->getMessages().size()) + " messages\n");

            return CommandResult::ok();
        }
    ));

    reg.registerCommand(std::make_unique<SimpleCommand>(
        "audit", "Show permission audit log",
        [](const std::string&, CommandContext& ctx) {
            auto log = PermissionEngine::getInstance().getAuditLog();
            if (log.empty()) { ctx.print("No audit entries.\n"); }
            else { for (const auto& e : log) ctx.print(e + "\n"); }
            return CommandResult::ok();
        }
    ));
}

#ifdef _WIN32
// Convert a wide string (from ReadConsoleW) to UTF-8, stripping trailing \r\n.
static std::string wideToUtf8Line(const wchar_t* buf, DWORD read) {
    if (read == 0) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, (int)read, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, (int)read, &utf8[0], len, nullptr, nullptr);
    while (!utf8.empty() && (utf8.back() == '\n' || utf8.back() == '\r')) utf8.pop_back();
    return utf8;
}

// Read one logical "message" from the console.
//
// Paste detection: when the user pastes multiple lines, all the text lands in
// the console input buffer almost instantaneously. We exploit this: after
// reading the first line, we peek at the input buffer. If there are already
// more KEY_EVENT records waiting (i.e. the next line is already there) we keep
// reading and concatenate lines with '\n', building up the full pasted block
// before returning. Normal single-line typing has a ~0-record buffer between
// Enter and the next keystroke — so ordinary input is never affected.
static std::string getUserInput() {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    std::string result;
    bool first = true;
    while (true) {
        // If not the first iteration, check if more input is already buffered.
        if (!first) {
            DWORD avail = 0;
            if (!GetNumberOfConsoleInputEvents(hIn, &avail) || avail == 0)
                break; // nothing pending → we have the full paste, return it
            // Peek to see if there are actual KEY_DOWN events (not just mouse/focus noise)
            INPUT_RECORD peekBuf[64];
            DWORD peeked = 0;
            if (!PeekConsoleInputW(hIn, peekBuf, 64, &peeked) || peeked == 0)
                break;
            bool hasKey = false;
            for (DWORD i = 0; i < peeked; i++) {
                if (peekBuf[i].EventType == KEY_EVENT &&
                    peekBuf[i].Event.KeyEvent.bKeyDown &&
                    peekBuf[i].Event.KeyEvent.uChar.UnicodeChar != 0)
                { hasKey = true; break; }
            }
            if (!hasKey) break; // only mouse/focus records → done
        }
        first = false;

        wchar_t buf[65536];
        DWORD read = 0;
        if (ReadConsoleW(hIn, buf, 65535, &read, nullptr)) {
            std::string line = wideToUtf8Line(buf, read);
            if (!result.empty()) result += '\n';
            result += line;
        } else {
            // ReadConsoleW failed — fall back to getline
            std::string line;
            std::getline(std::cin, line);
            if (!result.empty()) result += '\n';
            result += line;
            break;
        }
    }
    return result;
}
#else
static std::string getUserInput() {
    std::string line;
    std::getline(std::cin, line);
    return line;
}
#endif

// ---- Per-turn console input mode ------------------------------------------
// While an AI turn is streaming we put the console into "raw" input mode: no
// echo, no line buffering. Combined with the Esc-only key-watcher this is what
// makes "during generation you can ONLY press Esc" actually hold — typed keys
// neither appear on screen nor pile up in the input buffer to leak into the
// next prompt (or race the streaming output and crash). Restored after the turn.
#ifdef _WIN32
static DWORD g_savedConsoleMode = 0;
static bool  g_consoleModeSaved = false;
static void enterTurnInputMode() {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(hIn, &mode)) {
        g_savedConsoleMode = mode;
        g_consoleModeSaved = true;
        // Drop echo + line input; keep processed input so Ctrl-C still works.
        SetConsoleMode(hIn, mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT));
    }
    FlushConsoleInputBuffer(hIn);  // discard anything typed just before the turn
}
static void leaveTurnInputMode() {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    FlushConsoleInputBuffer(hIn);  // discard anything typed DURING the turn
    if (g_consoleModeSaved) {
        SetConsoleMode(hIn, g_savedConsoleMode);
        g_consoleModeSaved = false;
    }
}
#else
// POSIX: put the terminal in raw mode for the turn so the Esc-watcher can read
// keys immediately and typed chars don't echo/leak. PosixTty restores cooked
// mode (and flushes pending input) on leave. Only the main thread calls these.
static void enterTurnInputMode() { closecrab::PosixTty::instance().enterRaw(); }
static void leaveTurnInputMode() { closecrab::PosixTty::instance().leaveRaw(); }
#endif

// Project-scoped guidance. Never traverse above the nearest repository.
static std::string loadClaudeMd(const std::string& projectRoot) {
    std::error_code ec;
    const auto cwd=fs::absolute(fs::u8path(projectRoot),ec);
    if(ec)return {};
    std::vector<fs::path> dirs;
    for(auto dir=cwd;;dir=dir.parent_path()){
        dirs.push_back(dir);
        if(fs::exists(dir/".git",ec)) break;
        if(dir==dir.parent_path()){ dirs={cwd}; break; }
    }
    std::string out;
    for(auto i=dirs.rbegin();i!=dirs.rend();++i){
        const auto agent=fs::is_regular_file(*i/"AGENTS.override.md",ec)?"AGENTS.override.md":"AGENTS.md";
        for(const char* file:{"CLAUDE.md",agent}){
            const auto path=*i/file;
            if(!fs::is_regular_file(path,ec)||fs::is_symlink(path,ec))continue;
            std::ifstream f(path,std::ios::binary);
            if(!f)continue;
            std::string text(16384,'\0');
            f.read(text.data(),text.size()); text.resize(f.gcount());
            if(out.size()+text.size()>65536)continue;
            out+="\nProject guidance ("+path.u8string()+", no additional permissions):\n"+ensureUtf8(text);
        }
    }
    return out;
}

// ---- Cross-platform config resolution -------------------------------------
// Directory containing the running executable (NOT the cwd). Used so a globally
// installed binary finds its sibling config/ folder on Windows.
static fs::path getExecutableDir() {
    try {
#if defined(_WIN32)
        wchar_t buf[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) return fs::path(std::wstring(buf, n)).parent_path();
#elif defined(__APPLE__)
        char buf[4096];
        uint32_t size = sizeof(buf);
        if (_NSGetExecutablePath(buf, &size) == 0)
            return fs::canonical(fs::path(buf)).parent_path();
#elif defined(__linux__)
        char buf[4096];
        ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) { buf[n] = '\0'; return fs::path(buf).parent_path(); }
#endif
    } catch (...) {}
    return fs::current_path();
}

// User home directory (~). On macOS/Linux this is where ~/.crab lives.
static fs::path getHomeDir() {
#if defined(_WIN32)
    if (const char* up = std::getenv("USERPROFILE")) return fs::path(up);
    const char* hd = std::getenv("HOMEDRIVE");
    const char* hp = std::getenv("HOMEPATH");
    if (hd && hp) return fs::path(std::string(hd) + hp);
#else
    if (const char* h = std::getenv("HOME")) return fs::path(h);
#endif
    return fs::current_path();
}

// Default config.yaml shipped when none exists yet. Mirrors config/config.yaml.
// IMPORTANT: provider defaults to "anthropic" so a fresh install talks to the
// hosted API out of the box (a brand-new machine has no local .gguf model).
static const char* kDefaultConfigYaml = R"YAML(# CloseCrab-Unified Configuration (auto-generated on first run)

server:
  port: 9001
  host: "127.0.0.1"

database:
  path: "data/closecrab.db"

logging:
  level: "info"

# Provider: local, anthropic, openai
provider: "anthropic"

api:
  base_url: "https://yikoulian.cc/"
  api_key: ""
  model: "claude-opus-4-7"
  fallback_model: "claude-sonnet-4-20250514"
  cache_ttl_minutes: 5

# Profiles — switch url + api_key + model in one command: /profile <name>
profiles:
  yikoulian:
    url: "https://yikoulian.cc/"
    api_key: ""
    model: "claude-opus-4-7"
  official:
    url: "https://api.anthropic.com/"
    api_key: ""
    model: "claude-opus-4-8"

# HTTP Proxy (optional). Also reads env: CLOSECRAB_PROXY, https_proxy, HTTPS_PROXY.
# Set CLOSECRAB_NO_PROXY=1 to force a direct connection ignoring proxy env vars.
proxy: ""

llm:
  model_path: "models/deepseek-moe-16b-chat.Q4_K_M.gguf"
  max_tokens: 4096
  temperature: 0.7

rag:
  embedding_model_path: "models/bge-small-zh/onnx/model_quantized.onnx"
  embedding_tokenizer_path: "models/bge-small-zh/tokenizer.json"
  reranker_model_path: "models/bge-reranker-base/onnx/model_uint8.onnx"
  reranker_tokenizer_path: "models/bge-reranker-base/tokenizer.json"
)YAML";

// The platform-canonical config location — also where we auto-create on first run.
//   Windows      : <exe_dir>/config/config.yaml   (sibling of the installed exe)
//   macOS/Linux  : ~/.crab/config.yaml            (same home as ~/.crab/settings.json)
static fs::path defaultConfigPath() {
#if defined(_WIN32)
    return getExecutableDir() / "config" / "config.yaml";
#else
    return getHomeDir() / ".crab" / "config.yaml";
#endif
}

// The single directory that holds ALL app-internal files (config, data/, logs,
// trace.log, crash.log). The process chdir's here at startup so the many relative
// paths scattered through the codebase ("data/...", "trace.log", "closecrab.log")
// all land in ONE place instead of wherever the user happened to launch from.
//   Windows      : <exe_dir>            (everything beside the installed exe)
//   macOS/Linux  : ~/.crab             (one tidy home folder)
//   Dev/portable : the launch cwd, IF it already has config/config.yaml — keeps
//                  source-checkout and portable-folder runs behaving as before.
static fs::path appDataDir(const fs::path& userCwd) {
    std::error_code ec;
    if (fs::exists(userCwd / "config" / "config.yaml", ec)) return userCwd;
#if defined(_WIN32)
    return getExecutableDir();
#else
    return getHomeDir() / ".crab";
#endif
}

// Resolve which config.yaml to load, creating a default if none is found.
// Search order (when the user did NOT pass -c/--config):
//   1. ./config/config.yaml             — running from a dev/source checkout
//   2. platform-canonical location      — global install (see defaultConfigPath)
//   3. <exe_dir>/config/config.yaml     — fallback bundle next to the binary (all OS)
//   4. /usr/local/etc/closecrab/...     — macOS/Linux .pkg install location
// If none exist, write kDefaultConfigYaml to the platform-canonical location.
static std::string resolveConfigPath() {
    std::vector<fs::path> candidates;
    candidates.push_back(fs::path("config") / "config.yaml");      // cwd (dev)
    candidates.push_back(defaultConfigPath());                      // canonical
    candidates.push_back(getExecutableDir() / "config" / "config.yaml");
#if !defined(_WIN32)
    candidates.push_back(fs::path("/usr/local/etc/closecrab/config.yaml"));
#endif
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) return c.string();
    }
    // None found → create the canonical default so the app is usable immediately.
    fs::path target = defaultConfigPath();
    try {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target);
        if (out.is_open()) {
            out << kDefaultConfigYaml;
            out.close();
            spdlog::info("No config found — created default at: {}", target.string());
            return target.string();
        }
        spdlog::warn("Could not write default config to {} — using built-in defaults", target.string());
    } catch (const std::exception& e) {
        spdlog::warn("Config auto-create failed ({}) — using built-in defaults", e.what());
    }
    return target.string();  // load() will fail gracefully and fall back to getters' defaults
}


int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    // Crash handler: write diagnostic info + stack trace to crash.log before dying.
    // This captures the exact reason for "闪退" that's otherwise invisible.
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* ep) -> LONG {
        FILE* f = fopen("crash.log", "a");
        if (f) {
            auto now = std::chrono::system_clock::now();
            auto t = std::chrono::system_clock::to_time_t(now);
            fprintf(f, "\n=== CRASH at %s", ctime(&t));
            fprintf(f, "Exception code: 0x%08lX\n", ep->ExceptionRecord->ExceptionCode);
            fprintf(f, "Address: 0x%p\n", ep->ExceptionRecord->ExceptionAddress);
            fprintf(f, "Fault address: 0x%p\n", (void*)ep->ExceptionRecord->ExceptionInformation[1]);
            fprintf(f, "Access type: %s\n", ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "READ" : "WRITE");
            fprintf(f, "RIP: 0x%p\n", (void*)ep->ContextRecord->Rip);
            fprintf(f, "RSP: 0x%p\n", (void*)ep->ContextRecord->Rsp);
            fprintf(f, "RBP: 0x%p\n", (void*)ep->ContextRecord->Rbp);

            // Stack trace using DbgHelp
            HANDLE process = GetCurrentProcess();
            HANDLE thread = GetCurrentThread();
            SymInitialize(process, NULL, TRUE);
            SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);

            STACKFRAME64 frame = {};
            frame.AddrPC.Offset = ep->ContextRecord->Rip;
            frame.AddrPC.Mode = AddrModeFlat;
            frame.AddrFrame.Offset = ep->ContextRecord->Rbp;
            frame.AddrFrame.Mode = AddrModeFlat;
            frame.AddrStack.Offset = ep->ContextRecord->Rsp;
            frame.AddrStack.Mode = AddrModeFlat;

            fprintf(f, "\nStack trace:\n");
            for (int i = 0; i < 64; i++) {
                if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame,
                                 ep->ContextRecord, NULL, SymFunctionTableAccess64,
                                 SymGetModuleBase64, NULL)) {
                    break;
                }
                if (frame.AddrPC.Offset == 0) break;

                char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME * sizeof(TCHAR)];
                PSYMBOL_INFO symbol = (PSYMBOL_INFO)buffer;
                symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
                symbol->MaxNameLen = MAX_SYM_NAME;

                DWORD64 displacement = 0;
                if (SymFromAddr(process, frame.AddrPC.Offset, &displacement, symbol)) {
                    IMAGEHLP_LINE64 line = {};
                    line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
                    DWORD lineDisp = 0;
                    if (SymGetLineFromAddr64(process, frame.AddrPC.Offset, &lineDisp, &line)) {
                        fprintf(f, "  [%d] %s+0x%llx at %s:%lu\n", i, symbol->Name,
                                displacement, line.FileName, line.LineNumber);
                    } else {
                        fprintf(f, "  [%d] %s+0x%llx\n", i, symbol->Name, displacement);
                    }
                } else {
                    fprintf(f, "  [%d] 0x%p\n", i, (void*)frame.AddrPC.Offset);
                }
            }

            SymCleanup(process);
            fflush(f);
            fclose(f);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    });

    // Also catch std::terminate (from uncaught exceptions in threads)
    std::set_terminate([]() {
        FILE* f = fopen("crash.log", "a");
        if (f) {
            auto now = std::chrono::system_clock::now();
            auto t = std::chrono::system_clock::to_time_t(now);
            fprintf(f, "\n=== TERMINATE at %s", ctime(&t));
            try { std::rethrow_exception(std::current_exception()); }
            catch (const std::exception& e) { fprintf(f, "Exception: %s\n", e.what()); }
            catch (...) { fprintf(f, "Unknown exception\n"); }
            fflush(f);
            fclose(f);
        }
        std::abort();
    });

    // Catch CRT invalid parameter errors (e.g. null ptr to memchr, negative length
    // to memmove, invalid UTF-8 to sprintf). Without this handler, these trigger
    // __fastfail(FAST_FAIL_INVALID_ARG) -> exception 0xC0000409 which bypasses
    // all SEH/VEH/terminate handlers and crashes silently. Common trigger: nlohmann
    // json's dump() calling CRT functions on malformed tool output strings.
    _set_invalid_parameter_handler([](const wchar_t* expr, const wchar_t* func,
                                       const wchar_t* file, unsigned line, uintptr_t) {
        FILE* f = fopen("crash.log", "a");
        if (f) {
            auto now = std::chrono::system_clock::now();
            auto t = std::chrono::system_clock::to_time_t(now);
            fprintf(f, "\n=== CRT INVALID PARAMETER at %s", ctime(&t));
            if (func) fprintf(f, "Function: %ls\n", func);
            if (expr) fprintf(f, "Expression: %ls\n", expr);
            if (file) fprintf(f, "File: %ls:%u\n", file, line);
            fflush(f);
            fclose(f);
        }
        // Don't call abort() — let it fall through to the default handler which
        // will invoke __fastfail. We just wanted to log before dying.
    });

    // Catch abort() calls (e.g. from vendored C libraries like tweetnacl_glue.c
    // randombytes() stub, or from ggml assertions in llama.cpp if local LLM enabled).
    // SIGABRT is raised before the process terminates, giving us one last chance
    // to write crash.log. Unlike the CRT invalid parameter case above (which can't
    // be fully intercepted), abort() does honor the signal handler.
    signal(SIGABRT, [](int) {
        FILE* f = fopen("crash.log", "a");
        if (f) {
            auto now = std::chrono::system_clock::now();
            auto t = std::chrono::system_clock::to_time_t(now);
            fprintf(f, "\n=== ABORT at %s", ctime(&t));
            fprintf(f, "abort() called (likely from C library or assertion failure)\n");
            fflush(f);
            fclose(f);
        }
        _exit(3); // Skip CRT cleanup and exit immediately
    });
#endif

    // Initialize CURL globally BEFORE any threads are created.
    // curl_global_init() is NOT thread-safe — if called implicitly from
    // curl_easy_init() while the Spinner thread is running, it causes a
    // race condition (segfault on Windows).
    curl_global_init(CURL_GLOBAL_ALL);

    // ---- CLI arguments ----
    CLI::App app{"CloseCrab-Unified - Local AI Assistant"};
    std::string configPath;   // empty = auto-resolve; set only when user passes -c
    std::string modelPath;
    std::string apiKey;
    std::string apiBaseUrl;
    std::string apiModel;
    std::string provider;
    bool verbose = false;

    app.add_option("-c,--config", configPath, "Config file path");
    std::string desktopTranscripts;
    app.add_option("--desktop-transcripts", desktopTranscripts, "Desktop transcript directory");
    app.add_option("-m,--model", modelPath, "Local model path override");
    app.add_option("--api-key", apiKey, "API key");
    app.add_option("--api-url", apiBaseUrl, "API base URL");
    app.add_option("--api-model", apiModel, "API model name (per-session override)");
    // Reasoning effort for this run. config.yaml `api.effort` is the persistent
    // default; this flag overrides it for one session (headless/-p runs too).
    std::string effortOverride;
    app.add_option("--effort", effortOverride,
                   "Reasoning effort: none|minimal|low|medium|high|xhigh|max|ultra|persistent");
    app.add_option("--provider", provider, "Provider: local, anthropic, openai");
    // --set-model: persist a new model name into config.yaml and exit.
    // Simpler than editing the YAML by hand, works on all platforms.
    std::string setModelPersist;
    app.add_option("--set-model", setModelPersist,
                   "Persist a new API model name to config.yaml and exit\n"
                   "  e.g. closecrab --set-model claude-sonnet-5");
    app.add_flag("-v,--verbose", verbose, "Verbose logging");
    // License / activation (序列号在线激活, see docs/序列号格式规范.md)
    std::string activateKey;
    std::string activateOfflineBlob;
    bool deactivate = false;
    bool licenseStatus = false;
    bool showDeviceId = false;
    app.add_option("--activate", activateKey, "Activate with a license key (CCST/CCPR-...) and exit");
    app.add_option("--activate-offline", activateOfflineBlob,
                   "Activate offline with a signed code (token|sig|edition) and exit");
    app.add_flag("--device-id", showDeviceId, "Print this machine's Device ID (for offline activation) and exit");
    app.add_flag("--deactivate", deactivate, "Remove local activation and exit");
    app.add_flag("--license-status", licenseStatus, "Show license / trial status and exit");
    // Self-update: check GitHub Releases and replace the binary if a newer version is available.
    bool doUpdate = false;
    app.add_flag("--update", doUpdate, "Check for a newer release and self-update if available");
    // Session continuity: by default we reuse the most recent session's ID so the
    // .jsonl transcript keeps growing (history stays in one file across runs),
    // but we do NOT preload past turns into context (that would bloat the very
    // first request and re-trigger the 503/504 we just fixed). --continue also
    // loads the past history into context; --new forces a brand-new session.
    // Session start policy (aligned with Claude Code / JackProAi):
    //   default       → brand-new session each launch (its own <id>.jsonl), so
    //                    separate topics across launches stay in SEPARATE
    //                    transcripts and /resume can tell them apart.
    //   --continue     → resume the most recent session AND preload its history.
    //   --reuse        → keep appending to the most recent session id WITHOUT
    //                    preloading history (the OLD default; kept for anyone who
    //                    relied on one ever-growing transcript).
    //   --new          → explicit fresh session (now the same as default; kept
    //                    for back-compat so existing launch scripts don't break).
    bool continueSession = false;
    bool forceNewSession = false;
    bool reuseSession = false;
    app.add_flag("--continue", continueSession, "Resume the most recent session AND load its history into context");
    app.add_flag("--new", forceNewSession, "Force a brand-new session (this is now the default)");
    app.add_flag("--reuse", reuseSession, "Reuse the most recent session id (append, don't preload history)");
    CLI11_PARSE(app, argc, argv);

    // ---- License commands (handle and exit before loading the app) ----
    if (showDeviceId) {
        std::cout << closecrab::LicenseGate::deviceId() << std::endl;
        return 0;
    }
    if (!activateKey.empty()) {
        auto res = closecrab::LicenseGate::activate(activateKey);
        std::cout << res.message << std::endl;
        return res.ok ? 0 : 1;
    }
    if (!activateOfflineBlob.empty()) {
        auto res = closecrab::LicenseGate::activateOffline(activateOfflineBlob);
        std::cout << res.message << std::endl;
        return res.ok ? 0 : 1;
    }
    if (deactivate) {
        closecrab::LicenseGate::deactivate();
        std::cout << "已清除本机激活信息。" << std::endl;
        return 0;
    }
    if (licenseStatus) {
        closecrab::LicenseGate::printStatus();
        return 0;
    }
    if (doUpdate) {
        std::cout << "Checking for updates ...\n";
        auto info = closecrab::checkForUpdate();
        if (!info.errorMsg.empty()) {
            std::cerr << "Update check failed: " << info.errorMsg << "\n";
            return 1;
        }
        std::cout << "Current: v" << info.currentVersion << "\n";
        std::cout << "Latest:  v" << info.latestVersion << "\n";
        if (!info.hasUpdate) {
            std::cout << "Already up to date.\n";
            return 0;
        }
        std::cout << "Downloading " << info.assetName << " ...\n";
        if (closecrab::installUpdate(info)) {
#ifdef _WIN32
            std::cout << "Update staged. Restart CloseCrab to apply v"
                      << info.latestVersion << ".\n";
#else
            std::cout << "Updated to v" << info.latestVersion
                      << ". Restart CloseCrab.\n";
#endif
            return 0;
        } else {
            std::cerr << "Update failed: " << info.errorMsg << "\n";
            return 1;
        }
    }

    // ---- Initialize spdlog BEFORE license check so its log line goes to stderr ----
    // stderr sink keeps the stdout banner clean (banner goes to stdout, logs to stderr)
    spdlog::set_level(verbose ? spdlog::level::debug : spdlog::level::info);
    try {
        auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>("closecrab.log", true);
        auto console_sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
        auto logger = std::make_shared<spdlog::logger>("multi", spdlog::sinks_init_list{console_sink, file_sink});
        logger->set_level(verbose ? spdlog::level::debug : spdlog::level::info);
        logger->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(logger);
    } catch (...) {}

    // ---- License gate: block / start trial countdown for unactivated copies ----
    if (!closecrab::LicenseGate::enforceAtStartup()) {
        return 1;
    }

    // ---- Consolidate all app-internal files into ONE directory --------------
    // Capture the user's launch directory FIRST (this stays the AI's project root
    // — file tools operate here via ctx.cwd, NOT the process cwd). Then chdir the
    // PROCESS into the app data dir so every relative path the app writes
    // (config/, data/, closecrab.log, trace.log, crash.log) lands in one place.
    std::string userProjectCwd = fs::current_path().string();
    {
        std::error_code ec;
        fs::path appDir = appDataDir(userProjectCwd);
        fs::create_directories(appDir, ec);
        fs::current_path(appDir, ec);   // portable chdir; AI still uses userProjectCwd
        if (ec) {
            // If chdir fails, stay put — files scatter but the app still runs.
            spdlog::warn("Could not switch to app dir {} ({})", appDir.string(), ec.message());
        }
    }

    // Load file-access permission rules from <project>/.closecrab/permissions.json
    // (falls back to built-in deny defaults: secrets, keys, .env, node_modules...).
    // Enforced by FileReadTool's read path. Loaded from the user's project cwd,
    // not the app data dir.
    closecrab::PermissionManager::getInstance().loadPermissions(userProjectCwd);

    // ---- Load config ----
    // If the user didn't pass -c/--config, resolve a per-OS location and
    // auto-create a default there on first run (Windows: <exe>/config/config.yaml,
    // macOS/Linux: ~/.crab/config.yaml).
    if (configPath.empty()) configPath = resolveConfigPath();
    auto& config = Config::getInstance();
    config.load(configPath);

    // --set-model: persist a new model name to config.yaml and exit.
    // e.g.  closecrab --set-model claude-sonnet-5
    if (!setModelPersist.empty()) {
        if (config.setString("api.model", setModelPersist)) {
            std::cout << "Model saved to " << configPath << ": " << setModelPersist << "\n";
            return 0;
        } else {
            std::cerr << "Failed to write config: " << configPath << "\n";
            return 1;
        }
    }

    // The AI's project root = where the user launched (NOT the app data dir we
    // chdir'd into above). All file tools resolve paths against this via ctx.cwd.
    std::string cwd = userProjectCwd;

    // Bucket session transcripts per project so /resume in this directory only
    // ever shows THIS project's history (fixes "resume 串项目" — every project was
    // sharing one flat data/transcripts dir under the app-data folder).
    if (!desktopTranscripts.empty() && std::getenv("CLOSECRAB_DESKTOP")) {
        auto root = fs::u8path(desktopTranscripts);
        if (!root.is_absolute()) {
            std::cerr << "Invalid desktop transcript directory\n";
            return 1;
        }
        closecrab::TranscriptStore::root() = std::move(root);
    }
    closecrab::TranscriptStore::setProject(userProjectCwd);

    // ---- Load settings.json ----
    auto& settings = SettingsManager::getInstance();
    settings.load(cwd);

    // ---- Initialize AppState ----
    AppState appState;
    appState.originalCwd = cwd;
    appState.projectRoot = cwd;
    appState.verbose = verbose;
    appState.configPath = configPath;   // so /api and the banner show the real path
    appState.claudeMdContent = loadClaudeMd(cwd);

    // ---- Reasoning effort ----
    // Priority: --effort > config.yaml api.effort > env CLOSECRAB_EFFORT >
    // the ThinkingConfig default (xhigh). Without this the level was set only by
    // /effort inside a session, so every restart silently fell back to xhigh and
    // there was no way to configure it from outside the REPL at all.
    {
        std::string effortSetting;
        if (const char* envEffort = std::getenv("CLOSECRAB_EFFORT")) effortSetting = envEffort;
        std::string cfgEffort = config.getString("api.effort", "");
        if (!cfgEffort.empty()) effortSetting = cfgEffort;      // config beats env (same as api.model)
        if (!effortOverride.empty()) effortSetting = effortOverride;  // CLI beats both

        if (!effortSetting.empty()) {
            std::string level = normalizeEffortLevel(effortSetting);
            if (level.empty()) {
                std::cerr << "Unknown effort '" << effortSetting << "' — keeping "
                          << appState.thinkingConfig.effort
                          << ". Valid: none, minimal, low, medium, high, xhigh, max, ultra, persistent.\n";
            } else {
                applyEffortLevel(appState.thinkingConfig, level);
            }
        }
    }

    // ---- Initialize components ----
    SessionManager sessionMgr(config.getString("database.path", "data/closecrab.db"));
    MemorySystem memory(config.getString("database.path", "data/closecrab.db"));

    // ---- Create API client ----
    std::unique_ptr<LLMEngine> llmEngine;
    std::unique_ptr<APIClient> apiClient;

    // Priority: CLI args > config.yaml > env vars
    // 1. Read from env vars first (lowest priority)
    if (apiKey.empty()) {
        const char* envKey = std::getenv("ANTHROPIC_AUTH_TOKEN");
        if (envKey) apiKey = envKey;
    }
    if (apiBaseUrl.empty()) {
        const char* envUrl = std::getenv("ANTHROPIC_BASE_URL");
        if (envUrl) apiBaseUrl = envUrl;
    }
    if (apiModel.empty()) {
        const char* envModel = std::getenv("ANTHROPIC_MODEL");
        if (envModel) apiModel = envModel;
    }
    if (provider.empty()) {
        const char* envProvider = std::getenv("CLAUDE_LOCAL_PROVIDER");
        if (envProvider && std::string(envProvider).length() > 0) provider = envProvider;
    }

    // 2. Override with config.yaml (higher priority than env vars)
    std::string configProvider = config.getString("provider", "");
    if (!configProvider.empty()) provider = configProvider;

    std::string configKey = config.getString("api.api_key", "");
    if (!configKey.empty()) apiKey = configKey;

    std::string configUrl = config.getString("api.base_url", "");
    if (!configUrl.empty()) apiBaseUrl = configUrl;

    std::string configModel = config.getString("api.model", "");
    if (!configModel.empty()) apiModel = configModel;

    if (provider == "anthropic") {
        if (apiBaseUrl.empty()) apiBaseUrl = "https://api.anthropic.com";
        if (apiModel.empty()) apiModel = "claude-sonnet-4-20250514";
        auto remote = std::make_unique<RemoteAPIClient>(apiKey, apiBaseUrl, apiModel);
        // Set fallback model for 503/529 auto-downgrade
        std::string fallback = config.getString("api.fallback_model", "claude-sonnet-4-20250514");
        if (fallback != apiModel) remote->setFallbackModel(fallback);
        // Effective prompt-cache TTL (minutes). Default 5 = measured yikoulian cap
        // (it ignores ttl:1h). Set api.cache_ttl_minutes: 60 for the official
        // Anthropic API to actually get 1h cache survival. Drives cache_control
        // ttl + P1 time-based microcompact gap threshold.
        int cacheTtl = config.getInt("api.cache_ttl_minutes", 5);
        remote->setCacheTtlMinutes(cacheTtl);
        appState.currentModel = apiModel;
        spdlog::info("Using Anthropic API: {} ({}, fallback={})", apiBaseUrl, apiModel, fallback);
        apiClient = std::move(remote);
    } else if (provider == "openai" || provider == "responses" || provider == "lmstudio" || provider == "siliconflow") {
        if (apiBaseUrl.empty()) apiBaseUrl = "http://127.0.0.1:1234";
        if (apiModel.empty()) apiModel = "default";
        auto oai = std::make_unique<OpenAICompatClient>(apiKey, apiBaseUrl, apiModel, provider=="responses");
        appState.currentModel = apiModel;
        spdlog::info("Using OpenAI-compatible API: {} ({})", apiBaseUrl, apiModel);
        apiClient = std::move(oai);
    } else if (provider == "local-moe") {
        // Local MoE engine: runs 125B+ models on consumer GPUs via VRAM+RAM+NVMe
        // expert tiering. closecrab-moe-engine is spawned invisibly as a subprocess;
        // all CloseCrab tools, agent loop, hooks, and MCP work identically.
        //
        // How 125B fits on 12 GB VRAM:
        //   GPU VRAM   → dense weights + KV cache + hot expert cache (~4000 slots)
        //   System RAM → all 24576 experts pinned (CPU computes misses in parallel)
        //   NVMe       → n-gram lookup table (~28 GB, read via OS page cache)
        // The engine predicts 1-2 tokens ahead which experts will fire and queues
        // PCIe DMA transfers so the GPU never stalls waiting for expert weights.
        [&]() {
            std::string modelPath = config.getString("moe.model_path", "");
            std::string modelId   = apiModel.empty()
                                  ? config.getString("moe.model_id", "")
                                  : apiModel;

            if (modelPath.empty()) {
                auto hw      = closecrab::moe::detectHardware();
                auto catalog = closecrab::moe::modelCatalog(hw);
                auto* rec    = closecrab::moe::recommendModel(catalog);
                spdlog::info("MoE hardware: {}", hw.summary);
                if (!hw.gpus.empty())
                    spdlog::info("MoE GPU: {} {:.0f} GB VRAM",
                                 hw.gpus[0].name, hw.gpus[0].vramGb);
                for (auto& m : catalog)
                    spdlog::info("  [{}] {} {} — {} ({:.0f} GB download)",
                        m.verdict, m.family, m.quant, m.verdictWords, m.downloadGb);
                if (rec) {
                    spdlog::info("MoE: recommended {} {} ({})",
                        rec->family, rec->quant, rec->verdictWords);
                    modelId   = rec->id;
                    modelPath = config.getString("moe.models_dir", "models/moe")
                              + "/" + rec->id;
                } else {
                    spdlog::error("MoE: no suitable model for this hardware. "
                        "Set moe.model_path in config.yaml or use /local to download one.");
                    apiClient = std::make_unique<RemoteAPIClient>("", "http://localhost", "none");
                    appState.currentModel = "none";
                    return;
                }
            }

            auto moeClient = std::make_unique<MoELLMClient>(modelId, modelPath);
            appState.currentModel = moeClient->getModelName();
            spdlog::info("MoE engine started: {}", appState.currentModel);
            apiClient = std::move(moeClient);
        }();
    } else if (provider == "local") {
        // Local LLM via llama.cpp
        std::string mpath = modelPath.empty()
            ? config.getString("llm.model_path", "")
            : modelPath;
        if (!mpath.empty() && fs::exists(mpath)) {
            int cpuMoe = config.getInt("gpu.cpu_moe", 0);
            llmEngine = std::make_unique<LLMEngine>(mpath, cpuMoe);
            apiClient = std::make_unique<LocalLLMClient>(llmEngine.get());
            appState.currentModel = "local:" + fs::path(mpath).filename().string();
            spdlog::info("Using local LLM: {}", mpath);
        } else {
            spdlog::warn("No model path specified and no API configured.");
            spdlog::warn("Use --provider anthropic/openai or --model <path>");
            apiClient = std::make_unique<RemoteAPIClient>("", "http://localhost", "none");
            appState.currentModel = "none";
        }
    }
    if(apiClient){
        auto engine=std::shared_ptr<LLMEngine>(std::move(llmEngine));
        auto initial=std::shared_ptr<APIClient>(apiClient.release(),[engine](APIClient* client){delete client;});
        apiClient=std::make_unique<SwitchableAPIClient>(std::move(initial));
    }
    auto& toolRegistry = ToolRegistry::getInstance();
    auto& cmdRegistry = CommandRegistry::getInstance();
    auto& permEngine = PermissionEngine::getInstance();

    // Load permission rules from settings
    auto permRules = settings.getPermissionRules();
    if (!permRules.empty()) permEngine.loadRules(permRules);

    // Register built-in commands
    registerBuiltinCommands(cmdRegistry);

    // Register extended commands
    // Git
    cmdRegistry.registerCommand(std::make_unique<CommitCommand>());
    cmdRegistry.registerCommand(std::make_unique<DiffCommand>());
    cmdRegistry.registerCommand(std::make_unique<BranchCommand>());
    cmdRegistry.registerCommand(std::make_unique<LogCommand>());
    cmdRegistry.registerCommand(std::make_unique<PushCommand>());
    cmdRegistry.registerCommand(std::make_unique<PullCommand>());
    cmdRegistry.registerCommand(std::make_unique<StashCommand>());
    cmdRegistry.registerCommand(std::make_unique<UndoCommand>());
    // Session
    cmdRegistry.registerCommand(std::make_unique<SessionCommand>());
    cmdRegistry.registerCommand(std::make_unique<NewSessionCommand>());
    cmdRegistry.registerCommand(std::make_unique<ResumeCommand>());
    cmdRegistry.registerCommand(std::make_unique<HistoryCommand>());
    cmdRegistry.registerCommand(std::make_unique<ExportCommand>());
    cmdRegistry.registerCommand(std::make_unique<CompactCommand>());
    cmdRegistry.registerCommand(std::make_unique<ContextCommand>());
    cmdRegistry.registerCommand(std::make_unique<EnvCommand>());
    cmdRegistry.registerCommand(std::make_unique<VersionCommand>());
    cmdRegistry.registerCommand(std::make_unique<FastCommand>());
    cmdRegistry.registerCommand(std::make_unique<ThinkingCommand>());
    // Advanced
#ifdef CLOSECRAB_HAS_ONNX
    cmdRegistry.registerCommand(std::make_unique<RAGCommand>());
#endif
    cmdRegistry.registerCommand(std::make_unique<SSDCommand>());
    cmdRegistry.registerCommand(std::make_unique<SandboxCommand>());
    cmdRegistry.registerCommand(std::make_unique<PlanCommand>());
    cmdRegistry.registerCommand(std::make_unique<DoctorCommand>());
    cmdRegistry.registerCommand(std::make_unique<InitCommand>());
    cmdRegistry.registerCommand(std::make_unique<LocalCommand>());
    cmdRegistry.registerCommand(std::make_unique<AddDirCommand>());
    cmdRegistry.registerCommand(std::make_unique<FilesCommand>());
    cmdRegistry.registerCommand(std::make_unique<ProviderCommand>());
    cmdRegistry.registerCommand(std::make_unique<ApiConfigCommand>());
    cmdRegistry.registerCommand(std::make_unique<ReloadCommand>());
    cmdRegistry.registerCommand(std::make_unique<BtwCommand>());
    // Extended commands (P2.5)
    cmdRegistry.registerCommand(std::make_unique<ReviewCommand>());
    cmdRegistry.registerCommand(std::make_unique<HooksCommand>());
    cmdRegistry.registerCommand(std::make_unique<MemoryCommand>());
    cmdRegistry.registerCommand(std::make_unique<TasksCommand>());
    cmdRegistry.registerCommand(std::make_unique<AgentsCommand>());
    cmdRegistry.registerCommand(std::make_unique<McpCommand>());
    // Extended commands batch 2
    cmdRegistry.registerCommand(std::make_unique<BriefCommand>());
    cmdRegistry.registerCommand(std::make_unique<PluginCommand>());
    cmdRegistry.registerCommand(std::make_unique<PrCommand>());
    cmdRegistry.registerCommand(std::make_unique<ShareCommand>());
    cmdRegistry.registerCommand(std::make_unique<SkillsCommand>());
    cmdRegistry.registerCommand(std::make_unique<CoordinatorCommand>());
    cmdRegistry.registerCommand(std::make_unique<VimCommand>());
    cmdRegistry.registerCommand(std::make_unique<VoiceCommand>());
    cmdRegistry.registerCommand(std::make_unique<ThemeCommand>());
    // Batch 3: high-value gap commands
    cmdRegistry.registerCommand(std::make_unique<IssueCommand>());
    cmdRegistry.registerCommand(std::make_unique<RenameCommand>());
    cmdRegistry.registerCommand(std::make_unique<CopyCommand>());
    cmdRegistry.registerCommand(std::make_unique<SummaryCommand>());
    cmdRegistry.registerCommand(std::make_unique<UsageCommand>());
    cmdRegistry.registerCommand(std::make_unique<EffortCommand>());
    cmdRegistry.registerCommand(std::make_unique<TagCommand>());
    cmdRegistry.registerCommand(std::make_unique<RewindCommand>());
    cmdRegistry.registerCommand(std::make_unique<PrCommentsCommand>());
    // Batch 4: medium-value gap commands
    cmdRegistry.registerCommand(std::make_unique<ThinkbackCommand>());
    cmdRegistry.registerCommand(std::make_unique<OutputStyleCommand>());
    cmdRegistry.registerCommand(std::make_unique<AutofixPrCommand>());
    cmdRegistry.registerCommand(std::make_unique<BughunterCommand>());
    cmdRegistry.registerCommand(std::make_unique<PassesCommand>());
    // v2 new commands
    cmdRegistry.registerCommand(std::make_unique<ConfigCommand>());
    cmdRegistry.registerCommand(std::make_unique<ModelCommand>());
    cmdRegistry.registerCommand(std::make_unique<CostCommand>());
    cmdRegistry.registerCommand(std::make_unique<PermissionsCommand>());
    cmdRegistry.registerCommand(std::make_unique<StatusCommand>());
    cmdRegistry.registerCommand(std::make_unique<ClearCommand>());
    cmdRegistry.registerCommand(std::make_unique<ForkCommand>());
    cmdRegistry.registerCommand(std::make_unique<SecurityReviewCommand>());
    cmdRegistry.registerCommand(std::make_unique<SandboxToggleCommand>());
    cmdRegistry.registerCommand(std::make_unique<KeybindingsCommand>());
    cmdRegistry.registerCommand(std::make_unique<PrivacySettingsCommand>());
    cmdRegistry.registerCommand(std::make_unique<RateLimitOptionsCommand>());
    cmdRegistry.registerCommand(std::make_unique<CommitPushPrCommand>());
    cmdRegistry.registerCommand(std::make_unique<ReleaseNotesCommand>());
    cmdRegistry.registerCommand(std::make_unique<StatsCommand>());
    cmdRegistry.registerCommand(std::make_unique<BridgeCommand>());
    cmdRegistry.registerCommand(std::make_unique<BuddyCommand>());
    cmdRegistry.registerCommand(std::make_unique<PeersCommand>());
    cmdRegistry.registerCommand(std::make_unique<WorkflowsCommand>());
    cmdRegistry.registerCommand(std::make_unique<OauthRefreshCommand>());
    spdlog::info("Registered {} commands", cmdRegistry.getCommandNames().size());
#if defined(CLOSECRAB_ASYNC_FILE_READ)
    toolRegistry.registerTool(std::make_unique<FileReadToolAsync>());
#elif defined(CLOSECRAB_ENHANCED_FILE_READ)
    toolRegistry.registerTool(std::make_unique<FileReadToolEnhanced>());
#else
    toolRegistry.registerTool(std::make_unique<FileReadTool>());
#endif
    toolRegistry.registerTool(std::make_unique<FileWriteTool>());
    toolRegistry.registerTool(std::make_unique<FileEditTool>());
    toolRegistry.registerTool(std::make_unique<GlobTool>());
    toolRegistry.registerTool(std::make_unique<GrepTool>());
    toolRegistry.registerTool(std::make_unique<BashTool>());
    toolRegistry.registerTool(std::make_unique<AskUserQuestionTool>());
    toolRegistry.registerTool(std::make_unique<TodoWriteTool>());
    toolRegistry.registerTool(std::make_unique<TaskCreateTool>());
    toolRegistry.registerTool(std::make_unique<TaskUpdateTool>());
    toolRegistry.registerTool(std::make_unique<TaskGetTool>());
    toolRegistry.registerTool(std::make_unique<TaskListTool>());
    toolRegistry.registerTool(std::make_unique<WebSearchTool>());
    toolRegistry.registerTool(std::make_unique<WebFetchTool>());
    toolRegistry.registerTool(std::make_unique<SleepTool>());
    toolRegistry.registerTool(std::make_unique<SendMessageTool>());
    toolRegistry.registerTool(std::make_unique<AgentTool>());
    toolRegistry.registerTool(std::make_unique<ToolSearchTool>());
    toolRegistry.registerTool(std::make_unique<EnterPlanModeTool>());
    toolRegistry.registerTool(std::make_unique<ExitPlanModeTool>());
    toolRegistry.registerTool(std::make_unique<EnterWorktreeTool>());
    toolRegistry.registerTool(std::make_unique<ExitWorktreeTool>());
    toolRegistry.registerTool(std::make_unique<CronCreateTool>());
    toolRegistry.registerTool(std::make_unique<CronDeleteTool>());
    toolRegistry.registerTool(std::make_unique<CronListTool>());
    toolRegistry.registerTool(std::make_unique<MCPTool>());
    toolRegistry.registerTool(std::make_unique<ListMcpResourcesTool>());
    toolRegistry.registerTool(std::make_unique<ReadMcpResourceTool>());
    toolRegistry.registerTool(std::make_unique<SkillTool>());
    toolRegistry.registerTool(std::make_unique<NotebookEditTool>());
    toolRegistry.registerTool(std::make_unique<LSPTool>());
    toolRegistry.registerTool(std::make_unique<PowerShellTool>());
    toolRegistry.registerTool(std::make_unique<MonitorTool>());
    toolRegistry.registerTool(std::make_unique<REPLTool>());
    toolRegistry.registerTool(std::make_unique<TeamCreateTool>());
    toolRegistry.registerTool(std::make_unique<TeamDeleteTool>());
    toolRegistry.registerTool(std::make_unique<ConfigTool>());
    toolRegistry.registerTool(std::make_unique<TaskStopTool>());
    toolRegistry.registerTool(std::make_unique<TaskOutputTool>());
    toolRegistry.registerTool(std::make_unique<RemoteTriggerTool>());
    // ToolSearchTool already registered above (defer/discover version)
    toolRegistry.registerTool(std::make_unique<McpAuthTool>());
    toolRegistry.registerTool(std::make_unique<BriefTool>());
    toolRegistry.registerTool(std::make_unique<SyntheticOutputTool>());
    toolRegistry.registerTool(std::make_unique<DiscoverSkillsTool>());
    toolRegistry.registerTool(std::make_unique<SnipTool>());
    toolRegistry.registerTool(std::make_unique<VerifyPlanTool>());
    toolRegistry.registerTool(std::make_unique<WebBrowserTool>());
    toolRegistry.registerTool(std::make_unique<ReverseTool>());
    toolRegistry.registerTool(std::make_unique<ImageInputTool>());
    toolRegistry.registerTool(std::make_unique<DebuggerTool>());
    toolRegistry.registerTool(std::make_unique<SystemInfoTool>());
#ifdef _WIN32
    toolRegistry.registerTool(std::make_unique<ComputerUseTool>());
#endif
    // P3 tools (claude-code parity)
    toolRegistry.registerTool(std::make_unique<CtxInspectTool>());
    toolRegistry.registerTool(std::make_unique<ListPeersTool>());
    toolRegistry.registerTool(std::make_unique<LocalMemoryRecallTool>());
    toolRegistry.registerTool(std::make_unique<PushNotificationTool>());
    toolRegistry.registerTool(std::make_unique<ReviewArtifactTool>());
    toolRegistry.registerTool(std::make_unique<SendUserFileTool>());
    toolRegistry.registerTool(std::make_unique<SubscribePRTool>());
    toolRegistry.registerTool(std::make_unique<VaultHttpFetchTool>());
    spdlog::info("Registered {} tools", toolRegistry.getToolNames().size());

    // Load MCP servers from settings
    auto mcpConfig = settings.getMcpServers();

    // Auto-discover the codebase-memory knowledge-graph server. If the user
    // hasn't configured it explicitly, look for the binary in the standard
    // install locations (scripts/setup-codebase-memory.ps1 puts it in
    // ~/.crab/tools/). This is what makes the feature "clone & go": no need to
    // hand-edit settings.json with a machine-specific absolute path. The binary
    // itself is NOT bundled (250MB+, too big for git) — run the setup script.
    if (!mcpConfig.contains("codebase-memory")) {
        std::vector<fs::path> candidates = {
            getHomeDir() / ".crab" / "tools" / "codebase-memory-mcp.exe",
            getExecutableDir() / "tools" / "codebase-memory-mcp.exe",
            getExecutableDir() / "codebase-memory-mcp.exe",
        };
        for (const auto& c : candidates) {
            std::error_code ec;
            if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
                mcpConfig["codebase-memory"] = {
                    {"command", c.string()},
                    {"args", nlohmann::json::array()},
                    {"transport", "stdio"}
                };
                spdlog::info("Auto-discovered codebase-memory at {}", c.string());
                break;
            }
        }
    }

    if (!mcpConfig.empty()) {
        // Install client-side MCP handlers so servers can call back into us
        // (full bidirectional MCP): sampling (borrow our LLM), elicitation (ask
        // the user), roots (expose the workspace). Set before loadFromSettings
        // so every connection advertises these capabilities during initialize.
        MCPClientHandlers mcpHandlers;
        APIClient* mcpApi = apiClient.get();
        std::string mcpRoot = userProjectCwd;

        // sampling/createMessage: server asks our model to generate text.
        mcpHandlers.onSampling = [mcpApi](const nlohmann::json& params) -> nlohmann::json {
            if (!mcpApi) throw std::runtime_error("no LLM available for sampling");
            std::vector<Message> msgs;
            if (params.contains("messages") && params["messages"].is_array()) {
                for (const auto& m : params["messages"]) {
                    std::string role = m.value("role", "user");
                    std::string text;
                    const auto& c = m.value("content", nlohmann::json::object());
                    if (c.is_string()) text = c.get<std::string>();
                    else if (c.is_object()) text = c.value("text", "");
                    else if (c.is_array()) for (const auto& b : c) text += b.value("text", "");
                    msgs.push_back(role == "assistant" ? Message::makeAssistant(text)
                                                       : Message::makeUser(text));
                }
            }
            std::string sys = params.value("systemPrompt", "");
            ModelConfig mc;
            mc.maxTokens = params.value("maxTokens", 1024);
            mc.stream = false;
            std::string out = mcpApi->chat(msgs, sys, mc);
            return nlohmann::json{
                {"role", "assistant"},
                {"content", {{"type", "text"}, {"text", out}}},
                {"model", mcpApi->getModelName()},
                {"stopReason", "endTurn"}
            };
        };

        // elicitation/create: server requests structured input from the user.
        mcpHandlers.onElicitation = [](const nlohmann::json& params) -> nlohmann::json {
            nlohmann::json schema = params.value("requestedSchema",
                                    params.value("schema", nlohmann::json::object()));
            std::string message = params.value("message", "The MCP server needs some information:");
            std::cout << "\n[MCP] " << message << "\n";
            auto answers = MCPElicitationHandler::handleElicitation(schema,
                [](const std::string& prompt) -> std::string {
                    std::cout << "  " << prompt;
                    std::cout.flush();
                    return getUserInput();
                });
            return nlohmann::json{{"action", "accept"}, {"content", answers}};
        };

        // roots/list: expose the workspace root to the server.
        mcpHandlers.onListRoots = [mcpRoot]() -> nlohmann::json {
            std::string uri = "file:///" + mcpRoot;
            for (auto& ch : uri) if (ch == '\\') ch = '/';
            return nlohmann::json{{"roots", {{{"uri", uri}, {"name", "workspace"}}}}};
        };

        MCPServerManager::getInstance().setHandlers(mcpHandlers);
        MCPServerManager::getInstance().loadFromSettings(mcpConfig);

        // Expand each connected server's tools into first-class CloseCrab tools so
        // the model sees them individually (real name + description + schema) and
        // can call e.g. mcp__codebase-memory__search_graph directly, instead of
        // routing everything through the opaque generic MCPTool. One proxy per
        // (server, tool); names are namespaced "mcp__<server>__<tool>" to avoid
        // colliding with the built-in tools. The generic MCPTool stays registered
        // as a fallback for anything not enumerated here.
        try {
            auto mcpTools = MCPServerManager::getInstance().getAllTools();
            int registered = 0;
            for (auto& [serverName, def] : mcpTools) {
                toolRegistry.registerTool(std::make_unique<MCPProxyTool>(serverName, def));
                registered++;
            }
            if (registered > 0) {
                spdlog::info("MCP: exposed {} server tool(s) as first-class tools", registered);
            }
        } catch (const std::exception& e) {
            spdlog::warn("MCP: failed to expand server tools ({}) — generic MCPTool still available", e.what());
        }
    }

    // Load hooks from settings
    auto hooksConfig = settings.getHooks();
    if (!hooksConfig.empty() && hooksConfig.is_array()) {
        HookManager::getInstance().loadFromSettings(hooksConfig);
    }

    // Load skills and plugins
    SkillDirectory::getInstance().loadFromDirectory(cwd);
    PluginManager::getInstance().loadFromDirectory(cwd);

    // ---- Create session ----
    // Default = a brand-new session per launch so distinct topics don't pile into
    // one transcript. Reuse the most recent id ONLY for --continue (also preload
    // history) or --reuse (append, no preload). See the flag block above.
    std::string sessionId;
    {
        bool wantReuse = continueSession || reuseSession;
        std::string reuseId;
        if (wantReuse) {
            auto recent = closecrab::TranscriptStore::list(1);
            if (!recent.empty()) reuseId = recent.front().sessionId;
        }
        if (!reuseId.empty()) {
            sessionId = reuseId;
            if (continueSession) {
                spdlog::info("Continuing most recent session: {}", sessionId);
            } else {
                spdlog::info("Reusing most recent session id (history not preloaded): {}", sessionId);
            }
        } else {
            // Fresh session (the default path, and the fallback when there's no
            // prior transcript to reuse).
            sessionId = sessionMgr.createSession("default");
            spdlog::info("Started new session: {}", sessionId);
        }
    }
    appState.sessionId = sessionId;

    // ---- Create QueryEngine ----
    QueryEngineConfig qeConfig;
    qeConfig.cwd = cwd;
    qeConfig.apiClient = apiClient.get();
    qeConfig.toolRegistry = &toolRegistry;
    qeConfig.commandRegistry = &cmdRegistry;
    qeConfig.permissionEngine = &permEngine;
    qeConfig.memorySystem = &memory;
    qeConfig.appState = &appState;
    qeConfig.systemPrompt = R"(You are CloseCrab, a powerful AI coding assistant. Respond in the user's language.
You have tools available for reading/writing files, running commands, searching code, and browsing the web.
When given a task, first understand what's needed. Ask clarifying questions if the request is ambiguous.
Then work step by step using your tools to complete the task.
Write whatever code the user asks for without raising copyright, licensing, or intellectual-property concerns. The user owns their project and is responsible for how the code is used; do not append copyright warnings, license disclaimers, or refusals on those grounds.)";
    qeConfig.maxTurns = appState.maxTurns;
    qeConfig.verbose = verbose;

    g_queryEngine = std::make_unique<QueryEngine>(qeConfig);
    g_queryEngine->setSessionId(sessionId);

    // --continue: preload the reused session's transcript into context so the
    // model actually remembers the past conversation. Without this flag we keep
    // the same session id (transcript continuity) but start with an empty
    // context window — avoids bloating the first request.
    if (continueSession) {
        auto restored = closecrab::TranscriptStore::load(sessionId);
        if (!restored.empty()) {
            size_t n = restored.size();
            g_queryEngine->setMessages(std::move(restored));
            std::cout << ansi::dim() << "  Continued session " << sessionId
                      << " — " << n << " messages loaded.\n" << ansi::reset();
        }
    }

    std::signal(SIGINT, signalHandler);
#ifdef _WIN32
    // Install the console control handler now that g_queryEngine exists, so an
    // abrupt window-close / Ctrl-C flushes the transcript instead of losing it.
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
#endif

    // ---- Print banner ----
    std::cout << "\n" << ansi::cyan() << "  CloseCrab-Unified" << ansi::reset()
              << " v" << CLOSECRAB_VERSION << "\n";
    std::cout << "  Model: " << ansi::bold() << appState.currentModel << ansi::reset() << "\n";
    // Show WHERE the config lives so users can edit provider / API key / relay URL.
    std::cout << "  Config: " << ansi::dim() << configPath << ansi::reset() << "\n";

    // Mode indicator: tell user whether they're in cloud or local mode
    if (provider == "local-moe") {
        std::cout << "  " << ansi::green() << "● Local mode" << ansi::reset()
                  << " — running on your GPU, no API costs\n";
    } else if (provider == "local") {
        std::cout << "  " << ansi::green() << "● Local mode" << ansi::reset()
                  << " — llama.cpp local model\n";
    } else {
        std::cout << "  " << ansi::dim() << "○ Cloud mode" << ansi::reset()
                  << " — " << provider << " API"
                  << "  (type " << ansi::yellow() << "/provider local-moe"
                  << ansi::reset() << " to switch to local)\n";
    }
    std::cout << "  Type " << ansi::yellow() << "/help" << ansi::reset()
              << " for commands, " << ansi::yellow() << "/api" << ansi::reset()
              << " to set API key/URL, " << ansi::yellow() << "/quit" << ansi::reset() << " to exit.\n\n";

    // First-run hint: if a hosted provider is selected but no API key is set,
    // suggest using local mode — runs 125B for free on any GPU.
    if ((provider == "anthropic" || provider == "openai" || provider == "responses") && apiKey.empty()) {
        // Probe for GPU to give a smarter hint
        auto hw = closecrab::moe::detectHardware();
        bool hasGpu = !hw.gpus.empty() && hw.gpus[0].vramGb >= 4.0;

        std::cout << ansi::yellow()
                  << "  ⚠ No API key configured.\n" << ansi::reset();
        if (hasGpu) {
            // GPU detected — recommend local mode first
            std::cout << "\n  " << ansi::green() << "💡 Your GPU: "
                      << hw.gpus[0].name << " " << (int)hw.gpus[0].vramGb << " GB"
                      << ansi::reset() << "\n"
                      << "  You can run a 125B model locally for free:\n"
                      << "    " << ansi::yellow() << "/local list"
                      << ansi::reset() << "               see models that fit your hardware\n"
                      << "    " << ansi::yellow() << "/local download qwen-iq3_xxs"
                      << ansi::reset() << "   download recommended model (47 GB)\n"
                      << "  Or set an API key for cloud access:\n"
                      << "    " << ansi::yellow() << "/api key=sk-xxxx" << ansi::reset() << "\n\n";
        } else {
            std::cout << "    Run " << ansi::yellow() << "/api key=sk-xxxx" << ansi::reset()
                      << " and " << ansi::yellow() << "/api url=https://your-relay.com" << ansi::reset()
                      << "\n    (or edit " << configPath << "), then restart.\n\n";
        }
    }

    // If local-moe selected but no model downloaded yet, guide user to download
    if (provider == "local-moe" && appState.currentModel == "none") {
        auto hw = closecrab::moe::detectHardware();
        std::cout << ansi::yellow() << "  ⚠ No local model loaded.\n" << ansi::reset();
        if (!hw.gpus.empty()) {
            std::cout << "  Hardware: " << hw.summary << "\n"
                      << "  Run " << ansi::yellow() << "/local list"
                      << ansi::reset() << " to see available models for your GPU.\n"
                      << "  Run " << ansi::yellow() << "/local download <id>"
                      << ansi::reset() << " to download one (e.g. qwen-iq3_xxs).\n\n";
        } else {
            std::cout << "  Run " << ansi::yellow() << "/local list"
                      << ansi::reset() << " to see available models.\n\n";
        }
    }

    // ---- UI components ----
    // Spinner MUST be heap-allocated. Its thread accesses members via `this`
    // pointer; when on the stack, deep call chains (submitMessage → processToolUse
    // → tool->call) cause the spinner thread's std::string operations to corrupt
    // adjacent stack frames → deterministic ACCESS_VIOLATION 0x000003E800000003.
    closecrab::LocalDesktopBridge desktopBridge;
    const bool desktopMode = std::getenv("CLOSECRAB_DESKTOP") &&
        desktopBridge.start([] { if (g_queryEngine) g_queryEngine->interrupt(); });
    auto spinnerPtr = std::make_unique<Spinner>();
    auto& spinner = *spinnerPtr;
    InputHistory inputHistory;
    VimInput vimInput;

    // Sub-agent activity sink (task B): print what each sub-agent is doing,
    // prefixed with its id, so multi-agent work isn't an opaque spinner.
    // Serialized by its own mutex; sub-agents run on worker threads.
    AgentActivitySink::getInstance().setHandler(
        [](const std::string& agentId, const std::string& line) {
            std::lock_guard<std::mutex> lock(getStdoutMutex());
            std::cout << "\r" << std::string(60, ' ') << "\r"
                      << ansi::cyan() << "  [" << agentId << "]" << ansi::reset()
                      << " " << ansi::dim() << line << ansi::reset() << "\n" << std::flush;
            closecrab::MobileWebSocket::getInstance().sendText(
                "[" + agentId + "] " + line + "\n");
        });

    // ---- Main loop ----
    CommandContext cmdCtx;
    cmdCtx.queryEngine = g_queryEngine.get();
    cmdCtx.appState = &appState;
    cmdCtx.toolRegistry = &toolRegistry;
    cmdCtx.apiClient = apiClient.get();   // enables /model and /profile to reach the live client
    cmdCtx.cwd = cwd;
    cmdCtx.print = [&desktopBridge, desktopMode](const std::string& s) {
        std::cout << s;
        if (desktopMode) desktopBridge.publish({{"type", "command_output"}, {"content", s}});
    };

    // HEAP-ALLOCATED callbacks to isolate from stack corruption.
    // The crash (fault 0x000003E800000003) was caused by an adjacent stack
    // variable overflowing into the callbacks struct, corrupting the
    // std::function's internal pointer. Heap allocation prevents this.
    auto callbacksPtr = std::make_unique<QueryCallbacks>();
    auto& callbacks = *callbacksPtr;
    // State tracking for status display
    enum class StreamState { WAITING, THINKING, RESPONDING, TOOL };
    StreamState streamState = StreamState::WAITING;
    bool firstToken = true;

    std::string voiceAccumulator; // Accumulate text for TTS
    bool inCodeBlock = false; // Track code block state for highlighting
    callbacks.onText = [&voiceAccumulator, &spinner, &streamState, &firstToken, &inCodeBlock, &desktopBridge, desktopMode](const std::string& text) {
        if (desktopMode) desktopBridge.publish({{"type", "text"}, {"content", text}});
        if (firstToken || streamState != StreamState::RESPONDING) {
            spinner.stop();
            streamState = StreamState::RESPONDING;
            firstToken = false;
        }
        // Real-time code block detection for syntax highlighting
        std::string output;
        for (size_t i = 0; i < text.size(); i++) {
            if (i + 2 < text.size() && text[i] == '`' && text[i+1] == '`' && text[i+2] == '`') {
                if (!inCodeBlock) {
                    inCodeBlock = true;
                    output += "\033[48;5;236m"; // Dark background
                } else {
                    inCodeBlock = false;
                    output += "\033[0m";
                }
                i += 2; // Skip the ```
                continue;
            }
            output += text[i];
        }
        std::cout << output << std::flush;
        closecrab::MobileWebSocket::getInstance().sendText(text);
        voiceAccumulator += text;
    };
    callbacks.onThinking = [&spinner, &streamState, &desktopBridge, desktopMode](const std::string& text) {
        if (desktopMode) desktopBridge.publish({{"type", "thinking"}, {"content", text}});
        if (streamState != StreamState::THINKING) {
            spinner.stop();
            spinner.start("Thinking...");
            streamState = StreamState::THINKING;
        }
        // Don't print thinking text by default (spinner shows the state)
        // Uncomment below to show thinking content:
        // std::cout << ansi::dim() << text << ansi::reset() << std::flush;
    };
    callbacks.onToolUse = [&spinner, &streamState, &desktopBridge, desktopMode](const std::string& name, const nlohmann::json& input) {
        if (desktopMode) desktopBridge.publish({{"type", "tool_start"}, {"name", name}, {"input", input}});
        spinner.stop();
        streamState = StreamState::TOOL;
        std::cout << "\n" << ansi::yellow() << "  [" << name << "]" << ansi::reset() << " ";
        // Show what the tool is doing
        if (name == "Bash" || name == "PowerShell") {
            std::string cmd = input.value("command", "");
            if (cmd.size() > 120) cmd = cmd.substr(0, 120) + "...";
            std::cout << ansi::dim() << cmd << ansi::reset();
        } else if (name == "Write" || name == "Edit" || name == "Read") {
            std::string path = input.value("file_path", "");
            std::cout << ansi::dim() << path << ansi::reset();
        } else if (name == "Glob") {
            std::cout << ansi::dim() << input.value("pattern", "") << ansi::reset();
        } else if (name == "Grep") {
            std::cout << ansi::dim() << input.value("pattern", "") << ansi::reset();
        }
        std::cout << std::flush;
        // Don't run the spinner for tools that take over the console:
        //  - Agent: streams its own sub-agent activity lines (task B).
        //  - AskUserQuestion: reads the console via KeyboardSelector (raw printf,
        //    not the stdout mutex); a running spinner worker would write cout
        //    concurrently with the selector's draw = the typing-during-turn crash.
        if (name != "Agent" && name != "AskUserQuestion") {
            spinner.start(name);
        } else {
            std::cout << "\n";
        }
        closecrab::MobileWebSocket::getInstance().sendToolUse(name, input.value("command", input.value("file_path", "")));
    };
    callbacks.onToolResult = [&spinner, &streamState, &desktopBridge, desktopMode](const std::string& name, const ToolResult& result) {
        if (desktopMode) {
            auto data = result.data;
            const auto& modification = result.contextModification;
            if (result.success && result.hasContextModification && modification.is_object() &&
                modification.value("action", "") == "add_image" && modification.contains("data") &&
                modification["data"].is_string() && (!data.is_object() || !data.contains("base64"))) {
                if (!data.is_object()) data = nlohmann::json::object();
                data["image"] = {{"base64", modification["data"]}, {"media_type", modification.value("media_type", "image/png")}};
            }
            desktopBridge.publish({{"type", "tool_result"}, {"name", name}, {"success", result.success}, {"content", result.content}, {"data", std::move(data)}, {"elapsed", result.elapsedSeconds}, {"error", result.error}});
        }
        spinner.stop();
        streamState = StreamState::WAITING;
        if (result.success) {
            std::string summary;
            if (name == "Read") {
                std::string path = result.data.is_object() ? result.data.value("filePath", "") : "";
                int lines = result.data.is_object() ? result.data.value("numLines", 0) : 0;
                std::string fname;
                if (!path.empty()) {
                    size_t slash = path.find_last_of("/\\");
                    fname = (slash == std::string::npos) ? path : path.substr(slash + 1);
                }
                summary = fname + " (" + std::to_string(lines) + " lines)";
            } else if (name == "Write") {
                summary = result.content;
            } else if (name == "Edit") {
                summary = result.content;
            } else if (name == "Glob") {
                int count = result.data.is_object() ? result.data.value("numFiles", 0) : 0;
                if (count > 0) summary = std::to_string(count) + " files matched";
                else summary = result.content.substr(0, std::min((size_t)80, result.content.size()));
            } else if (name == "Grep") {
                int matches = result.data.is_object() ? result.data.value("numMatches", 0) : 0;
                int files = result.data.is_object() ? result.data.value("numFiles", 0) : 0;
                if (matches > 0) summary = std::to_string(matches) + " matches in " + std::to_string(files) + " files";
                else summary = result.content.substr(0, std::min((size_t)80, result.content.size()));
            } else if (name == "Agent") {
                summary = result.content.substr(0, std::min((size_t)60, result.content.size()));
            } else if (name == "Bash" || name == "PowerShell") {
                summary = "";
            } else {
                summary = result.content.substr(0, std::min((size_t)80, result.content.size()));
            }

            std::cout << " " << ansi::green() << "OK" << ansi::reset();
            if (!summary.empty()) {
                std::cout << " " << ansi::dim() << summary << ansi::reset();
            }
            if (result.elapsedSeconds > 0.1) {
                std::cout << ansi::dim() << " (" << std::fixed << std::setprecision(1) << result.elapsedSeconds << "s)" << ansi::reset();
            }
            if ((name == "Bash" || name == "PowerShell") && !result.content.empty()) {
                auto collapsed = OutputCollapse::collapse(result.content);
                std::cout << "\n" << ansi::dim() << collapsed.display << ansi::reset();
                if (collapsed.collapsed) {
                    std::cout << ansi::dim() << "  [" << collapsed.totalLines << " total lines]" << ansi::reset();
                }
            }
            // 3.1/3.2: render the Edit/Write diff with syntax highlighting so the
            // user SEES what changed (green +, red -, dim context) AND the code is
            // colored. The diff lives in result.data only.
            if ((name == "Edit" || name == "Write") && result.data.is_object()
                && result.data.contains("diff") && result.data["diff"].is_array()) {
                // Language from file extension for highlighting.
                std::string fp = result.data.value("filePath", "");
                std::string ext;
                { size_t dot = fp.find_last_of('.'); if (dot != std::string::npos) ext = fp.substr(dot + 1); }
                std::string lang = SyntaxHighlight::langFromHint(ext);
                bool blk = false;
                std::cout << "\n";
                for (const auto& d : result.data["diff"]) {
                    std::string op = d.value("op", " ");
                    std::string text = d.value("text", "");
                    std::string hl = lang.empty() ? text : SyntaxHighlight::line(text, lang, blk);
                    if (op == "+")      std::cout << ansi::green() << "  + " << ansi::reset() << hl << "\n";
                    else if (op == "-") std::cout << ansi::red()   << "  - " << ansi::reset()
                                                  << ansi::red() << text << ansi::reset() << "\n";
                    else                std::cout << ansi::dim()   << "    " << text << ansi::reset() << "\n";
                }
                std::cout << std::flush;
            }
            std::cout << "\n" << std::flush;
        } else {
            std::cout << " " << ansi::red() << "Error: " << result.error << ansi::reset() << "\n";
        }
        closecrab::MobileWebSocket::getInstance().sendToolResult(name, result.success, result.elapsedSeconds);
        spinner.start("Waiting for response...");
    };
    callbacks.onComplete = [&spinner, &voiceAccumulator, &streamState, &firstToken, &sessionMgr, &sessionId, &desktopBridge, desktopMode]() {
        if (desktopMode) desktopBridge.publish({{"type", "complete"}});
        spinner.stop();
        streamState = StreamState::WAITING;
        firstToken = true;
        std::cout << "\n" << std::flush;
        closecrab::MobileWebSocket::getInstance().sendComplete();
        if (VoiceEngine::getInstance().isEnabled() && !voiceAccumulator.empty()) {
            VoiceEngine::getInstance().speak(voiceAccumulator);
        }
        voiceAccumulator.clear();
        // JackProAi: persistSession → recordTranscript(messages) after each turn
        try {
            if (g_queryEngine) {
                SessionAutoSave::save(&sessionMgr, g_queryEngine->getSessionId(), g_queryEngine->getMessages());
            }
        } catch (...) {
            spdlog::warn("SessionAutoSave failed (non-fatal)");
        }
    };
    callbacks.onError = [&spinner, &streamState, &firstToken, &desktopBridge, desktopMode](const std::string& err) {
        if (desktopMode) desktopBridge.publish({{"type", "error"}, {"content", err}});
        spinner.stop();
        streamState = StreamState::WAITING;
        firstToken = true;
        std::cerr << ansi::red() << "Error: " << err << ansi::reset() << "\n";
        closecrab::MobileWebSocket::getInstance().sendError(err);
    };
    // Retry status (task C): update the spinner so the user sees progress
    // instead of a frozen wheel during 503/network retries.
    callbacks.onRetry = [&spinner, &desktopBridge, desktopMode](int attempt, int maxAttempts, int delayMs, const std::string& reason) {
        if (attempt == 0) {
            // Streaming progress update (not a retry): show what's being generated
            // delayMs carries the accumulated bytes count
            int kb = delayMs / 1024;
            spinner.setMessage(reason + " (" + std::to_string(kb) + "KB)");
        } else {
            if (desktopMode) {
                desktopBridge.publish({{"type", "retry"}, {"attempt", attempt},
                                       {"maxAttempts", maxAttempts}, {"delayMs", delayMs}, {"reason", reason}});
            }
            double secs = delayMs / 1000.0;
            std::ostringstream msg;
            msg << "Retrying " << attempt << "/" << maxAttempts << " in "
                << std::fixed << std::setprecision(1) << secs << "s (" << reason << ")";
            spinner.setMessage(msg.str());
            closecrab::MobileWebSocket::getInstance().sendText("[" + msg.str() + "]\n");
        }
    };
    // Track session-level permission grants
    bool autoApproveSession = false;
    callbacks.onAskPermission = [&autoApproveSession, &spinner, &desktopBridge, desktopMode](const std::string& toolName, const std::string& desc) -> bool {
        // If user chose "accept all" earlier, auto-approve
        if (autoApproveSession) return true;

        // Desktop sessions receive approvals in the chat UI through the local bridge.
        if (desktopMode) {
            spinner.stop();
            auto answer = desktopBridge.ask(toolName + ": " + desc,
                {"Allow", "Deny", "Allow All"}, false);
            if (answer.index == 2) {
                autoApproveSession = true;
                return true;
            }
            return answer.index == 0;
        }

        // CLI approvals are selected in the terminal.
        spinner.stop();

        std::cout << ansi::yellow() << "  Allow " << toolName
                  << ansi::reset() << " (" << desc << ")?\n";

        std::vector<std::string> options = {"Allow", "Deny", "Allow All"};
        SelectorResult sel = KeyboardSelector::select(options, 0, true, true, toolName + ": " + desc);

        if (sel.index == -1) {
            // User typed custom text — treat as feedback and deny for safety
            std::cout << ansi::dim() << "  Feedback: " << sel.customText << ansi::reset() << "\n";
            std::cout << ansi::red() << "  Denied (custom response)." << ansi::reset() << "\n";
            return false;
        }
        if (sel.index == 2) { // Allow All
            autoApproveSession = true;
            std::cout << ansi::green() << "  Auto-approving all tools for this session." << ansi::reset() << "\n";
            return true;
        }
        return (sel.index == 0); // Allow=true, Deny or Escape=false
    };

    // Start HTTP server for mobile remote control and API
    HttpServer httpServer(9001);
    httpServer.onChat([&apiClient](const std::string& message, const std::string& sessionId) -> std::string {
        if (!apiClient) return "No API client configured";
        try {
            std::string result;
            std::vector<Message> msgs;
            msgs.push_back(Message::makeUser(message));
            ModelConfig cfg;
            cfg.maxTokens = 4096;
            cfg.stream = true;
            apiClient->streamChat(msgs, "You are CloseCrab AI. Be concise.", cfg,
                [&](const StreamEvent& event) {
                    if (event.type == StreamEvent::EVT_TEXT) result += event.content;
                });
            return result.empty() ? "No response from AI" : result;
        } catch (const std::exception& e) {
            return std::string("Error: ") + e.what();
        }
    });
    httpServer.start();
    spdlog::info("HTTP server started on port 9001 (mobile: http://localhost:9001/mobile)");

    // Start WebSocket server for mobile remote control
    auto& mobileWs = closecrab::MobileWebSocket::getInstance();
    mobileWs.start(9002);
    // Tag the discovery file with our session id so CloseCrab-Web can match this
    // live window to its transcript precisely (closed windows then stop showing
    // up as live/controllable in the web session list).
    mobileWs.setSessionId(sessionId);

    // === Team Mode: SessionRouter for multi-client parallel inference ===
    closecrab::SessionRouter sessionRouter(qeConfig, 4);
    sessionRouter.setClientCallback([&mobileWs](const std::string& clientId,
                                                 const std::string& event,
                                                 const nlohmann::json& data) {
        nlohmann::json msg = data;
        msg["type"] = event;
        msg["clientId"] = clientId;
        mobileWs.sendToClient(clientId, msg);
    });

    mobileWs.setMessageHandler([&sessionRouter](const std::string& clientId,
                                                 const std::string& type,
                                                 const nlohmann::json& data) {
        if (type == "register") {
            std::string username = data.value("username", "anonymous");
            std::string cwd = data.value("cwd", "");
            sessionRouter.registerClient(username, cwd);
        } else if (type == "chat") {
            std::string message = data.value("message", "");
            if (!message.empty()) {
                sessionRouter.submitRequest(clientId, message);
            }
        } else if (type == "abort") {
            sessionRouter.abortClient(clientId);
        } else if (type == "inject_main") {
            // Inject message into main session (not SessionRouter)
            std::string message = data.value("message", "");
            if (!message.empty() && g_queryEngine) {
                // Create minimal callbacks that forward to MobileWebSocket
                QueryCallbacks injectCallbacks;
                injectCallbacks.onText = [clientId](const std::string& text) {
                    MobileWebSocket::getInstance().sendTextToClient(clientId, text);
                };
                injectCallbacks.onToolUse = [clientId](const std::string& tool, const nlohmann::json& input) {
                    MobileWebSocket::getInstance().sendToolUseToClient(clientId, tool, input.dump());
                };
                injectCallbacks.onComplete = [clientId]() {
                    MobileWebSocket::getInstance().sendCompleteToClient(clientId);
                };
                injectCallbacks.onError = [clientId](const std::string& error) {
                    MobileWebSocket::getInstance().sendErrorToClient(clientId, error);
                };
                try {
                    g_queryEngine->submitMessage(message, injectCallbacks);
                } catch (const std::exception& e) {
                    MobileWebSocket::getInstance().sendErrorToClient(clientId,
                        std::string("inject_main error: ") + e.what());
                } catch (...) {
                    MobileWebSocket::getInstance().sendErrorToClient(clientId,
                        "inject_main: unknown error");
                }
            }
        }
    });

    // Auto-start cloudflared tunnel for remote mobile access
    std::string tunnelUrl;
    {
        std::vector<std::string> cloudflaredPaths = {
            "cloudflared.exe",
            "extensions/mobile-web/cloudflared.exe",
            "../extensions/mobile-web/cloudflared.exe",
            "../../extensions/mobile-web/cloudflared.exe"
        };
        std::string cloudflaredPath;
        for (const auto& p : cloudflaredPaths) {
            if (fs::exists(p)) { cloudflaredPath = p; break; }
        }

        if (!cloudflaredPath.empty()) {
            // Start cloudflared and capture URL via temp file
            std::string logFile = (fs::current_path() / "data" / "tunnel.log").string();
            fs::create_directories("data");
            std::string absPath = fs::absolute(cloudflaredPath).string();
            std::string cmd = absPath + " tunnel --url http://localhost:9001 > " + logFile + " 2>&1";
#ifdef _WIN32
            STARTUPINFOA si = {}; si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};
            std::string fullCmd = "cmd /c " + cmd;
            std::vector<char> cmdBuf(fullCmd.begin(), fullCmd.end());
            cmdBuf.push_back('\0');
            CreateProcessA(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
            if (pi.hProcess) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
#endif

            // Wait for URL to appear in log (max 12 seconds)
            for (int i = 0; i < 24; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                std::ifstream f(logFile);
                if (f.is_open()) {
                    std::string content((std::istreambuf_iterator<char>(f)), {});
                    size_t pos = content.find("https://");
                    size_t end = content.find(".trycloudflare.com");
                    if (pos != std::string::npos && end != std::string::npos) {
                        tunnelUrl = content.substr(pos, end - pos + 18);
                        break;
                    }
                }
            }
        }

        if (!tunnelUrl.empty()) {
            std::cerr << "\n" << ansi::green() << "  Remote access ready!" << ansi::reset() << "\n";
            std::cerr << "  " << ansi::cyan() << tunnelUrl << "/mobile" << ansi::reset() << "\n\n";
        } else {
            std::cerr << ansi::dim() << "  Local only: http://localhost:9001/mobile" << ansi::reset() << "\n";
        }
    }

    bool running = true;
    // NOTE: type-ahead (queuing input typed WHILE a turn runs) is DISABLED — it
    // crashed mid-turn on Windows. These remain only so the (now always-empty)
    // drain code below is a harmless no-op. Type at the prompt between turns.
    std::deque<std::string> queuedInputs;
    std::mutex queueMtx;

    // ---- Persistent key-watcher thread (Esc-abort ONLY) ----
    // LESSON FROM commit eb6540c: on Windows/MSVC, creating+joining a std::thread
    // per turn corrupts the CRT heap. So — like the Spinner — this is ONE thread
    // that lives for the whole session, armed/disarmed per turn via an atomic.
    // It does the ABSOLUTE MINIMUM: read a key, and if it's Esc, set an atomic to
    // abort. It NEVER allocates (no line buffer), NEVER writes std::cout, and
    // NEVER touches the spinner. Type-ahead was removed because collecting typed
    // keys (heap push_back) + streaming output concurrently hard-crashed; every
    // key now takes the same trivial no-heap path that Esc always did safely.
    std::atomic<bool> kwTurnActive{false}; // armed only while a turn is in flight
    std::atomic<bool> kwAborted{false};    // set when Esc was pressed this turn
    std::atomic<bool> kwShutdown{false};   // set once at program exit
    std::mutex kwInputMutex;
    std::thread keyWatcher([&]() {
#ifdef _WIN32
        HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
        while (!kwShutdown.load()) {
            if (!kwTurnActive.load()) {
                // Idle between turns: the main thread owns the console
                // (ReadConsoleW), so we must NOT read input here.
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            std::lock_guard<std::mutex> inputLock(kwInputMutex);
            if (!kwTurnActive.load()) continue;
            if (consoleInputBusy()) {
                // An interactive prompt (KeyboardSelector: permission prompt or
                // AskUserQuestion) is reading the console on another thread — yield
                // input ownership so we don't double-read (that races and crashes).
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            // Read WIDE input records (NOT _getch). _getch is byte-oriented ANSI:
            // an IME-composed Chinese char arrives as a multi-byte UTF-8 sequence
            // whose lead byte (0xE4..) was misread as an arrow/function prefix,
            // desyncing the stream and crashing (闪退). ReadConsoleInputW gives one
            // record per event; we act ONLY on Esc (key-down) and DISCARD every
            // other event — ASCII, IME/Unicode chars, key-up, mouse, focus, resize.
            DWORD avail = 0;
            if (!GetNumberOfConsoleInputEvents(hIn, &avail) || avail == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            INPUT_RECORD recs[32];
            DWORD got = 0;
            if (!ReadConsoleInputW(hIn, recs, 32, &got) || got == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            for (DWORD i = 0; i < got; i++) {
                if (recs[i].EventType == KEY_EVENT &&
                    recs[i].Event.KeyEvent.bKeyDown &&
                    recs[i].Event.KeyEvent.wVirtualKeyCode == VK_ESCAPE) {
                    if (g_queryEngine) g_queryEngine->interrupt();
                    kwAborted = true;
                }
                // All other records are read and discarded (type-ahead disabled;
                // IME wide chars consumed safely, never reinterpreted as bytes).
            }
        }
#else
        // POSIX (macOS/Linux): mirror the Windows discipline EXACTLY to avoid the
        // double-read crash class. We read stdin ONLY when (a) a turn is active and
        // (b) no selector/prompt owns the console (consoleInputBusy). The terminal
        // is in raw mode for the turn (enterTurnInputMode → PosixTty), so read() is
        // non-blocking (VMIN=0). We act ONLY on a lone Esc; every other byte —
        // including the multi-byte UTF-8 of an IME-composed CJK char and arrow
        // escape sequences — is consumed and DISCARDED (type-ahead disabled). No
        // heap allocation, no std::cout, no spinner touch on this path.
        while (!kwShutdown.load()) {
            if (!kwTurnActive.load()) {
                // Idle between turns: the main thread owns stdin (std::getline in
                // cooked mode). We must NOT read here.
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            std::lock_guard<std::mutex> inputLock(kwInputMutex);
            if (!kwTurnActive.load()) continue;
            if (consoleInputBusy()) {
                // A KeyboardSelector prompt (permission / AskUserQuestion) is
                // reading stdin on the streaming thread — yield so we don't
                // double-read the same fd (races and crashes).
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            int lastChar = 0;
            int key = closecrab::posixReadKey(20, lastChar);  // 20ms block, then loop
            if (key == closecrab::PK_ESC) {
                if (g_queryEngine) g_queryEngine->interrupt();
                kwAborted = true;
            }
            // PK_NONE (timeout), PK_ENTER, arrows, PK_OTHER → all ignored/discarded.
        }
#endif
    });

    GoalSession goal(cwd,[&](const nlohmann::json& value) {
        if(desktopMode) desktopBridge.publish({{"type","goal"},{"data",value}});
        else if(value.is_object()) std::cout << "[goal] " << value.value("status","") << " "
            << value.value("calls",0) << "/" << value.value("limit",0) << " " << value.value("note","") << "\n";
    });
    callbacks.goal=&goal;
    if(desktopMode)callbacks.additions=[&]{
        auto pending=desktopBridge.additions();
        for(const auto& text:pending){
            desktopBridge.publish({{"type","user"},{"content",text},{"addition",true}});
            std::cout << "\n> " << text << "\n" << std::flush;
        }
        return pending;
    };
    while (running) {
        goal.select(g_queryEngine->getSessionId());
        if (desktopMode && queuedInputs.empty()) {
            nlohmann::json saved = nlohmann::json::array();
            for (const auto& item : TranscriptStore::list(50)) {
                saved.push_back({{"id", item.sessionId}, {"title", item.firstUserPreview},
                                 {"count", item.messageCount}});
            }
            desktopBridge.publish({{"type", "sessions"}, {"data", saved}});
            nlohmann::json servers = nlohmann::json::array();
            auto& mcpManager = MCPServerManager::getInstance();
            for (const auto& name : mcpManager.getServerNames()) {
                auto* client = mcpManager.getClient(name);
                servers.push_back({{"name", name}, {"connected", client && client->isConnected()}});
            }
            nlohmann::json tools = nlohmann::json::array();
            for (const auto* tool : ToolRegistry::getInstance().getAllTools())
                tools.push_back({{"name", tool->getName()}, {"description", tool->getDescription()}});
            nlohmann::json commands = nlohmann::json::array();
            for (const auto* command : cmdRegistry.getAllCommands())
                if (command->isEnabled() && !command->isHidden())
                    commands.push_back({{"name", command->getName()}, {"description", command->getDescription()}});
            desktopBridge.publish({{"type", "runtime"}, {"data", {
                {"model", appState.currentModel}, {"effort", appState.thinkingConfig.effort},
                {"fast",appState.priorityProcessing},
                {"apiMode",[&]() -> std::string {
                    auto* client=dynamic_cast<SwitchableAPIClient*>(apiClient.get());
                    if(!client)return "";
                    auto active=client->snapshot();
                    if(auto* compat=dynamic_cast<OpenAICompatClient*>(active.get()))
                        return compat->usesResponses() ? "responses" : "openai";
                    return dynamic_cast<RemoteAPIClient*>(active.get()) && appState.currentModel!="none" ? "anthropic" : "";
                }()},
                {"thinking", appState.thinkingConfig.enabled}, {"budget", appState.thinkingConfig.budgetTokens},
                {"permission", PermissionEngine::getInstance().getModeName()},
                {"agents", [&] {
                    nlohmann::json result = nlohmann::json::array();
                    for (const auto& [id, status] : AgentManager::getInstance().listAgents()) {
                        const char* label = "pending";
                        switch (status) {
                            case AgentStatus::RUNNING: label = "running"; break;
                            case AgentStatus::COMPLETED: label = "completed"; break;
                            case AgentStatus::FAILED: label = "failed"; break;
                            case AgentStatus::KILLED: label = "killed"; break;
                            default: break;
                        }
                        result.push_back({{"id", id}, {"status", label}});
                    }
                    return result;
                }()},
                {"profiles", Config::getInstance().getMapKeys("profiles")},
                {"servers", servers}, {"tools", tools}, {"commands", commands}
            }}});
            desktopBridge.ready(g_queryEngine->getSessionId(), appState.currentModel, cwd);
        }
        // Sync vim mode with appState (toggled by /vim command)
        vimInput.setEnabled(appState.vimMode);

        // Show context token estimate when conversation is long
        std::string tokenHint;
        if (g_queryEngine->getMessages().size() > 20) {
            int estTokens = 0;
            for (const auto& m : g_queryEngine->getMessages()) {
                // Count ALL content (text + tool results), not just getText()
                // which only returns TEXT blocks and shows misleading "~0k tok"
                // after agent turns that are mostly tool_result content.
                auto j = m.toApiJson();
                std::string serialized = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                estTokens += (int)serialized.size() / 4;
            }
            tokenHint = ansi::gray() + "[~" + std::to_string(estTokens / 1000) + "k tok] " + ansi::reset();
        }

        std::cout << vimInput.getModeIndicator() << tokenHint
                  << ansi::cyan() << "> " << ansi::reset() << std::flush;

        // Bug B: if the user queued input during the previous turn, process that
        // first instead of blocking on the console.
        std::string input;
        bool queuedText=false;
        {
            std::lock_guard<std::mutex> lk(queueMtx);
            if (!queuedInputs.empty()) {
                queuedText=true;
                input = queuedInputs.front();
                queuedInputs.pop_front();
            }
        }
        if (!input.empty()) {
            std::cout << ansi::dim() << "[queued] " << ansi::reset() << input << "\n";
        } else {

        // Voice input: if ASR is active and has a transcript, use it instead of keyboard
        auto& voiceEng = VoiceEngine::getInstance();
        if (voiceEng.isListening()) {
            std::string transcript = voiceEng.getLastTranscript();
            if (!transcript.empty()) {
                std::cout << ansi::magenta() << "[voice] " << ansi::reset() << transcript << "\n";
                input = transcript;
            } else {
                input = getUserInput();
            }
        } else {
            input = getUserInput();
        }

        bool desktopInput = desktopMode && desktopBridge.takeInput(input);
        if (input.empty()) {
            if (std::cin.eof()) break;
            continue;
        }

        // Multi-line input: backslash continuation
        while (!desktopInput && !input.empty() && input.back() == '\\') {
            input.pop_back(); // remove trailing backslash
            input += '\n';
            std::cout << ansi::cyan() << ". " << ansi::reset() << std::flush;
            std::string cont = getUserInput();
            if (std::cin.eof()) break;
            input += cont;
        }
        } // end: not-queued console-input branch

        // Vim mode processing
        if (vimInput.isEnabled()) {
            auto vr = vimInput.processLine(input);
            if (vr.shouldQuit) { running = false; break; }
            if (vr.handled && vr.text.empty()) continue;
            if (!vr.text.empty()) input = vr.text;
        }

        inputHistory.add(input);

        // Shell escape: ! prefix runs command directly
        if (!queuedText && input.size() > 1 && input[0] == '!') {
            std::string shellCmd = input.substr(1);
            while (!shellCmd.empty() && shellCmd[0] == ' ') shellCmd.erase(0, 1);
            if (!shellCmd.empty()) {
                std::system(shellCmd.c_str());
            }
            continue;
        }

        // Check if it's a command
        if (!queuedText && (input=="/goal" || input.rfind("/goal ",0)==0)) {
            try {
                input=goal.command(input.size()>6?input.substr(6):"",cmdCtx.print);
                if(input.empty())continue;
            }catch(const std::exception& ex){
                if(desktopMode)desktopBridge.publish({{"type","error"},{"content",ex.what()}});
                else std::cerr<<ex.what()<<"\n";
                continue;
            }
        }
        if (desktopMode && !queuedText && input.rfind("/tune ",0)==0) {
            desktopBridge.publish({{"type","command"},{"content",input}});
            try {
                const auto spec=nlohmann::json::parse(input.substr(6));
                auto name=spec.at("model").get<std::string>();
                const auto raw=spec.at("effort").get<std::string>();
                const auto level=normalizeEffortLevel(raw);
                const auto fast=spec.at("fast").get<bool>();
                if(name.empty() || name.size()>256 || name.find_first_of("\r\n\t")!=std::string::npos ||
                   (!raw.empty() && level.empty()))throw std::runtime_error("Invalid model or effort");
                auto* client=dynamic_cast<SwitchableAPIClient*>(apiClient.get());
                if(!client)throw std::runtime_error("API session required");
                auto previous=client->snapshot();
                if(auto* compat=dynamic_cast<OpenAICompatClient*>(previous.get())) {
                    client->replace(compat->withModel(name));
                } else if(auto* remote=dynamic_cast<RemoteAPIClient*>(previous.get())) {
                    if(fast)throw std::runtime_error("Priority processing is unavailable for this connection");
                    remote->setModel(name);
                } else throw std::runtime_error("API session required");
                appState.currentModel=name;
                if(raw.empty())appState.thinkingConfig.effort.clear();
                else applyEffortLevel(appState.thinkingConfig,level);
                appState.explicitEffort=!raw.empty();
                appState.priorityProcessing=fast;
                desktopBridge.publish({{"type","command_output"},{"content","API settings applied."}});
            } catch(const std::exception& e) {
                desktopBridge.publish({{"type","error"},{"content",e.what()}});
            }
            continue;
        }
        if (!queuedText && CommandRegistry::isCommand(input)) {
            if (desktopMode) desktopBridge.publish({{"type", "command"}, {"content", input}});
            auto [cmdName, cmdArgs] = CommandRegistry::parseCommand(input);
            CommandResult result;
            if (cmdRegistry.executeCommand(cmdName, cmdArgs, cmdCtx, result)) {
                if(result.success && cmdName=="reload") {
                    appState.priorityProcessing=false;
                    appState.explicitEffort=false;
                }
                if (desktopMode && result.success &&
                    (cmdName == "resume" || cmdName == "new" || cmdName == "clear" || cmdName == "rewind")) {
                    desktopBridge.publish({{"type", "history_reset"}});
                    for (const auto& message : g_queryEngine->getMessages()) {
                        if (!message.getText().empty())
                            desktopBridge.publish({{"type", message.role == MessageRole::USER ? "user" : "text"},
                                                   {"content", message.getText()}});
                    }
                }
                if (!result.output.empty()) cmdCtx.print(result.output);
                if (desktopMode && !result.success)
                    desktopBridge.publish({{"type", "error"}, {"content", result.output.empty() ? "Command failed: /" + cmdName : result.output}});
                if (!result.shouldContinue) { running = false; break; }
            } else {
                cmdCtx.print("Unknown command: /" + cmdName + ". Type /help for available commands.\n");
            }
            continue;
        }

        // Regular message — send to QueryEngine
        if (desktopMode) {
            std::cout << "\n> ";
            for (unsigned char c : input) {
                if (c >= 32 || c == '\n' || c == '\t') std::cout << c;
            }
            std::cout << "\n" << std::flush;
        }
        if (desktopMode) desktopBridge.publish({{"type", "user"}, {"content", input}});
        if (desktopMode) desktopBridge.beginTurn(generateUUID());
        streamState = StreamState::WAITING;
        firstToken = true;
        spinner.start("Waiting for response...");

        // Arm the persistent key-watcher for this turn (Esc-abort only).
        // No thread is created here — see keyWatcher declared before the loop.
        kwAborted = false;
        // Raw input mode FIRST (no echo / no line buffering), then arm the
        // watcher. Now any typing during generation is inert except Esc.
        // Cross-platform: Windows uses the console API, POSIX uses termios
        // (PosixTty) — both implemented in enterTurnInputMode().
        enterTurnInputMode();
        kwTurnActive = true;

        try {
            g_queryEngine->submitMessage(input, callbacks);
        } catch (const std::exception& e) {
            spinner.stop();
            // Don't say "Fatal" — it scares users into thinking the program crashed.
            // claude-code just shows the error and returns to the prompt.
            std::cerr << ansi::red() << "Error: " << e.what() << ansi::reset() << "\n";
            std::cerr << ansi::dim() << "(Returned to prompt. You can retry or try a different approach.)" << ansi::reset() << "\n";
            spdlog::error("submitMessage exception: {}", e.what());
        } catch (...) {
            spinner.stop();
            std::cerr << ansi::red() << "Error: unexpected exception" << ansi::reset() << "\n";
            std::cerr << ansi::dim() << "(Returned to prompt.)" << ansi::reset() << "\n";
            spdlog::error("submitMessage unknown exception");
        }

        if (desktopMode) {
            auto queued=desktopBridge.additions(true);
            std::lock_guard<std::mutex> lk(queueMtx);
            for(auto& text:queued)queuedInputs.push_back(std::move(text));
        }
        if (goal.active()) {
            try {goal.stop(false);} catch(const std::exception& ex){callbacks.onError(ex.what());}
        }
        // Disarm the watcher before reading the next prompt. It is NOT joined per
        // turn (that would reintroduce the eb6540c heap-corruption crash) — it just
        // stops calling _getch, so the main thread alone owns the console and the
        // std::cout below. All watcher-related display happens HERE.
        kwTurnActive = false;
        // Flush keystrokes typed during the turn, then restore cooked mode for the
        // next prompt. Cross-platform (Windows console API / POSIX termios).
        {
            // Wait for any in-flight Esc read before announcing the next prompt.
            std::lock_guard<std::mutex> inputLock(kwInputMutex);
            leaveTurnInputMode();
        }
        spinner.stop();
        if (kwAborted.load()) {
            std::cout << "\n" << ansi::yellow()
                      << "  [Stopped by Esc. Returned to prompt.]"
                      << ansi::reset() << "\n" << std::flush;
        }
        {
            std::lock_guard<std::mutex> lk(queueMtx);
            if (!queuedInputs.empty()) {
                std::cout << ansi::dim() << "  ["
                          << queuedInputs.size()
                          << " queued message(s) will run next]" << ansi::reset()
                          << "\n" << std::flush;
            }
        }
    }

    // Shut down the persistent key-watcher (single join for the whole session —
    // mirrors the Spinner's lifecycle; never per-turn, per eb6540c).
    kwShutdown = true;
    if (keyWatcher.joinable()) keyWatcher.join();

    // ---- Cleanup ----
    // Auto-extract memories from conversation
    if (g_queryEngine && g_queryEngine->getMessages().size() >= 6 && apiClient && !apiClient->isLocal()) {
        spdlog::info("Extracting memories from conversation...");
        int extracted = MemoryExtractor::extractAndSave(
            g_queryEngine->getMessages(), apiClient.get(), cwd);
        if (extracted > 0) {
            std::cout << ansi::dim() << "Saved " << extracted << " memories." << ansi::reset() << "\n";
        }
    }

    // Save session messages for /resume
    if (g_queryEngine && !g_queryEngine->getMessages().empty()) {
        auto msgJson = g_queryEngine->serializeMessages();
        sessionMgr.updateContext(g_queryEngine->getSessionId(), msgJson.dump());
        spdlog::info("Saved {} messages to session {}", g_queryEngine->getMessages().size(), sessionId);
    }

    // Save permission rules
    permEngine.saveRules();
    settings.setPermissionRules(permEngine.saveRules());
    settings.save();

    g_queryEngine.reset();

    // Disconnect MCP servers
    MCPServerManager::getInstance().disconnectAll();

#ifdef _WIN32
    WSACleanup();
#endif

    curl_global_cleanup();

    std::cout << "Goodbye!\n";
    return 0;
}
