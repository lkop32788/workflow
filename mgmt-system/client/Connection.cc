#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sstream>
#include <thread>
#include <chrono>

#include "workflow/WFTaskFactory.h"
#include "workflow/WFGlobal.h"
#include "workflow/json_parser.h"

#include "Connection.h"
#include "ConsentDialog.h"

namespace ra {

// ─── Helper: escape a string for JSON ────────────────────────────────────────
static std::string cli_json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out;
}

// ─── Helper: get string field from JSON object ────────────────────────────────
static std::string get_jstr(const json_object_t *obj, const char *key)
{
    const json_value_t *v = json_object_find(key, obj);
    if (!v || json_value_type(v) != JSON_VALUE_STRING)
        return {};
    return json_value_string(v);
}

// ─── Constructor ─────────────────────────────────────────────────────────────
Connection::Connection(const std::string& server_host,
                       unsigned short     server_port,
                       const std::string& client_id,
                       const std::string& hostname,
                       const std::string& os_version,
                       const std::string& username)
    : host_(server_host),
      port_(server_port),
      client_id_(client_id),
      hostname_(hostname),
      os_version_(os_version),
      username_(username)
{}

// ─── make_task ───────────────────────────────────────────────────────────────
WFRATask *Connection::make_task(uint16_t type, const std::string& payload)
{
    using NTF = WFNetworkTaskFactory<RARequest, RAResponse>;
    WFRATask *task = NTF::create_client_task(
        TT_TCP, host_, port_, /*retry=*/1,
        [](WFRATask *) {});  // empty default callback

    task->set_keep_alive(90 * 1000);  // 90 s keep-alive window
    task->get_req()->set_msg_type(type);
    task->get_req()->set_seq_no(next_seq());
    task->get_req()->set_payload(payload);
    task->get_resp()->set_size_limit(64 * 1024 * 1024);
    return task;
}

// ─── stop ────────────────────────────────────────────────────────────────────
void Connection::stop()
{
    running_.store(false);
    wait_group_.done();
}

// ─── send_fire_forget ────────────────────────────────────────────────────────
// Creates a task and starts it as an independent series.  The callback logs
// errors but does not block the caller.
void Connection::send_fire_forget(uint16_t type, const std::string& payload)
{
    WFRATask *task = make_task(type, payload);
    task->set_callback([type](WFRATask *t) {
        int state = t->get_state();
        if (state != WFT_STATE_SUCCESS) {
            fprintf(stderr, "[Client] send failed  type=0x%04x  state=%d  err=%d\n",
                    type, state, t->get_error());
        }
    });
    Workflow::start_series_work(task, nullptr);
}

// ─── send_chat ───────────────────────────────────────────────────────────────
void Connection::send_chat(const std::string& text)
{
    char payload[2048];
    snprintf(payload, sizeof(payload),
        "{\"client_id\":\"%s\",\"text\":\"%s\"}",
        cli_json_escape(client_id_).c_str(),
        cli_json_escape(text).c_str());
    send_fire_forget(MSG_CHAT, payload);
}

// ─── send_screen_frame ───────────────────────────────────────────────────────
void Connection::send_screen_frame()
{
    if (!capture_func_) return;

    std::string b64_jpeg;
    if (!capture_func_(b64_jpeg) || b64_jpeg.empty()) return;

    // Payload size guard: skip oversized frames
    if (b64_jpeg.size() > 8 * 1024 * 1024) {
        fprintf(stderr, "[Client] Frame too large (%zu bytes), skipping\n",
                b64_jpeg.size());
        return;
    }

    std::string payload =
        "{\"client_id\":\"" + cli_json_escape(client_id_) + "\","
        "\"frame\":\"" + b64_jpeg + "\"}";
    send_fire_forget(MSG_SCREEN_FRAME, payload);
}

// ─── dispatch_command ────────────────────────────────────────────────────────
void Connection::dispatch_command(const std::string& cmd_json)
{
    json_value_t *jv = json_value_parse(cmd_json.c_str());
    if (!jv) return;

    const json_object_t *obj = nullptr;
    if (json_value_type(jv) == JSON_VALUE_OBJECT)
        obj = json_value_object(jv);

    if (!obj) { json_value_destroy(jv); return; }

    std::string type       = get_jstr(obj, "type");
    std::string session_id = get_jstr(obj, "session_id");
    std::string op_name    = get_jstr(obj, "operator");
    std::string from       = get_jstr(obj, "from");

    if (type == "desktop_request") {
        handle_desktop_request(session_id, op_name);
    } else if (type == "control_request") {
        handle_control_request(session_id, op_name);
    } else if (type == "file_request") {
        std::string filename = get_jstr(obj, "filename");
        std::string data_b64 = get_jstr(obj, "data");
        const json_value_t *sv = json_object_find("size", obj);
        long long fsize = (sv && json_value_type(sv) == JSON_VALUE_NUMBER)
                          ? (long long)json_value_number(sv) : 0;
        handle_file_request(session_id, op_name, filename, fsize, data_b64);
    } else if (type == "chat") {
        std::string text = get_jstr(obj, "text");
        handle_chat(from, text);
    } else if (type == "broadcast") {
        std::string message = get_jstr(obj, "message");
        handle_broadcast(session_id, from, message);
    } else if (type == "session_end") {
        handle_session_end(session_id);
    } else if (type == "control_event") {
        handle_control_event(cmd_json);
    } else {
        fprintf(stderr, "[Client] Unknown command type: %s\n", type.c_str());
    }

    json_value_destroy(jv);
}

