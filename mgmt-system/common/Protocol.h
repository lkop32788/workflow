#pragma once

/*
 * Remote Assistance Wire Protocol
 * ─────────────────────────────────────────────────────────────────────────────
 * Every TCP message has a fixed 10-byte header followed by a JSON payload:
 *
 *   [4B payload_len (BE)] [2B msg_type (BE)] [4B seq_no (BE)] [N bytes JSON]
 *
 *   payload_len = 2 + 4 + strlen(json) = sizeof(msg_type) + sizeof(seq_no) + N
 *
 * All integer fields are big-endian (network byte order).
 * ─────────────────────────────────────────────────────────────────────────────
 */

#include <cstdint>
#include <string>

namespace ra {

// ─── Message type identifiers ─────────────────────────────────────────────────
enum MsgType : uint16_t {
    // ── Scene 1: Connection management ──────────────────────────────────────
    MSG_REGISTER        = 0x0001,  // Client→Server: register / report sysinfo
    MSG_HEARTBEAT       = 0x0002,  // Client→Server: keep-alive; server piggybacks
                                   //                pending commands in response
    MSG_ACK             = 0x0003,  // Generic acknowledgement

    // ── Scene 2: Remote Desktop ─────────────────────────────────────────────
    MSG_DESKTOP_REQUEST = 0x0010,  // Server→Client: request screen sharing
    MSG_CONSENT_RESULT  = 0x0011,  // Client→Server: user accept / decline
    MSG_SCREEN_FRAME    = 0x0012,  // Client→Server: JPEG frame (base64 in JSON)

    // ── Scene 3: Remote Control ─────────────────────────────────────────────
    MSG_CONTROL_REQUEST = 0x0013,  // Server→Client: request mouse/kbd control
    MSG_CONTROL_EVENT   = 0x0014,  // Server→Client: mouse / keyboard event

    // ── Common session lifecycle ─────────────────────────────────────────────
    MSG_SESSION_END     = 0x0015,  // Either direction: terminate a session

    // ── Scene 4: Text Chat ──────────────────────────────────────────────────
    MSG_CHAT            = 0x0020,  // Either direction: chat message

    // ── Scene 5: File Push ──────────────────────────────────────────────────
    MSG_FILE_REQUEST    = 0x0030,  // Server→Client: "please accept this file"
    MSG_FILE_CHUNK      = 0x0031,  // Server→Client: file data (base64 chunk)
    MSG_FILE_RESULT     = 0x0032,  // Client→Server: accepted / declined

    // ── Scene 6: Broadcast notification ─────────────────────────────────────
    MSG_BROADCAST       = 0x0040,  // Server→Client: show popup notification
    MSG_NOTIFY_ACK      = 0x0041,  // Client→Server: user acknowledged
};

// ─── Wire header (10 bytes, must be packed to avoid alignment padding) ─────────
#pragma pack(push, 1)
struct MsgHeader {
    uint32_t payload_len;  // big-endian: 2+4+sizeof(JSON payload)
    uint16_t msg_type;     // big-endian: one of MsgType
    uint32_t seq_no;       // big-endian: monotonic per-connection counter
};
#pragma pack(pop)

static constexpr size_t MSG_HEADER_SIZE = 10;  // == sizeof(MsgHeader)

// ─── Consent / result values used in JSON "result" fields ─────────────────────
static constexpr const char *CONSENT_ACCEPT  = "accept";
static constexpr const char *CONSENT_DECLINE = "decline";

// ─── Session types (used in SessionManager and JSON "session_type" fields) ─────
enum class SessionType {
    DESKTOP,  // Screen viewing (scene 2)
    CONTROL,  // Keyboard/mouse control (scene 3, requires DESKTOP)
    CHAT,     // Text chat (scene 4)
    FILE,     // File push (scene 5)
    NOTIFY,   // Broadcast notification (scene 6)
};

// ─── Session states ────────────────────────────────────────────────────────────
enum class SessionState {
    PENDING,   // Waiting for client consent
    ACTIVE,    // Client accepted; session is running
    DECLINED,  // Client rejected the request
    ENDED,     // Session terminated (by either side)
};

} // namespace ra
