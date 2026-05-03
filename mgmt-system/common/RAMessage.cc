#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include "RAMessage.h"

namespace ra {

// ─── encode ──────────────────────────────────────────────────────────────────
// Called by Workflow when it is ready to write this message to the socket.
// Returns the number of iovec entries used (≤ max, which is always ≥ 8192).
int RAMessage::encode(struct iovec vectors[], int /*max*/)
{
    // inner_len: the number of bytes that follow the 4-byte length field
    uint32_t inner_len = static_cast<uint32_t>(2 + 4 + payload_.size());
    uint32_t plen_n    = htonl(inner_len);
    uint16_t type_n    = htons(msg_type_);
    uint32_t seq_n     = htonl(seq_no_);

    memcpy(head_buf_,     &plen_n, 4);
    memcpy(head_buf_ + 4, &type_n, 2);
    memcpy(head_buf_ + 6, &seq_n,  4);

    vectors[0].iov_base = head_buf_;
    vectors[0].iov_len  = MSG_HEADER_SIZE;
    vectors[1].iov_base = const_cast<char *>(payload_.data());
    vectors[1].iov_len  = payload_.size();
    return 2;
}

// ─── append ──────────────────────────────────────────────────────────────────
// Called by Workflow for each chunk of data that arrives from the peer.
// Returns  1  when the message is complete,
//          0  when more data is still expected,
//         -1  on error (errno is set to EBADMSG or EMSGSIZE).
int RAMessage::append(const void *buf, size_t size)
{
    const char *p = static_cast<const char *>(buf);

    // ── Phase 1: accumulate the 10-byte header ────────────────────────────
    if (head_received_ < MSG_HEADER_SIZE) {
        size_t need = MSG_HEADER_SIZE - head_received_;
        size_t copy = (size < need) ? size : need;

        memcpy(recv_head_ + head_received_, p, copy);
        head_received_ += copy;
        p    += copy;
        size -= copy;

        if (head_received_ < MSG_HEADER_SIZE)
            return 0;  // still need more bytes

        // Decode header
        uint32_t inner_len;
        memcpy(&inner_len,  recv_head_,     4);  inner_len = ntohl(inner_len);
        memcpy(&msg_type_,  recv_head_ + 4, 2);  msg_type_ = ntohs(msg_type_);
        memcpy(&seq_no_,    recv_head_ + 6, 4);  seq_no_   = ntohl(seq_no_);

        // inner_len must hold at least type(2) + seq(4) bytes
        if (inner_len < 6) {
            errno = EBADMSG;
            return -1;
        }

        payload_expected_ = inner_len - 6;
        if (payload_expected_ > this->size_limit) {
            errno = EMSGSIZE;
            return -1;
        }

        payload_.clear();
        payload_.reserve(payload_expected_);
        payload_received_ = 0;
    }

    // ── Phase 2: accumulate the JSON payload ──────────────────────────────
    size_t left = payload_expected_ - payload_received_;
    if (size > left) {
        errno = EBADMSG;
        return -1;
    }

    payload_.append(p, size);
    payload_received_ += size;
    return (payload_received_ == payload_expected_) ? 1 : 0;
}

} // namespace ra