// ─── handle_desktop_request ──────────────────────────────────────────────────
void Connection::handle_desktop_request(const std::string& session_id,
                                         const std::string& op_name)
{
    std::string msg = "Operator \"" + op_name + "\" wants to view your screen.";
    bool accepted = show_consent_dialog("Remote Desktop Request", msg);

    // Send consent result
    char payload[512];
    snprintf(payload, sizeof(payload),
        "{\"session_id\":\"%s\",\"result\":\"%s\",\"client_id\":\"%s\"}",
        cli_json_escape(session_id).c_str(),
        accepted ? CONSENT_ACCEPT : CONSENT_DECLINE,
        cli_json_escape(client_id_).c_str());
    send_fire_forget(MSG_CONSENT_RESULT, payload);

    if (accepted) {
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            desktop_session_id_ = session_id;
        }
        fprintf(stdout,
            "[Client] Desktop session %s started — sending frames at ~%d Hz\n",
            session_id.c_str(), 1000 / FAST_HEARTBEAT_MS);
        show_notification("Remote Desktop Active",
            "Screen sharing with \"" + op_name + "\" is now active.\n"
            "Press Ctrl-C or use the tray icon to stop.");
    } else {
        fprintf(stdout, "[Client] Desktop request declined for session %s\n",
                session_id.c_str());
    }
}

// ─── handle_control_request ──────────────────────────────────────────────────
void Connection::handle_control_request(const std::string& session_id,
                                         const std::string& op_name)
{
    std::string msg = "Operator \"" + op_name + "\" wants to control "
                      "your mouse and keyboard.";
    bool accepted = show_consent_dialog("Remote Control Request", msg);

    char payload[512];
    snprintf(payload, sizeof(payload),
        "{\"session_id\":\"%s\",\"result\":\"%s\",\"client_id\":\"%s\"}",
        cli_json_escape(session_id).c_str(),
        accepted ? CONSENT_ACCEPT : CONSENT_DECLINE,
        cli_json_escape(client_id_).c_str());
    send_fire_forget(MSG_CONSENT_RESULT, payload);

    if (accepted) {
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            control_session_id_ = session_id;
        }
        show_notification("Remote Control Active",
            "\"" + op_name + "\" can now control your input devices.");
        fprintf(stdout, "[Client] Control session %s started.\n",
                session_id.c_str());
    } else {
        fprintf(stdout, "[Client] Control request declined for session %s\n",
                session_id.c_str());
    }
}

// ─── handle_file_request ─────────────────────────────────────────────────────
void Connection::handle_file_request(const std::string& session_id,
                                      const std::string& op_name,
                                      const std::string& filename,
                                      long long          fsize,
                                      const std::string& data_b64)
{
    char msg[512];
    snprintf(msg, sizeof(msg),
        "Operator \"%s\" wants to send you the file:\n  %s  (%lld bytes)",
        op_name.c_str(), filename.c_str(), fsize);
    bool accepted = show_consent_dialog("File Receive Request", msg);

    char payload[512];
    snprintf(payload, sizeof(payload),
        "{\"session_id\":\"%s\",\"result\":\"%s\",\"client_id\":\"%s\"}",
        cli_json_escape(session_id).c_str(),
        accepted ? CONSENT_ACCEPT : CONSENT_DECLINE,
        cli_json_escape(client_id_).c_str());
    send_fire_forget(MSG_FILE_RESULT, payload);

    if (accepted && !data_b64.empty()) {
        // Write the base64 payload to ~/Downloads/<filename>
        // (A real implementation would base64-decode the data first.)
        const char *home = getenv("HOME");
        std::string out_path =
            std::string(home ? home : "/tmp") + "/Downloads/" + filename;

        FILE *fp = fopen(out_path.c_str(), "w");
        if (fp) {
            fwrite(data_b64.data(), 1, data_b64.size(), fp);
            fclose(fp);
            fprintf(stdout,
                "[Client] File saved to %s (base64, %zu bytes)\n",
                out_path.c_str(), data_b64.size());
        } else {
            fprintf(stderr, "[Client] Cannot write file to %s\n",
                    out_path.c_str());
        }
    }
}

