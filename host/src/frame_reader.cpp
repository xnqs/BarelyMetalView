#include "frame_reader.hpp"

#include <bmv/seqlock.hpp>

#include <time.h>

#include <algorithm>
#include <cstring>

namespace bmv::host {

namespace {

int64_t monotonic_ns() noexcept {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * INT64_C(1000000000) + ts.tv_nsec;
}

void sleep_ns(int64_t ns) noexcept {
    if (ns <= 0) {
        return;
    }
    struct timespec ts{};
    ts.tv_sec  = static_cast<time_t>(ns / INT64_C(1000000000));
    ts.tv_nsec = static_cast<long>(ns % INT64_C(1000000000));
    clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, nullptr);
}

} /* namespace */

void FrameReader::reset() noexcept {
    last_frame_seq_   = 0;
    last_cursor_seq_  = 0;
    last_shape_seq_   = 0;
    last_frame_ns_    = 0;
    last_activity_ns_ = 0;
}

PollStatus FrameReader::poll(const RamScanner &scanner,
                             FrameOutput &frame_out,
                             CursorOutput &cursor_out) {
    frame_out.updated        = false;
    cursor_out.updated       = false;
    cursor_out.shape_updated = false;

    if (!scanner.has_session() || !scanner.is_session_alive()) {
        reset();
        return PollStatus::SessionLost;
    }

    const auto chunks   = scanner.chunks();
    const bool is_4k    = scanner.is_4k();
    const uint64_t sid  = scanner.session_id();
    const uint8_t *c0   = chunks[0];
    const auto *ctrl_ro = bmv::control_block_ro(c0);

    /* 1. Independent hardware cursor plane check (odd/even seqlock prevents metadata tearing) */
    const uint64_t cseq1 = bmv::atomic_load_acquire(&ctrl_ro->cursor_seq);
    if (cseq1 != last_cursor_seq_ && cseq1 > 0u && (cseq1 & 1u) == 0u) {
        const auto cur_snap = bmv::snapshot_pod(&ctrl_ro->cursor);
        bmv::memory_fence_acquire();
        const uint64_t cseq2 = bmv::atomic_load_acquire(&ctrl_ro->cursor_seq);

        if (cseq2 == cseq1 && bmv::validate_cursor_state(cur_snap)) {
            bool shape_ok = true;
            bool shape_changed = false;

            if (cur_snap.shape_type != BMV_CURSOR_NONE &&
                cur_snap.shape_seq != last_shape_seq_ &&
                cur_snap.shape_bytes > 0u) {
                cursor_out.shape_raw.resize(cur_snap.shape_bytes);
                if (!bmv::cursor_read(chunks, is_4k, sid, cur_snap.shape_seq,
                                      cursor_out.shape_raw.data(), cur_snap.shape_bytes)) {
                    reset();
                    return PollStatus::SessionLost;
                }
                bmv::memory_fence_acquire();

                /* Confirm the guest did not double-lap our cursor shape buffer mid-copy */
                const auto cur_after = bmv::snapshot_pod(&ctrl_ro->cursor);
                if (cur_after.shape_seq - cur_snap.shape_seq >= 2u) {
                    shape_ok = false;
                } else {
                    shape_changed = true;
                }
            }

            if (shape_ok) {
                cursor_out.state         = cur_snap;
                cursor_out.updated       = true;
                cursor_out.shape_updated = shape_changed;
                last_cursor_seq_         = cseq1;
                last_activity_ns_        = monotonic_ns();
                if (shape_changed) {
                    last_shape_seq_ = cur_snap.shape_seq;
                }
            }
        }
    }

    /* 2. Frame ring buffer seqlock read */
    const uint32_t slot_count = scanner.slot_count();
    const uint32_t slot_bytes = scanner.slot_bytes();
    const bool is_encoded     = (bmv_format_is_encoded(static_cast<uint32_t>(scanner.format())) != 0);
    const uint64_t latest_seq = bmv::atomic_load_acquire(&ctrl_ro->frame_seq);
    if (latest_seq > last_frame_seq_ && latest_seq > 0u) {
        /*
         * For raw frames (BGRA/NV12), jump directly to latest_seq for minimum latency.
         * For encoded video (H.264/HEVC):
         *  - Consume IN-ORDER (last_frame_seq_ + 1) whenever still buffered in the ring
         *    ((latest_seq - last_frame_seq_) <= slot_count - 1) so 3-frame bursts in a 4-slot
         *    ring never trigger needless P-frame skips / IDR stalls.
         *  - On initial attach (last_frame_seq_ == 0), inspect buffered slots newest->oldest
         *    so an already-buffered IDR is picked up immediately.
         */
        uint64_t target_seq = latest_seq;
        if (is_encoded) {
            if (last_frame_seq_ > 0u &&
                (latest_seq - last_frame_seq_) <= (slot_count - 1u)) {
                target_seq = last_frame_seq_ + 1u;
            } else {
                const uint32_t max_back = (slot_count > 1u) ? (slot_count - 1u) : 0u;
                for (uint32_t back = 0; back < max_back && latest_seq > back; ++back) {
                    const uint64_t cand_seq = latest_seq - back;
                    if (cand_seq <= last_frame_seq_) {
                        break;
                    }
                    const uint32_t cidx  = static_cast<uint32_t>(cand_seq % slot_count);
                    const auto     csnap = bmv::snapshot_pod(&ctrl_ro->slots[cidx]);
                    if (csnap.seq == cand_seq &&
                        (csnap.flags & BMV_SLOT_FLAG_KEYFRAME) != 0u) {
                        target_seq = cand_seq;
                        break;
                    }
                }
            }
        }

        const uint32_t slot_idx = static_cast<uint32_t>(target_seq % slot_count);
        const auto slot_snap    = bmv::snapshot_pod(&ctrl_ro->slots[slot_idx]);

        if (slot_snap.seq == target_seq && bmv::validate_slot_desc(slot_snap, slot_bytes)) {
            const bool inline_c0 = (slot_snap.flags & BMV_SLOT_FLAG_INLINE_CHUNK0) != 0u;
            const uint64_t voff  = static_cast<uint64_t>(slot_idx) * slot_bytes;

            if (frame_out.pixels.size() < slot_snap.payload_bytes) {
                frame_out.pixels.resize(slot_snap.payload_bytes);
            }

            if (!bmv::ring_read(chunks, inline_c0, voff,
                                frame_out.pixels.data(), slot_snap.payload_bytes,
                                is_4k, sid)) {
                /* 4 KiB page migrated or session torn down -> trigger fast re-scan */
                reset();
                return PollStatus::SessionLost;
            }

            bmv::memory_fence_acquire();
            const uint64_t s2 = bmv::atomic_load_acquire(&ctrl_ro->frame_seq);
            if (s2 >= target_seq && (s2 - target_seq) < (slot_count - 1u)) {
                frame_out.desc    = slot_snap;
                frame_out.updated = true;
                last_frame_seq_   = target_seq;
                frames_received_ += 1u;
                last_frame_ns_    = monotonic_ns();
                last_activity_ns_ = last_frame_ns_;
            } else {
                /* Guest lapped this slot mid-read; retry on next poll */
                torn_retries_ += 1u;
            }
        }
    }

    return (frame_out.updated || cursor_out.updated) ? PollStatus::Updated : PollStatus::NoChange;
}

