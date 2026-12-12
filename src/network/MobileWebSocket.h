#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <memory>
#include <functional>
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocketServer.h>
#include <spdlog/spdlog.h>

#ifdef _WIN32
#include <process.h>   // _getpid
#define CC_GETPID _getpid
#else
#include <unistd.h>    // getpid
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#define CC_GETPID getpid
#endif

namespace closecrab {

class MobileWebSocket {
public:
    using MessageHandler = std::function<void(const std::string& clientId, const std::string& type, const nlohmann::json& data)>;

    static MobileWebSocket& getInstance() {
        static MobileWebSocket instance;
        return instance;
    }

    // Bind a temporary socket to check the same wildcard address used below.
    // A connect-and-close probe creates a malformed HTTP request on an active
    // WebSocket listener, which emits a noisy HTTP 400 for every additional app.
    static bool isPortFree(int port) {
#ifdef _WIN32
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) return false;
        BOOL exclusive = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);
        const bool free = bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
        closesocket(sock);
        return free;
#else
        int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock < 0) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);
        const bool free = bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
        close(sock);
        return free;
#endif
    }

    void start(int basePort = 9002) {
        if (running_) return;

        // Try ports basePort..basePort+19; each CloseCrab window gets its own.
        int port = basePort;
        bool bound = false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            // Check port is truly free before creating server (avoids SO_REUSEADDR trap)
            if (!isPortFree(port)) {
                spdlog::warn("MobileWebSocket port {} busy (bind probe), trying next...", port);
                port++;
                continue;
            }

            server_ = std::make_unique<ix::WebSocketServer>(port, "0.0.0.0");

        server_->setOnClientMessageCallback([this](std::shared_ptr<ix::ConnectionState> state,
            ix::WebSocket& ws, const ix::WebSocketMessagePtr& msg) {
            if (msg->type == ix::WebSocketMessageType::Open) {
                // Keep weak references between callbacks. An abruptly closed socket
                // can be removed from IX's client set without a Close notification.
                std::shared_ptr<ix::WebSocket> client;
                for (const auto& current : server_->getClients()) {
                    if (current.get() == &ws) { client = current; break; }
                }
                if (!client) return;
                const auto cid = state->getId();
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    for(auto it=clients_.begin();it!=clients_.end();){
                        if(it->second.expired())it=clients_.erase(it);
                        else ++it;
                    }
                    clients_[cid] = client;
                }
                spdlog::info("Mobile client connected: {}", cid);
                deliver(client,nlohmann::json{{"type","connected"},{"clientId",cid}}.dump());
            } else if (msg->type == ix::WebSocketMessageType::Close ||
                       msg->type == ix::WebSocketMessageType::Error) {
                std::lock_guard<std::mutex> lock(mutex_);
                clients_.erase(state->getId());
            } else if (msg->type == ix::WebSocketMessageType::Message) {
                const auto cid = state->getId();
                handleIncoming(cid, msg->str);
            }
        });

        auto res = server_->listen();
        if (res.first) {
            bound = true;
            break;
        }
            // listen() failed despite passing connect test - likely race, try next
            spdlog::warn("MobileWebSocket port {} listen failed, trying next...", port);
            port++;
            server_.reset();
        } // end for
        if (!bound) {
            spdlog::error("MobileWebSocket: no free port in range {}-{}", basePort, basePort + 19);
            return;
        }
        server_->start();
        running_ = true;
        port_ = port;

        // Write a discovery file so CloseCrab-Web can find all running windows.
        writePortFile();
        spdlog::info("MobileWebSocket started on port {}", port);
    }

    // The session id this window is currently working on. CloseCrab-Web uses it
    // to match a live window to its transcript precisely (instead of guessing by
    // sort order), so closed windows stop showing up as "live/controllable".
    void setSessionId(const std::string& id) {
        sessionId_ = id;
        if (running_) writePortFile();
    }

    void stop() {
        if (!running_) return;
        server_->stop();
        running_ = false;
        removePortFile();
    }

    int getPort() const { return port_; }

    // === Per-client send (Team Mode) ===
    void sendToClient(const std::string& clientId, const nlohmann::json& msg) {
        std::shared_ptr<ix::WebSocket> target;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it=clients_.find(clientId);
            if(it!=clients_.end())target=it->second.lock();
        }
        if(target)deliver(target,msg.dump(-1,' ',false,nlohmann::json::error_handler_t::replace));
    }

    void sendTextToClient(const std::string& clientId, const std::string& text) {
        sendToClient(clientId, {{"type", "text"}, {"content", text}});
    }

    void sendToolUseToClient(const std::string& clientId, const std::string& toolName, const std::string& desc) {
        sendToClient(clientId, {{"type", "tool_use"}, {"tool", toolName}, {"description", desc}});
    }

    void sendCompleteToClient(const std::string& clientId) {
        sendToClient(clientId, {{"type", "complete"}});
    }

    void sendErrorToClient(const std::string& clientId, const std::string& error) {
        sendToClient(clientId, {{"type", "error"}, {"content", error}});
    }

    // === Broadcast (legacy, still works for single-user mode) ===
    void sendText(const std::string& text) {
        broadcast({{"type", "text"}, {"content", text}});
    }

    void sendToolUse(const std::string& toolName, const std::string& description) {
        broadcast({{"type", "tool_use"}, {"tool", toolName}, {"description", description}});
    }

    void sendToolResult(const std::string& toolName, bool success, double elapsed) {
        broadcast({{"type", "tool_result"}, {"tool", toolName}, {"success", success}, {"elapsed", elapsed}});
    }

    void sendPermissionRequest(const std::string& toolName, const std::string& description, const std::string& requestId) {
        broadcast({{"type", "permission_request"}, {"tool", toolName}, {"description", description}, {"request_id", requestId}});
    }

    void sendError(const std::string& error) {
        broadcast({{"type", "error"}, {"content", error}});
    }

    void sendComplete() {
        broadcast({{"type", "complete"}});
    }

    void setMessageHandler(MessageHandler handler) {
        messageHandler_ = handler;
    }

    bool hasClients() const { return clientCount()>0; }

    int clientCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(std::count_if(clients_.begin(),clients_.end(),
            [](const auto& c){return !c.second.expired();}));
    }

    std::string getClientId(ix::WebSocket* ws) {
        std::lock_guard<std::mutex> lock(mutex_);
        for(const auto& c:clients_)if(c.second.lock().get()==ws)return c.first;
        return "";
    }