// ─── handle_chat ─────────────────────────────────────────────────────────────
void Connection::handle_chat(const std::string& from,
                              const std::string& text)
{
    fprintf(stdout, "[Chat] %s: %s\n", from.c_str(), text.c_str());
    show_notification("New message from " + from, text);
}

// ─── handle_broadcast ────────────────────────────────────────────────────────
void Connection::handle_broadcast(const std::string& session_id,
                                   const std::string& from,
                                   const std::string& message)
{
    fprintf(stdout, "[Broadcast] from=%s  message=%s\n",
            from.c_str(), message.c_str());

    show_notification("System Notification from " + from, message);

    // Send acknowledgement
    char payload[512];
    snprintf(payload, sizeof(payload),
        "{\"session_id\":\"%s\",\"client_id\":\"%s\"}",
        cli_json_escape(session_id).c_str(),
        cli_json_escape(client_id_).c_str());
    send_fire_forget(MSG_NOTIFY_ACK, payload);
}

// ─── handle_session_end ──────────────────────────────────────────────────────
void Connection::handle_session_end(const std::string& session_id)
{
    fprintf(stdout, "[Client] Session %s ended by operator.\n",
            session_id.c_str());

    std::lock_guard<std::mutex> lk(session_mutex_);
    if (desktop_session_id_ == session_id) {
        desktop_session_id_.clear();
        show_notification("Remote Desktop Ended",
            "The screen sharing session has been terminated.");
    }
    if (control_session_id_ == session_id) {
        control_session_id_.clear();
        show_notification("Remote Control Ended",
            "The remote control session has been terminated.");
    }
}

// ─── handle_control_event ────────────────────────────────────────────────────
// Executes a mouse/keyboard event on the local desktop.
// Platform-specific implementation is required; this provides a stub that
// logs the event and shows how to extend it.
void Connection::handle_control_event(const std::string& event_json)
{
    // Parse event fields
    json_value_t *jv = json_value_parse(event_json.c_str());
    if (!jv) return;

    const json_object_t *obj = nullptr;
    if (json_value_type(jv) == JSON_VALUE_OBJECT)
        obj = json_value_object(jv);

    if (obj) {
        std::string event_type = get_jstr(obj, "event_type");

#if defined(__linux__) && defined(HAVE_XTEST)
        // Linux + XTest extension (requires -lX11 -lXtst)
        // Example:
        //   Display *dpy = XOpenDisplay(nullptr);
        //   if (event_type == "mouse_move") {
        //       int x = (int)json_value_number(json_object_find("x", obj));
        //       int y = (int)json_value_number(json_object_find("y", obj));
        //       XWarpPointer(dpy, None, DefaultRootWindow(dpy), 0,0,0,0, x, y);
        //       XFlush(dpy);
        //   } else if (event_type == "mouse_click") { ... }
        //   else if (event_type == "key_press") {
        //       std::string key = get_jstr(obj, "key");
        //       KeySym ks = XStringToKeysym(key.c_str());
        //       KeyCode kc = XKeysymToKeycode(dpy, ks);
        //       XTestFakeKeyEvent(dpy, kc, True, 0);
        //       XTestFakeKeyEvent(dpy, kc, False, 0);
        //       XFlush(dpy);
        //   }
        (void)event_type;
#else
        fprintf(stdout, "[ControlEvent] type=%s  (platform stub)\n",
                event_type.c_str());
#endif
    }

    json_value_destroy(jv);
}

// ─── do_register ─────────────────────────────────────────────────────────────
void Connection::do_register()
{
    char payload[1024];
    snprintf(payload, sizeof(payload),
        "{\"client_id\":\"%s\",\"hostname\":\"%s\","
        "\"os_version\":\"%s\",\"username\":\"%s\"}",
        cli_json_escape(client_id_).c_str(),
        cli_json_escape(hostname_).c_str(),
        cli_json_escape(os_version_).c_str(),
        cli_json_escape(username_).c_str());

    WFRATask *task = make_task(MSG_REGISTER, payload);
    task->set_callback([this](WFRATask *t) {
        if (t->get_state() == WFT_STATE_SUCCESS) {
            fprintf(stdout, "[Client] Registered with server as client_id=%s\n",
                    client_id_.c_str());
        } else {
            fprintf(stderr, "[Client] Registration failed: %s\n",
                    WFGlobal::get_error_string(t->get_state(), t->get_error()));
        }
    });
    Workflow::start_series_work(task, nullptr);
}

