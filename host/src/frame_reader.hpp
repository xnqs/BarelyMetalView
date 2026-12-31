#pragma once

#include "ram_scanner.hpp"

#include <bmv/protocol.h>

#include <cstdint>
#include <vector>

namespace bmv::host {

enum class PollStatus {
    NoChange,
    Updated,
    SessionLost
};

struct FrameOutput {
    bool                 updated = false;
    bmv_slot_desc_t      desc{};
    std::vector<uint8_t> pixels;
};

struct CursorOutput {
    bool                 updated       = false;
    bool                 shape_updated = false;
    bmv_cursor_state_t   state{};
    std::vector<uint8_t> shape_raw;
};

/*
 * Lock-free PROT_READ consumer for both the video ring buffer and the independent
 * hardware cursor plane. Performs strict copy-then-validate and seqlock wrap checks.
 */
class FrameReader {
public:
    FrameReader() = default;

    void reset() noexcept;

    PollStatus poll(const RamScanner &scanner,
                    FrameOutput &frame_out,
                    CursorOutput &cursor_out);

    uint64_t frames_received() const noexcept { return frames_received_; }
    uint64_t torn_retries() const noexcept { return torn_retries_; }

    /* Adaptive sleep synced to guest refresh rate without causing VM-exits. */
    void sleep_until_next_poll(const RamScanner &scanner, bool got_activity) const noexcept;

private:
    uint64_t last_frame_seq_    = 0;
    uint64_t last_cursor_seq_   = 0;
    uint64_t last_shape_seq_    = 0;
    uint64_t frames_received_   = 0;
    uint64_t torn_retries_      = 0;
    int64_t  last_frame_ns_     = 0;
    int64_t  last_activity_ns_  = 0;
};

} /* namespace bmv::host */