private:
    MobileWebSocket() = default;
    int port_ = 0;
    std::string portFilePath_;
    std::string sessionId_;

    // Write data/mobile-ws-port-<PID>.json so CloseCrab-Web can find all running windows.
    void writePortFile() {
        namespace fsys = std::filesystem;
        auto dir = fsys::current_path() / "data";
        if (!fsys::exists(dir)) { try { fsys::create_directories(dir); } catch (...) {} }
        int pid = CC_GETPID();
        portFilePath_ = (dir / ("mobile-ws-port-" + std::to_string(pid) + ".json")).string();
        try {
            nlohmann::json j = {{"pid", pid}, {"port", port_}, {"sessionId", sessionId_}};
            std::ofstream(portFilePath_) << j.dump();
        } catch (const std::exception& e) {
            spdlog::warn("Could not write port file: {}", e.what());
        }
    }

    void removePortFile() {
        if (!portFilePath_.empty()) {
            try { std::filesystem::remove(portFilePath_); } catch (...) {}
            portFilePath_.clear();
        }
    }

    static void deliver(const std::shared_ptr<ix::WebSocket>& socket, const std::string& data) {
        try {
            if(socket->getReadyState()==ix::ReadyState::Open)socket->send(data);
        } catch (const std::exception& e) {
            // The local inference stream must outlive a transient remote client.
            spdlog::warn("Mobile delivery interrupted: {}",e.what());
        }
    }

    void broadcast(const nlohmann::json& msg) {
        std::vector<std::shared_ptr<ix::WebSocket>> targets;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for(const auto& c:clients_)if(auto client=c.second.lock())targets.push_back(std::move(client));
        }
        if(targets.empty())return;
        const auto data=msg.dump(-1,' ',false,nlohmann::json::error_handler_t::replace);
        for(const auto& client:targets)deliver(client,data);
    }

    void handleIncoming(const std::string& clientId, const std::string& raw) {
        try {
            auto msg = nlohmann::json::parse(raw);
            std::string type = msg.value("type", "");
            if (messageHandler_) {
                messageHandler_(clientId, type, msg);
            }
        } catch (...) {}
    }

    mutable std::mutex mutex_;
    std::unique_ptr<ix::WebSocketServer> server_;
    std::map<std::string,std::weak_ptr<ix::WebSocket>> clients_;
    MessageHandler messageHandler_;
    bool running_ = false;
};

} // namespace closecrab
