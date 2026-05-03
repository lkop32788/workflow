/*
 * Remote-Assistance Management Server
 * ─────────────────────────────────────────────────────────────────────────────
 * Runs two servers in the same process:
 *
 *   TCP port 9090  — custom protocol server for client agents
 *   HTTP port 8080 — REST API for the operator console
 *
 * Usage:
 *   ra-server [tcp-port] [http-port]
 *   ra-server               # defaults: tcp=9090, http=8080
 *
 * ─────────────────────────────────────────────────────────────────────────────
 * HTTP API (all responses are JSON):
 *
 *   GET    /api/clients                  list all known clients
 *   GET    /api/clients/{id}             get one client's info
 *   POST   /api/clients/{id}/desktop     request remote desktop (scene 2)
 *   POST   /api/clients/{id}/control     request remote control (scene 3)
 *   POST   /api/clients/{id}/chat        send a chat message    (scene 4)
 *   POST   /api/clients/{id}/file        push a file            (scene 5)
 *   POST   /api/broadcast                broadcast notification  (scene 6)
 *   GET    /api/clients/{id}/screen      latest screen frame (base64 JPEG)
 *   GET    /api/clients/{id}/chat        chat history
 *   GET    /api/sessions                 list all sessions
 *   DELETE /api/sessions/{id}            end a session
 * ─────────────────────────────────────────────────────────────────────────────
 */

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sstream>
#include <string>

#include "workflow/WFHttpServer.h"
#include "workflow/WFServer.h"
#include "workflow/WFFacilities.h"
#include "workflow/WFTaskFactory.h"
#include "workflow/WFConnection.h"
#include "workflow/HttpMessage.h"
#include "workflow/json_parser.h"

#include "common/Protocol.h"
#include "common/RAMessage.h"
#include "ClientManager.h"
#include "SessionManager.h"

using namespace ra;

using WFRATask   = WFNetworkTask<RARequest, RAResponse>;
using WFRAServer = WFServer<RARequest, RAResponse>;

// ─── Helpers ─────────────────────────────────────────────────────────────────

static std::string json_escape(const std::string &s)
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

static std::string session_type_str(SessionType t)
{
    switch (t) {
    case SessionType::DESKTOP: return "desktop";
    case SessionType::CONTROL: return "control";
    case SessionType::CHAT:    return "chat";
    case SessionType::FILE:    return "file";
    case SessionType::NOTIFY:  return "notify";
    }
    return "unknown";
}

static std::string session_state_str(SessionState s)
{
    switch (s) {
    case SessionState::PENDING:  return "pending";
    case SessionState::ACTIVE:   return "active";
    case SessionState::DECLINED: return "declined";
    case SessionState::ENDED:    return "ended";
    }
    return "unknown";
}

// Helper: get a string field from a parsed JSON object (returns "" if absent).
static std::string jstr(const json_object_t *obj, const char *key)
{
    const json_value_t *v = json_object_find(key, obj);
    if (!v || json_value_type(v) != JSON_VALUE_STRING)
        return {};
    return json_value_string(v);
}

// Build a minimal JSON representation of one ClientInfo.
static std::string client_to_json(const ClientInfo &c)
{
    char buf[1024];
    snprintf(buf, sizeof(buf),
        "{\"client_id\":\"%s\",\"hostname\":\"%s\",\"os_version\":\"%s\","
        "\"username\":\"%s\",\"remote_ip\":\"%s\","
        "\"online\":%s,\"last_seen\":%lld}",
        json_escape(c.client_id).c_str(),
        json_escape(c.hostname).c_str(),
        json_escape(c.os_version).c_str(),
        json_escape(c.username).c_str(),
        json_escape(c.remote_ip).c_str(),
        c.online ? "true" : "false",
        (long long)c.last_seen);
    return buf;
}

