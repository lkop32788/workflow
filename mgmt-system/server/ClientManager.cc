#include <chrono>
#include "ClientManager.h"
#include "workflow/WFConnection.h"

namespace ra {

static int64_t now_secs()
{
    using namespace std::chrono;
    return static_cast<int64_t>(
        duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

// ─── register_client ─────────────────────────────────────────────────────────
std::shared_ptr<ClientInfo>
ClientManager::register_client(WFConnection       *conn,
                                const std::string&  client_id,
                                const std::string&  hostname,
                                const std::string&  os_version,
                                const std::string&  username,
                                const std::string&  remote_ip)
{
    auto info = std::make_shared<ClientInfo>();
    info->client_id     = client_id;
    info->hostname      = hostname;
    info->os_version    = os_version;
    info->username      = username;
    info->remote_ip     = remote_ip;
    info->registered_at = now_secs();
    info->last_seen     = now_secs();
    info->online        = true;

    // Capture a shared_ptr copy in the WFConnection deleter so that when the
    // TCP connection drops, the client is automatically marked offline.
    // The lambda keeps info alive until the deleter fires.
    conn->set_context(info.get(), [this, info](void *) mutable {
        on_disconnect(info->client_id);
    });

    std::lock_guard<std::mutex> lk(mutex_);
    id_map_[client_id] = info;
    conn_map_[conn]    = info;
    return info;
}

// ─── on_disconnect ────────────────────────────────────────────────────────────
void ClientManager::on_disconnect(const std::string& client_id)
{
    std::lock_guard<std::mutex> lk(mutex_);

    auto it = id_map_.find(client_id);
    if (it != id_map_.end()) {
        it->second->online    = false;
        it->second->last_seen = now_secs();
    }

    // Remove all conn_map_ entries for this client_id (only one in practice).
    for (auto cit = conn_map_.begin(); cit != conn_map_.end(); ) {
        if (cit->second->client_id == client_id)
            cit = conn_map_.erase(cit);
        else
            ++cit;
    }
}

// ─── heartbeat ───────────────────────────────────────────────────────────────
std::vector<std::string> ClientManager::heartbeat(WFConnection *conn)
{
    std::vector<std::string> cmds;

    std::lock_guard<std::mutex> lk(mutex_);
    auto it = conn_map_.find(conn);
    if (it == conn_map_.end())
        return cmds;

    auto &info      = it->second;
    info->last_seen = now_secs();
    info->online    = true;

    std::lock_guard<std::mutex> clk(info->cmd_mutex);
    while (!info->pending_cmds.empty()) {
        cmds.push_back(std::move(info->pending_cmds.front()));
        info->pending_cmds.pop();
    }
    return cmds;
}

// ─── enqueue_command ─────────────────────────────────────────────────────────
bool ClientManager::enqueue_command(const std::string& client_id,
                                    std::string        cmd_json)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    if (it == id_map_.end() || !it->second->online)
        return false;

    std::lock_guard<std::mutex> clk(it->second->cmd_mutex);
    it->second->pending_cmds.push(std::move(cmd_json));
    return true;
}

// ─── update_frame / get_frame ────────────────────────────────────────────────
void ClientManager::update_frame(const std::string& client_id,
                                  const std::string& b64_jpeg)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    if (it == id_map_.end()) return;

    std::lock_guard<std::mutex> flk(it->second->frame_mutex);
    it->second->latest_frame = b64_jpeg;
}

std::string ClientManager::get_frame(const std::string& client_id)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    if (it == id_map_.end()) return {};

    std::lock_guard<std::mutex> flk(it->second->frame_mutex);
    return it->second->latest_frame;
}

// ─── append_chat / get_chat_log ──────────────────────────────────────────────
void ClientManager::append_chat(const std::string& client_id,
                                 const std::string& entry_json)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    if (it == id_map_.end()) return;

    std::lock_guard<std::mutex> clk(it->second->chat_mutex);
    it->second->chat_log.push_back(entry_json);
}

std::vector<std::string>
ClientManager::get_chat_log(const std::string& client_id)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    if (it == id_map_.end()) return {};

    std::lock_guard<std::mutex> clk(it->second->chat_mutex);
    return it->second->chat_log;
}

// ─── list_clients / get_by_id ────────────────────────────────────────────────
std::vector<std::shared_ptr<ClientInfo>> ClientManager::list_clients()
{
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::shared_ptr<ClientInfo>> result;
    result.reserve(id_map_.size());
    for (auto &kv : id_map_)
        result.push_back(kv.second);
    return result;
}

std::shared_ptr<ClientInfo>
ClientManager::get_by_id(const std::string& client_id)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = id_map_.find(client_id);
    return (it != id_map_.end()) ? it->second : nullptr;
}

} // namespace ra