// ─── start_heartbeat_loop ────────────────────────────────────────────────────
void Connection::start_heartbeat_loop()
{
    // Use a WFRepeaterTask to drive the loop.  Each iteration:
    //  1. Wait for the current heartbeat interval.
    //  2. Send MSG_HEARTBEAT.
    //  3. Process the commands in the response.
    //  4. If in desktop-session mode, also send a screen frame.

    auto create_fn = [this](WFRepeaterTask *) -> SubTask * {
        if (!running_.load())
            return nullptr;  // terminate loop

        // ── Determine current heartbeat interval ─────────────────────────
        bool in_desktop = false;
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            in_desktop = !desktop_session_id_.empty();
        }
        int interval_ms = in_desktop ? FAST_HEARTBEAT_MS : HEARTBEAT_MS;

        // ── Build heartbeat sequence: [timer] → [heartbeat] ──────────────
        char hb_payload[256];
        snprintf(hb_payload, sizeof(hb_payload),
            "{\"client_id\":\"%s\"}",
            cli_json_escape(client_id_).c_str());

        WFRATask *hb_task = make_task(MSG_HEARTBEAT, hb_payload);
        hb_task->set_callback([this, in_desktop](WFRATask *t) {
            if (t->get_state() != WFT_STATE_SUCCESS) {
                fprintf(stderr, "[Client] Heartbeat failed: %s\n",
                        WFGlobal::get_error_string(t->get_state(), t->get_error()));
                return;
            }

            // Parse pending commands from response
            const std::string& resp_payload = t->get_resp()->get_payload();
            if (!resp_payload.empty()) {
                json_value_t *jv = json_value_parse(resp_payload.c_str());
                if (jv && json_value_type(jv) == JSON_VALUE_OBJECT) {
                    const json_object_t *obj = json_value_object(jv);
                    const json_value_t *cmds_v = json_object_find("cmds", obj);
                    if (cmds_v && json_value_type(cmds_v) == JSON_VALUE_ARRAY) {
                        const json_array_t *cmds = json_value_array(cmds_v);
                        const json_value_t *cmd  = nullptr;
                        json_array_for_each(cmd, cmds) {
                            // Re-serialise each command back to string so
                            // dispatch_command can re-parse it uniformly.
                            // In production, pass the json_value_t directly.
                            if (json_value_type(cmd) != JSON_VALUE_OBJECT)
                                continue;
                            const json_object_t *co = json_value_object(cmd);
                            // Build a minimal JSON string from cmd fields
                            std::string cmd_str = "{";
                            const char *name = nullptr;
                            const json_value_t *val = nullptr;
                            json_object_for_each(name, val, co) {
                                cmd_str += "\"";
                                cmd_str += cli_json_escape(name);
                                cmd_str += "\":";
                                if (json_value_type(val) == JSON_VALUE_STRING) {
                                    cmd_str += "\"";
                                    cmd_str += cli_json_escape(
                                        json_value_string(val));
                                    cmd_str += "\"";
                                } else if (json_value_type(val) ==
                                           JSON_VALUE_NUMBER) {
                                    char nb[64];
                                    snprintf(nb, sizeof(nb), "%g",
                                             json_value_number(val));
                                    cmd_str += nb;
                                } else if (json_value_type(val) ==
                                           JSON_VALUE_TRUE) {
                                    cmd_str += "true";
                                } else if (json_value_type(val) ==
                                           JSON_VALUE_FALSE) {
                                    cmd_str += "false";
                                } else {
                                    cmd_str += "null";
                                }
                                cmd_str += ",";
                            }
                            if (cmd_str.back() == ',') cmd_str.pop_back();
                            cmd_str += "}";
                            dispatch_command(cmd_str);
                        }
                    }
                }
                if (jv) json_value_destroy(jv);
            }

            // If in desktop session, immediately send a screen frame.
            if (in_desktop)
                send_screen_frame();
        });

        // Return a timer; when it fires, push the heartbeat task onto the
        // same series so it executes next: [wait interval_ms] → [heartbeat].
        WFRATask *hb_task_ptr = hb_task;
        WFTimerTask *timer = WFTaskFactory::create_timer_task(
            static_cast<unsigned>(interval_ms) * 1000,
            [hb_task_ptr](WFTimerTask *t) {
                series_of(t)->push_back(hb_task_ptr);
            });
        return timer;
    };

    WFRepeaterTask *repeater =
        WFTaskFactory::create_repeater_task(std::move(create_fn), nullptr);

    Workflow::start_series_work(repeater,
        [this](const SeriesWork *) { wait_group_.done(); });
}

// ─── run ─────────────────────────────────────────────────────────────────────
void Connection::run()
{
    running_.store(true);

    // Re-initialise wait_group (in case run() is called more than once).
    // WFFacilities::WaitGroup is not re-usable, so we don't reset; just
    // use a fresh one via an inline counter-reset workaround.
    // (Simplified: assume run() is called once per process lifetime.)

    do_register();
    start_heartbeat_loop();

    wait_group_.wait();
    running_.store(false);
}

} // namespace ra