// Build a JSON representation of one SessionInfo.
static std::string session_to_json(const SessionInfo &s)
{
    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"session_id\":\"%s\",\"client_id\":\"%s\","
        "\"operator\":\"%s\",\"type\":\"%s\",\"state\":\"%s\","
        "\"created_at\":%lld,\"updated_at\":%lld}",
        json_escape(s.session_id).c_str(),
        json_escape(s.client_id).c_str(),
        json_escape(s.operator_name).c_str(),
        session_type_str(s.type).c_str(),
        session_state_str(s.state).c_str(),
        (long long)s.created_at,
        (long long)s.updated_at);
    return buf;
}

// Set common HTTP response headers and body.
static void http_reply(protocol::HttpResponse *resp,
                       const char *status,
                       const std::string &body,
                       const char *content_type = "application/json")
{
    resp->set_http_version("HTTP/1.1");
    resp->set_status_code(status);
    resp->set_reason_phrase("");
    resp->add_header_pair("Content-Type",  content_type);
    resp->add_header_pair("Cache-Control", "no-cache");
    resp->add_header_pair("Access-Control-Allow-Origin", "*");
    resp->append_output_body(body.data(), body.size());
}

// Extract the peer IP from an HTTP task.
static std::string peer_ip(WFHttpTask *task)
{
    struct sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    char buf[64] = "unknown";
    task->get_peer_addr(reinterpret_cast<struct sockaddr *>(&addr), &len);
    if (addr.ss_family == AF_INET)
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(&addr)->sin_addr,
                  buf, sizeof(buf));
    else if (addr.ss_family == AF_INET6)
        inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(&addr)->sin6_addr,
                  buf, sizeof(buf));
    return buf;
}

