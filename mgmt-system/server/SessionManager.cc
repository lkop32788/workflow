#include <chrono>
#include <sstream>
#include "SessionManager.h"

namespace ra {

static int64_t sess_now()
{
    using namespace std::chrono;
    return static_cast<int64_t>(
        duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

// ─── create_session ──────────────────────────────────────────────────────────
std::string SessionManager::create_session(const std::string& client_id,
                                            SessionType        type,
                                            const std::string& operator_name)
{
    std::lock_guard<std::mutex> lk(mutex_);

    std::ostringstream oss;
    oss << "s-" << next_id_++;
    std::string sid = oss.str();

    auto info            = std::make_shared<SessionInfo>();
    info->session_id     = sid;
    info->client_id      = client_id;
    info->operator_name  = operator_name;
    info->type           = type;
    info->state          = SessionState::PENDING;
    info->created_at     = sess_now();
    info->updated_at     = sess_now();

    sessions_[sid] = info;
    return sid;
}

// ─── get_session ─────────────────────────────────────────────────────────────
std::shared_ptr<SessionInfo>
SessionManager::get_session(const std::string& session_id)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = sessions_.find(session_id);
    return (it != sessions_.end()) ? it->second : nullptr;
}

// ─── update_state ─────────────────────────────────────────────────────────────
void SessionManager::update_state(const std::string& session_id,
                                   SessionState       new_state)
{
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
        it->second->state      = new_state;
        it->second->updated_at = sess_now();
    }
}

// ─── end_session ─────────────────────────────────────────────────────────────
void SessionManager::end_session(const std::string& session_id)
{
    update_state(session_id, SessionState::ENDED);
}

// ─── get_active_desktop_session ──────────────────────────────────────────────
std::string SessionManager::get_active_desktop_session(
    const std::string& client_id)
{
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto &kv : sessions_) {
        auto &s = kv.second;
        if (s->client_id == client_id &&
            s->type      == SessionType::DESKTOP &&
            s->state     == SessionState::ACTIVE)
        {
            return s->session_id;
        }
    }
    return {};
}

// ─── list_sessions ───────────────────────────────────────────────────────────
std::vector<std::shared_ptr<SessionInfo>> SessionManager::list_sessions()
{
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::shared_ptr<SessionInfo>> result;
    result.reserve(sessions_.size());
    for (auto &kv : sessions_)
        result.push_back(kv.second);
    return result;
}

} // namespace ra
