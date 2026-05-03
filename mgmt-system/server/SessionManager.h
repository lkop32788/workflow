#pragma once

/*
 * SessionManager — lifecycle management for all remote-assistance sessions.
 *
 * A session tracks one ongoing interaction between a console operator and a
 * client agent: desktop viewing, input control, file push, chat, or a
 * broadcast notification.
 *
 * Thread-safety: all public methods are safe to call from concurrent threads
 * (HTTP API and TCP server callbacks run on different thread pools).
 */

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/Protocol.h"

namespace ra {

// ─── Per-session data ─────────────────────────────────────────────────────────
struct SessionInfo {
    std::string  session_id;     // "s-<uuid>" unique identifier
    std::string  client_id;      // target client
    std::string  operator_name;  // console user who initiated the session
    SessionType  type;
    SessionState state;
    int64_t      created_at;     // unix timestamp
    int64_t      updated_at;     // unix timestamp
};

// ─── Singleton ────────────────────────────────────────────────────────────────
class SessionManager {
public:
    static SessionManager& instance()
    {
        static SessionManager inst;
        return inst;
    }

    // Create a new session in PENDING state and return its ID.
    std::string create_session(const std::string& client_id,
                               SessionType        type,
                               const std::string& operator_name);

    // Retrieve a session by ID (returns nullptr if not found).
    std::shared_ptr<SessionInfo> get_session(const std::string& session_id);

    // Transition a session to a new state and update its timestamp.
    void update_state(const std::string& session_id, SessionState new_state);

    // Convenience: mark a session ENDED (called by MSG_SESSION_END handler and
    // the DELETE /api/sessions/{id} HTTP endpoint).
    void end_session(const std::string& session_id);

    // Find the active DESKTOP session for a client (returns "" if none).
    std::string get_active_desktop_session(const std::string& client_id);

    // List all sessions (thread-safe snapshot).
    std::vector<std::shared_ptr<SessionInfo>> list_sessions();

private:
    SessionManager() = default;

    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<SessionInfo>> sessions_;
    uint64_t next_id_ = 1;  // monotonic counter for session ID generation
};

} // namespace ra