// ─── TCP server process() ─────────────────────────────────────────────────────
// Called once per incoming RA message from a connected client agent.
static void tcp_process(WFRATask *task)
{
    RARequest   *req  = task->get_req();
    RAResponse  *resp = task->get_resp();
    WFConnection *conn = task->get_connection();

    auto &cm = ClientManager::instance();
    auto &sm = SessionManager::instance();

    const uint16_t    type    = req->get_msg_type();
    const uint32_t    seq     = req->get_seq_no();
    const std::string payload = req->get_payload();

    // Keep the connection alive between heartbeats.
    task->set_keep_alive(60 * 1000);

    // Parse payload JSON (may be empty for some message types).
    json_value_t *jv   = payload.empty() ? nullptr : json_value_parse(payload.c_str());
    const json_object_t *obj = (jv && json_value_type(jv) == JSON_VALUE_OBJECT)
                               ? json_value_object(jv) : nullptr;

    auto make_ack = [&](const std::string &extra = "") {
        std::string body = "{\"ok\":true";
        if (!extra.empty()) body += "," + extra;
        body += "}";
        resp->set_msg_type(MSG_ACK);
        resp->set_seq_no(seq);
        resp->set_payload(std::move(body));
    };

    switch (type) {
    // ─────────────────────────────────────────────────────────────────────────
    // Scene 1: Client registration
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_REGISTER: {
        if (!obj) { make_ack(); break; }

        std::string client_id  = jstr(obj, "client_id");
        std::string hostname   = jstr(obj, "hostname");
        std::string os_version = jstr(obj, "os_version");
        std::string username   = jstr(obj, "username");

        // Derive remote IP from the TCP connection.
        struct sockaddr_storage addr{};
        socklen_t alen = sizeof(addr);
        char ip_buf[64] = "unknown";
        task->get_peer_addr(reinterpret_cast<struct sockaddr *>(&addr), &alen);
        if (addr.ss_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(&addr)->sin_addr,
                      ip_buf, sizeof(ip_buf));
        else if (addr.ss_family == AF_INET6)
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(&addr)->sin6_addr,
                      ip_buf, sizeof(ip_buf));

        if (client_id.empty())
            client_id = hostname + "-" + ip_buf;

        cm.register_client(conn, client_id, hostname, os_version,
                            username, ip_buf);

        fprintf(stdout, "[TCP] REGISTER  client_id=%s  ip=%s\n",
                client_id.c_str(), ip_buf);

        make_ack("\"client_id\":\"" + json_escape(client_id) + "\"");
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 1: Heartbeat (primary command-delivery mechanism)
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_HEARTBEAT: {
        std::vector<std::string> cmds = cm.heartbeat(conn);

        // Build response: {"ok":true,"cmds":[...]}
        std::string body = "{\"ok\":true,\"cmds\":[";
        for (size_t i = 0; i < cmds.size(); ++i) {
            if (i > 0) body += ",";
            body += cmds[i];
        }
        body += "]}";

        resp->set_msg_type(MSG_HEARTBEAT);
        resp->set_seq_no(seq);
        resp->set_payload(std::move(body));
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 2: Client sends consent result for desktop / control / file
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_CONSENT_RESULT: {
        if (!obj) { make_ack(); break; }

        std::string session_id = jstr(obj, "session_id");
        std::string result     = jstr(obj, "result");

        fprintf(stdout, "[TCP] CONSENT   session=%s  result=%s\n",
                session_id.c_str(), result.c_str());

        if (result == CONSENT_ACCEPT)
            sm.update_state(session_id, SessionState::ACTIVE);
        else
            sm.update_state(session_id, SessionState::DECLINED);

        make_ack();
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 2: Client uploads a screen frame
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_SCREEN_FRAME: {
        if (obj) {
            std::string client_id = jstr(obj, "client_id");
            std::string frame     = jstr(obj, "frame");   // base64 JPEG
            if (!client_id.empty() && !frame.empty())
                cm.update_frame(client_id, frame);
        }
        // Minimal ACK to keep round-trip overhead low
        resp->set_msg_type(MSG_ACK);
        resp->set_seq_no(seq);
        resp->set_payload("{\"ok\":true}");
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 3: Client sends result for file push acceptance
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_FILE_RESULT: {
        if (obj) {
            std::string session_id = jstr(obj, "session_id");
            std::string result     = jstr(obj, "result");
            fprintf(stdout, "[TCP] FILE_RESULT session=%s  result=%s\n",
                    session_id.c_str(), result.c_str());
            if (result == CONSENT_ACCEPT)
                sm.update_state(session_id, SessionState::ACTIVE);
            else
                sm.update_state(session_id, SessionState::DECLINED);
        }
        make_ack();
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 4: Chat message from client to operator (stored in chat log)
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_CHAT: {
        if (obj) {
            std::string client_id = jstr(obj, "client_id");
            std::string text      = jstr(obj, "text");
            if (!client_id.empty()) {
                time_t now = time(nullptr);
                char ts[32];
                strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
                char entry[1024];
                snprintf(entry, sizeof(entry),
                    "{\"from\":\"client\",\"text\":\"%s\",\"ts\":\"%s\"}",
                    json_escape(text).c_str(), ts);
                cm.append_chat(client_id, entry);
            }
        }
        make_ack();
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Scene 6: Client acknowledges a broadcast notification
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_NOTIFY_ACK: {
        if (obj) {
            std::string client_id  = jstr(obj, "client_id");
            std::string session_id = jstr(obj, "session_id");
            fprintf(stdout, "[TCP] NOTIFY_ACK  client=%s  session=%s\n",
                    client_id.c_str(), session_id.c_str());
            if (!session_id.empty())
                sm.update_state(session_id, SessionState::ENDED);
        }
        make_ack();
        break;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Session teardown initiated by the client
    // ─────────────────────────────────────────────────────────────────────────
    case MSG_SESSION_END: {
        if (obj) {
            std::string session_id = jstr(obj, "session_id");
            fprintf(stdout, "[TCP] SESSION_END  session=%s\n",
                    session_id.c_str());
            sm.end_session(session_id);
        }
        make_ack();
        break;
    }

    default:
        // Unknown or unimplemented message type — send a generic ACK.
        make_ack();
        break;
    }

    if (jv)
        json_value_destroy(jv);
}

// ─── HTTP API process() ───────────────────────────────────────────────────────
static void http_process(WFHttpTask *task)
{
    protocol::HttpRequest  *req  = task->get_req();
    protocol::HttpResponse *resp = task->get_resp();

    auto &cm = ClientManager::instance();
    auto &sm = SessionManager::instance();

    std::string method = req->get_method();
    std::string uri    = req->get_request_uri();

    // Strip query string
    auto qpos = uri.find('?');
    if (qpos != std::string::npos)
        uri = uri.substr(0, qpos);

    fprintf(stdout, "[HTTP] %s %s  from=%s\n",
            method.c_str(), uri.c_str(), peer_ip(task).c_str());

    // ── Parse request body (for POST) ────────────────────────────────────────
    std::string body_str;
    {
        const void *body_ptr;
        size_t      body_len;
        req->get_parsed_body(&body_ptr, &body_len);
        if (body_ptr && body_len)
            body_str.assign(static_cast<const char *>(body_ptr), body_len);
    }

    json_value_t  *body_jv  = body_str.empty() ? nullptr
                                                : json_value_parse(body_str.c_str());
    const json_object_t *body_obj = (body_jv &&
        json_value_type(body_jv) == JSON_VALUE_OBJECT)
        ? json_value_object(body_jv) : nullptr;

    auto bad_request = [&](const char *msg) {
        char buf[256];
        snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", msg);
        http_reply(resp, "400", buf);
    };
    auto not_found = [&]() {
        http_reply(resp, "404", "{\"error\":\"not found\"}");
    };

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/clients
    // ─────────────────────────────────────────────────────────────────────────
    if (method == "GET" && uri == "/api/clients") {
        auto clients = cm.list_clients();
        std::string out = "[";
        for (size_t i = 0; i < clients.size(); ++i) {
            if (i > 0) out += ",";
            out += client_to_json(*clients[i]);
        }
        out += "]";
        http_reply(resp, "200", out);
    }

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/clients/{id}
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "GET" && uri.substr(0, 13) == "/api/clients/"
             && uri.find('/', 13) == std::string::npos)
    {
        std::string cid = uri.substr(13);
        auto info = cm.get_by_id(cid);
        if (!info) { not_found(); }
        else        { http_reply(resp, "200", client_to_json(*info)); }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/clients/{id}/desktop — Scene 2: request remote desktop
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" &&
             uri.size() > 20 && uri.substr(uri.size() - 8) == "/desktop")
    {
        std::string cid = uri.substr(13, uri.size() - 13 - 8);
        std::string op  = body_obj ? jstr(body_obj, "operator") : "operator";

        auto info = cm.get_by_id(cid);
        if (!info || !info->online) { bad_request("client offline"); goto done; }

        {
            std::string sid = sm.create_session(cid, SessionType::DESKTOP, op);
            char cmd[512];
            snprintf(cmd, sizeof(cmd),
                "{\"type\":\"desktop_request\",\"session_id\":\"%s\","
                "\"operator\":\"%s\"}",
                json_escape(sid).c_str(), json_escape(op).c_str());
            cm.enqueue_command(cid, cmd);

            char out[256];
            snprintf(out, sizeof(out),
                "{\"session_id\":\"%s\",\"state\":\"pending\"}",
                json_escape(sid).c_str());
            http_reply(resp, "202", out);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/clients/{id}/control — Scene 3: request remote control
    // (only allowed when an ACTIVE desktop session already exists)
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" &&
             uri.size() > 20 && uri.substr(uri.size() - 8) == "/control")
    {
        std::string cid = uri.substr(13, uri.size() - 13 - 8);
        std::string op  = body_obj ? jstr(body_obj, "operator") : "operator";

        auto info = cm.get_by_id(cid);
        if (!info || !info->online) { bad_request("client offline"); goto done; }

        if (sm.get_active_desktop_session(cid).empty()) {
            bad_request("no active desktop session for this client");
            goto done;
        }

        {
            std::string sid = sm.create_session(cid, SessionType::CONTROL, op);
            char cmd[512];
            snprintf(cmd, sizeof(cmd),
                "{\"type\":\"control_request\",\"session_id\":\"%s\","
                "\"operator\":\"%s\"}",
                json_escape(sid).c_str(), json_escape(op).c_str());
            cm.enqueue_command(cid, cmd);

            char out[256];
            snprintf(out, sizeof(out),
                "{\"session_id\":\"%s\",\"state\":\"pending\"}",
                json_escape(sid).c_str());
            http_reply(resp, "202", out);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/clients/{id}/control/event — Scene 3: inject an input event
    // Body: {"session_id":"...","event_type":"mouse_move","x":100,"y":200}
    //   or  {"session_id":"...","event_type":"key_press","key":"a"}
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" &&
             uri.size() > 26 && uri.substr(uri.size() - 14) == "/control/event")
    {
        std::string cid = uri.substr(13, uri.size() - 13 - 14);
        if (!body_obj) { bad_request("missing JSON body"); goto done; }

        {
            std::string cmd = "{\"type\":\"control_event\"," + body_str.substr(1);
            // body_str already starts with '{', replace leading '{' with our prefix
            cmd = "{\"type\":\"control_event\",";
            // Append original body fields
            const char *name = nullptr;
            const json_value_t *val = nullptr;
            json_object_for_each(name, val, body_obj) {
                cmd += "\"";
                cmd += json_escape(name);
                cmd += "\":";
                if (json_value_type(val) == JSON_VALUE_STRING) {
                    cmd += "\"";
                    cmd += json_escape(json_value_string(val));
                    cmd += "\"";
                } else if (json_value_type(val) == JSON_VALUE_NUMBER) {
                    char nbuf[64];
                    snprintf(nbuf, sizeof(nbuf), "%g",
                             json_value_number(val));
                    cmd += nbuf;
                } else {
                    cmd += "null";
                }
                cmd += ",";
            }
            if (cmd.back() == ',') cmd.pop_back();
            cmd += "}";

            bool ok = cm.enqueue_command(cid, cmd);
            http_reply(resp, ok ? "202" : "400",
                       ok ? "{\"ok\":true}" : "{\"error\":\"client offline\"}");
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/clients/{id}/screen — Scene 2: poll latest screen frame
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "GET" &&
             uri.size() > 20 && uri.substr(uri.size() - 7) == "/screen")
    {
        std::string cid   = uri.substr(13, uri.size() - 13 - 7);
        std::string frame = cm.get_frame(cid);
        if (frame.empty()) {
            http_reply(resp, "204", "");
        } else {
            std::string out = "{\"frame\":\"" + frame + "\"}";
            http_reply(resp, "200", out);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/clients/{id}/chat — Scene 4: send a chat message to a client
    // Body: {"operator":"Alice","text":"Hello, can I help you?"}
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" &&
             uri.size() > 18 && uri.substr(uri.size() - 5) == "/chat"
             && uri.substr(uri.size() - 13, 8) != "sessions")
    {
        std::string cid = uri.substr(13, uri.size() - 13 - 5);
        if (!body_obj) { bad_request("missing JSON body"); goto done; }

        std::string op   = jstr(body_obj, "operator");
        std::string text = jstr(body_obj, "text");

        auto info = cm.get_by_id(cid);
        if (!info) { not_found(); goto done; }

        {
            // Enqueue the message for delivery on next heartbeat.
            char cmd[1024];
            snprintf(cmd, sizeof(cmd),
                "{\"type\":\"chat\",\"from\":\"%s\",\"text\":\"%s\"}",
                json_escape(op).c_str(), json_escape(text).c_str());
            cm.enqueue_command(cid, cmd);

            // Also persist in the server-side chat log.
            time_t now = time(nullptr);
            char ts[32];
            strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
            char entry[1024];
            snprintf(entry, sizeof(entry),
                "{\"from\":\"%s\",\"text\":\"%s\",\"ts\":\"%s\"}",
                json_escape(op).c_str(), json_escape(text).c_str(), ts);
            cm.append_chat(cid, entry);

            http_reply(resp, "200", "{\"ok\":true}");
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/clients/{id}/chat — Scene 4: retrieve chat history
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "GET" &&
             uri.size() > 18 && uri.substr(uri.size() - 5) == "/chat")
    {
        std::string cid   = uri.substr(13, uri.size() - 13 - 5);
        auto entries      = cm.get_chat_log(cid);
        std::string out   = "[";
        for (size_t i = 0; i < entries.size(); ++i) {
            if (i > 0) out += ",";
            out += entries[i];
        }
        out += "]";
        http_reply(resp, "200", out);
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/clients/{id}/file — Scene 5: push a file to a client
    // Body: {"operator":"Alice","filename":"update.zip","size":102400,
    //        "data":"<base64>"}
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" &&
             uri.size() > 18 && uri.substr(uri.size() - 5) == "/file")
    {
        std::string cid = uri.substr(13, uri.size() - 13 - 5);
        if (!body_obj) { bad_request("missing JSON body"); goto done; }

        std::string op       = jstr(body_obj, "operator");
        std::string filename = jstr(body_obj, "filename");
        std::string data     = jstr(body_obj, "data");

        const json_value_t *size_v = json_object_find("size", body_obj);
        long long fsize = (size_v && json_value_type(size_v) == JSON_VALUE_NUMBER)
                          ? (long long)json_value_number(size_v) : (long long)data.size();

        auto info = cm.get_by_id(cid);
        if (!info || !info->online) { bad_request("client offline"); goto done; }

        {
            std::string sid = sm.create_session(cid, SessionType::FILE, op);
            // Send a FILE_REQUEST command; if client accepts, follow up with
            // MSG_FILE_CHUNK via the next heartbeat.
            char cmd[4 * 1024 * 1024];  // allow for base64 file data
            int cmdlen = snprintf(cmd, sizeof(cmd),
                "{\"type\":\"file_request\",\"session_id\":\"%s\","
                "\"operator\":\"%s\",\"filename\":\"%s\",\"size\":%lld,"
                "\"data\":\"%s\"}",
                json_escape(sid).c_str(),
                json_escape(op).c_str(),
                json_escape(filename).c_str(),
                fsize,
                data.c_str());
            if (cmdlen > 0)
                cm.enqueue_command(cid, std::string(cmd, cmdlen));

            char out[256];
            snprintf(out, sizeof(out),
                "{\"session_id\":\"%s\",\"state\":\"pending\"}",
                json_escape(sid).c_str());
            http_reply(resp, "202", out);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // POST /api/broadcast — Scene 6: send a notification to all online clients
    // Body: {"message":"Scheduled maintenance at 22:00","operator":"Admin"}
    // Optionally: {"client_ids":["c1","c2"]} to target specific clients.
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "POST" && uri == "/api/broadcast") {
        if (!body_obj) { bad_request("missing JSON body"); goto done; }

        std::string message = jstr(body_obj, "message");
        std::string op      = jstr(body_obj, "operator");

        // Determine target list
        std::vector<std::string> targets;
        const json_value_t *ids_v = json_object_find("client_ids", body_obj);
        if (ids_v && json_value_type(ids_v) == JSON_VALUE_ARRAY) {
            const json_array_t *arr = json_value_array(ids_v);
            const json_value_t *elem = nullptr;
            json_array_for_each(elem, arr) {
                if (json_value_type(elem) == JSON_VALUE_STRING)
                    targets.push_back(json_value_string(elem));
            }
        } else {
            // All online clients
            for (auto &c : cm.list_clients())
                if (c->online)
                    targets.push_back(c->client_id);
        }

        int sent = 0;
        for (auto &cid : targets) {
            std::string sid = sm.create_session(cid, SessionType::NOTIFY, op);
            char cmd[1024];
            snprintf(cmd, sizeof(cmd),
                "{\"type\":\"broadcast\",\"session_id\":\"%s\","
                "\"from\":\"%s\",\"message\":\"%s\"}",
                json_escape(sid).c_str(),
                json_escape(op).c_str(),
                json_escape(message).c_str());
            if (cm.enqueue_command(cid, cmd))
                ++sent;
        }

        char out[128];
        snprintf(out, sizeof(out), "{\"sent\":%d}", sent);
        http_reply(resp, "200", out);
    }

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/sessions — list all sessions
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "GET" && uri == "/api/sessions") {
        auto sessions = sm.list_sessions();
        std::string out = "[";
        for (size_t i = 0; i < sessions.size(); ++i) {
            if (i > 0) out += ",";
            out += session_to_json(*sessions[i]);
        }
        out += "]";
        http_reply(resp, "200", out);
    }

    // ─────────────────────────────────────────────────────────────────────────
    // GET /api/sessions/{id} — get one session
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "GET" &&
             uri.substr(0, 14) == "/api/sessions/"
             && uri.find('/', 14) == std::string::npos)
    {
        std::string sid  = uri.substr(14);
        auto info        = sm.get_session(sid);
        if (!info) not_found();
        else       http_reply(resp, "200", session_to_json(*info));
    }

    // ─────────────────────────────────────────────────────────────────────────
    // DELETE /api/sessions/{id} — end a session from the console
    // ─────────────────────────────────────────────────────────────────────────
    else if (method == "DELETE" &&
             uri.substr(0, 14) == "/api/sessions/")
    {
        std::string sid  = uri.substr(14);
        auto session     = sm.get_session(sid);
        if (!session) { not_found(); goto done; }

        {
            // Notify the client to stop the session on its next heartbeat.
            char cmd[256];
            snprintf(cmd, sizeof(cmd),
                "{\"type\":\"session_end\",\"session_id\":\"%s\"}",
                json_escape(sid).c_str());
            cm.enqueue_command(session->client_id, cmd);
            sm.end_session(sid);
            http_reply(resp, "200", "{\"ok\":true}");
        }
    }

    else {
        not_found();
    }

done:
    if (body_jv)
        json_value_destroy(body_jv);
}

// ─── main ─────────────────────────────────────────────────────────────────────
static WFFacilities::WaitGroup g_wait(1);

static void sig_handler(int /*signo*/) { g_wait.done(); }

int main(int argc, char *argv[])
{
    unsigned short tcp_port  = 9090;
    unsigned short http_port = 8080;

    if (argc >= 2) tcp_port  = static_cast<unsigned short>(atoi(argv[1]));
    if (argc >= 3) http_port = static_cast<unsigned short>(atoi(argv[2]));

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    // ── TCP server (client agents) ────────────────────────────────────────────
    struct WFServerParams tcp_params = SERVER_PARAMS_DEFAULT;
    tcp_params.request_size_limit = 64 * 1024 * 1024;  // 64 MB (for screen frames / files)

    WFRAServer tcp_server(&tcp_params, tcp_process);

    // ── HTTP server (operator console API) ───────────────────────────────────
    WFHttpServer http_server(http_process);

    bool tcp_ok  = (tcp_server.start(tcp_port)   == 0);
    bool http_ok = (http_server.start(http_port) == 0);

    if (!tcp_ok)  { perror("TCP server start failed");  }
    if (!http_ok) { perror("HTTP server start failed"); }

    if (!tcp_ok && !http_ok) return 1;

    fprintf(stdout,
        "Remote Assistance Server started\n"
        "  TCP  (client agents) : port %u\n"
        "  HTTP (console API)   : port %u\n"
        "Press Ctrl-C to stop.\n",
        tcp_port, http_port);

    g_wait.wait();

    fprintf(stdout, "Shutting down...\n");
    if (tcp_ok)  tcp_server.stop();
    if (http_ok) http_server.stop();

    return 0;
}
