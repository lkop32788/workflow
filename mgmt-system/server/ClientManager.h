#pragma once

/*
 * ClientManager — thread-safe registry of all connected client agents.
 *
 * Each client maintains a pending-command queue.  The TCP heartbeat handler
 * drains this queue and embeds the commands in the heartbeat response so the
 * client can process them without a server-initiated push.
 */

#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

class WFConnection;  // forward declaration — defined in WFConnection.h

namespace ra {

// ─── Per-client data ──────────────────────────────────────────────────────────
struct ClientInfo {
    std::string client_id;    // unique "hostname-uuid" identifier
    std::string hostname;
    std::string os_version;
    std::string username;     // currently logged-in user
    std::string remote_ip;
    int64_t     registered_at = 0;  // unix timestamp
    int64_t     last_seen     = 0;  // unix timestamp
    bool        online        = false;

    // Commands queued by HTTP API; consumed on the next heartbeat response.
    // Protected by cmd_mutex.
    std::mutex              cmd_mutex;
    std::queue<std::string> pending_cmds;  // each entry is a JSON object string

    // Latest screen frame received from the client (base64-encoded JPEG).
    // Protected by frame_mutex.
    std::mutex  frame_mutex;
    std::string latest_frame;

    // Append-only chat log; each entry is a JSON object string.
    // Protected by chat_mutex.
    std::mutex               chat_mutex;
    std::vector<std::string> chat_log;
};

// ─── Manager singleton ────────────────────────────────────────────────────────
class ClientManager {
public:
    static ClientManager& instance()
    {
        static ClientManager inst;
        return inst;
    }

    // Register a new client connection.
    // Associates the ClientInfo with conn so that the WFConnection deleter
    // automatically marks the client offline when the TCP connection drops.
    std::shared_ptr<ClientInfo> register_client(
        WFConnection       *conn,
        const std::string&  client_id,
        const std::string&  hostname,
        const std::string&  os_version,
        const std::string&  username,
        const std::string&  remote_ip);

    // Called from the WFConnection deleter when a TCP connection is closed.
    void on_disconnect(const std::string& client_id);

    // Update last_seen and drain pending_cmds; returns the drained commands.
    // Called from the TCP heartbeat handler on every HEARTBEAT request.
    std::vector<std::string> heartbeat(WFConnection *conn);

    // Enqueue a JSON command string for the specified client.
    // Returns false if the client_id is unknown or currently offline.
    bool enqueue_command(const std::string& client_id, std::string cmd_json);

    // Store / retrieve the latest screen frame (base64 JPEG).
    void        update_frame(const std::string& client_id, const std::string& b64_jpeg);
    std::string get_frame   (const std::string& client_id);

    // Append / retrieve chat entries.
    void                     append_chat  (const std::string& client_id,
                                           const std::string& entry_json);
    std::vector<std::string> get_chat_log (const std::string& client_id);

    // Introspection helpers used by the HTTP API.
    std::vector<std::shared_ptr<ClientInfo>> list_clients();
    std::shared_ptr<ClientInfo>              get_by_id(const std::string& client_id);

private:
    ClientManager() = default;

    mutable std::mutex mutex_;
    std::unordered_map<std::string,    std::shared_ptr<ClientInfo>> id_map_;
    std::unordered_map<WFConnection *, std::shared_ptr<ClientInfo>> conn_map_;
};

} // namespace ra
