#pragma once

/*
 * RAMessage — custom ProtocolMessage for the remote-assistance wire format.
 *
 * Implements Workflow's two-method interface:
 *   encode()  — serialise outgoing message into iovec array
 *   append()  — deserialise incoming bytes incrementally
 */

#include <string>
#include "workflow/ProtocolMessage.h"
#include "Protocol.h"

namespace ra {

class RAMessage : public protocol::ProtocolMessage {
private:
    // ── ProtocolMessage virtual interface ───────────────────────────────────
    int encode(struct iovec vectors[], int max) override;
    int append(const void *buf, size_t size) override;

public:
    // ── Field accessors ──────────────────────────────────────────────────────
    uint16_t           get_msg_type()  const { return msg_type_;  }
    uint32_t           get_seq_no()    const { return seq_no_;    }
    const std::string& get_payload()   const { return payload_;   }

    void set_msg_type(uint16_t t)           { msg_type_ = t; }
    void set_seq_no(uint32_t s)             { seq_no_   = s; }
    void set_payload(const std::string& p)  { payload_  = p; }
    void set_payload(std::string&& p)       { payload_  = std::move(p); }

    // ── Rule of five ────────────────────────────────────────────────────────
    RAMessage() = default;
    RAMessage(const RAMessage&) = delete;
    RAMessage& operator=(const RAMessage&) = delete;
    RAMessage(RAMessage&&) = default;
    RAMessage& operator=(RAMessage&&) = default;
    ~RAMessage() = default;

private:
    // Scratch buffer reused every encode() call
    char     head_buf_[MSG_HEADER_SIZE]{};

    // Receive-side state machine
    char     recv_head_[MSG_HEADER_SIZE]{};
    size_t   head_received_    = 0;

    // Decoded fields (populated once header is complete)
    uint16_t msg_type_         = 0;
    uint32_t seq_no_           = 0;
    std::string payload_;
    size_t   payload_received_ = 0;
    size_t   payload_expected_ = 0;
};

using RARequest  = RAMessage;
using RAResponse = RAMessage;

} // namespace ra