void FrameReader::sleep_until_next_poll(const RamScanner &scanner, bool got_activity) const noexcept {
    if (got_activity) {
        return;
    }
    const uint32_t refresh_mhz = scanner.refresh_mhz() != 0u ? scanner.refresh_mhz() : 60000u;
    const int64_t period_ns    = INT64_C(1000000000000) / static_cast<int64_t>(refresh_mhz);
    const int64_t now          = monotonic_ns();

    /*
     * Active window (within 150 ms of cursor/frame activity): 200 us poll ceiling
     * for < 1 ms cursor latency; relaxes to 500 us when idle (<1% housekeeping CPU).
     */
    const bool recently_active = (last_activity_ns_ > 0) &&
                                 ((now - last_activity_ns_) < INT64_C(150000000));
    int64_t wait_ns = recently_active ? INT64_C(200000) : INT64_C(500000);

    if (last_frame_ns_ > 0) {
        const int64_t elapsed      = now - last_frame_ns_;
        const int64_t until_vblank = period_ns - elapsed;
        if (until_vblank > 0 && until_vblank <= INT64_C(250000)) {
            wait_ns = std::min<int64_t>(wait_ns, INT64_C(100000));
        }
    }
    sleep_ns(std::clamp<int64_t>(wait_ns, INT64_C(50000), INT64_C(500000)));
}

} /* namespace bmv::host */
