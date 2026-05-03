#pragma once

/*
 * Connection — manages the client agent's persistent TCP connection to the
 * remote-assistance server.
 *
 * Design:
 *  • A WFRepeaterTask drives the main heartbeat loop (every HEARTBEAT_MS ms).
 *  • Each heartbeat sends a MSG_HEARTBEAT and reads pending commands from the
 *    server's response.
 *  • Commands that require consent (desktop, control, file) show a local
 *    dialog via ConsentDialog, then send MSG_CONSENT_RESULT.
 *  • Screen frames, chat messages, and other uploads are sent as standalone
 *    requests on demand.
 *  • When in "desktop session" state the heartbeat interval drops to
 *    FAST_HEARTBEAT_MS to reduce screen-frame latency.
 */

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

#include "workflow/WFTaskFactory.h"
#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "common/Protocol.h"
#include "common/RAMessage.h"

namespace ra {

using WFRATask = WFNetworkTask<RARequest, RAResponse>;

// ─── Screen-capture callback type ────────────────────────────────────────────
// The platform-specific capture implementation fills the provided string with
// a base64-encoded JPEG and returns true on success.
using CaptureFunc = std::function<bool(std::string& /*out base64_jpeg*/)>;

class Connection {
public:
    Connection(const std::string& server_host,
               unsigned short     server_port,
               const std::string& client_id,
               const std::string& hostname,
               const std::string& os_version,
               const std::string& username);

    ~Connection() = default;

    // Register a screen-capture function.  If not set, desktop sessions will
    // be declined automatically.
    void set_capture_func(CaptureFunc fn) { capture_func_ = std::move(fn); }

    // Start the heartbeat loop; blocks until stop() is called.
    void run();

    // Request a graceful shutdown (safe to call from a signal handler).
    void stop();

    // Send a chat message to the operator (called from a UI or STDIN reader).
    void send_chat(const std::string& text);

private:
    // ── Connection parameters ────────────────────────────────────────────────
    std::string    host_;
    unsigned short port_;
    std::string    client_id_;
    std::string    hostname_;
    std::string    os_version_;
    std::string    username_;
    CaptureFunc    capture_func_;

    // ── Runtime state ────────────────────────────────────────────────────────
    std::atomic<bool>    running_        {false};
    std::atomic<uint32_t> seq_          {0};

    // Active session IDs (empty = no session)
    std::mutex   session_mutex_;
    std::string  desktop_session_id_;
    std::string  control_session_id_;

    WFFacilities::WaitGroup wait_group_{1};

    // ── Helpers ──────────────────────────────────────────────────────────────
    uint32_t next_seq() { return ++seq_; }

    WFRATask *make_task(uint16_t type, const std::string& payload);

    void do_register();
    void start_heartbeat_loop();

    // Command dispatcher — called for each command in a heartbeat response.
    void dispatch_command(const std::string& cmd_json);

    // Individual command handlers (may block while showing consent dialogs).
    void handle_desktop_request(const std::string& session_id,
                                 const std::string& op_name);
    void handle_control_request(const std::string& session_id,
                                 const std::string& op_name);
    void handle_file_request(const std::string& session_id,
                              const std::string& op_name,
                              const std::string& filename,
                              long long          fsize,
                              const std::string& data_b64);
    void handle_chat(const std::string& from, const std::string& text);
    void handle_broadcast(const std::string& session_id,
                           const std::string& from,
                           const std::string& message);
    void handle_session_end(const std::string& session_id);
    void handle_control_event(const std::string& event_json);

    // Send a single RA message and discard the response (fire-and-forget).
    void send_fire_forget(uint16_t type, const std::string& payload);

    // Send a screen frame (base64 JPEG) to the server.
    void send_screen_frame();

    // Normal and fast heartbeat intervals.
    static constexpr int HEARTBEAT_MS      = 5000;
    static constexpr int FAST_HEARTBEAT_MS = 200;
};

} // namespace ra
