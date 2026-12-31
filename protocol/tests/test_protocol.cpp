#include <bmv/protocol.h>
#include <bmv/seqlock.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define BMV_CHECK(cond)                                                          \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "CHECK FAILED (%s:%d): %s\n",                   \
                         __FILE__, __LINE__, #cond);                             \
            std::abort();                                                        \
        }                                                                        \
    } while (0)

namespace {

void test_chunk_header_invariant() {
    bmv_chunk_header_t hdr{};
    const uint64_t session = UINT64_C(0xA1B2C3D4E5F60718);
    const uint64_t nonce   = UINT64_C(0x13579BDF2468ACE0);

    bmv_fill_chunk_header(&hdr, session, nonce, 0u, 7u, BMV_ROLE_CONTROL);
    BMV_CHECK(bmv_verify_chunk_header(&hdr) == 1);

    /* Zeroed header must fail */
    bmv_chunk_header_t zero{};
    BMV_CHECK(bmv_verify_chunk_header(&zero) == 0);

    /* Corrupted signature must fail */
    bmv_chunk_header_t bad = hdr;
    bad.sig2 ^= 1u;
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 0);

    /* Corrupted metadata caught by header_crc */
    bad = hdr;
    bad.total_chunks = 8u;
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 0);

    /* Wrong role for chunk 0 or chunk > 0 must fail */
    bmv_fill_chunk_header(&bad, session, nonce, 0u, 7u, BMV_ROLE_DATA);
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 0);

    bmv_fill_chunk_header(&bad, session, nonce, 1u, 7u, BMV_ROLE_CONTROL);
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 0);

    /* Valid data chunk */
    bmv_fill_chunk_header(&bad, session, nonce ^ UINT64_C(0x55AA), 6u, 7u, BMV_ROLE_DATA);
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 1);

    /* Out-of-range chunk_index must fail */
    bmv_fill_chunk_header(&bad, session, nonce, 7u, 7u, BMV_ROLE_DATA);
    BMV_CHECK(bmv_verify_chunk_header(&bad) == 0);

    /* Fuzz random non-matching headers: expect 0 false positives */
    uint64_t rng = UINT64_C(0xCAFEBABE12345678);
    for (int i = 0; i < 10000; ++i) {
        bmv_chunk_header_t fuzz{};
        uint64_t *words = reinterpret_cast<uint64_t *>(&fuzz);
        for (size_t w = 0; w < sizeof(fuzz) / sizeof(uint64_t); ++w) {
            rng = bmv_mix64(rng + static_cast<uint64_t>(w) + 1u);
            words[w] = rng;
        }
        BMV_CHECK(bmv_verify_chunk_header(&fuzz) == 0);
    }

    std::puts("[PASS] test_chunk_header_invariant");
}

void test_ring_scatter_gather_across_2mib_boundaries() {
    /* Simulate 1080p NV12 quad-buffered: 3,110,400 bytes/slot * 4 slots -> 6 data chunks + 1 control */
    constexpr uint32_t kWidth     = 1920u;
    constexpr uint32_t kHeight    = 1080u;
    constexpr uint32_t kSlotBytes = kWidth * kHeight * 3u / 2u; /* 3,110,400 B */
    constexpr uint32_t kSlots     = 4u;

    const uint32_t data_chunks = bmv_calc_data_chunks_needed(kSlotBytes, kSlots);
    BMV_CHECK(data_chunks == 6u);
    const uint32_t total_chunks = 1u + data_chunks; /* 7 chunks = 14 MiB */

    /* Allocate each 2 MiB chunk independently (simulating scattered MEM_LARGE_PAGES) */
    std::vector<std::vector<uint8_t>> backing(total_chunks);
    std::vector<uint8_t *> rw_ptrs(total_chunks);
    std::vector<const uint8_t *> ro_ptrs(total_chunks);
    for (uint32_t i = 0; i < total_chunks; ++i) {
        backing[i].resize(BMV_CHUNK_SIZE, 0u);
        rw_ptrs[i] = backing[i].data();
        ro_ptrs[i] = backing[i].data();
    }

    /* Write deterministic pattern into every slot (crossing multiple 2 MiB boundaries) */
    std::vector<uint8_t> src(kSlotBytes);
    std::vector<uint8_t> dst(kSlotBytes);
    for (uint32_t s = 0; s < kSlots; ++s) {
        for (size_t i = 0; i < kSlotBytes; ++i) {
            src[i] = static_cast<uint8_t>((i * 31u + s * 17u + 3u) & 0xFFu);
        }
        const uint64_t offset = static_cast<uint64_t>(s) * kSlotBytes;
        BMV_CHECK(bmv::ring_write(rw_ptrs, false, offset, src.data(), src.size()));

        std::fill(dst.begin(), dst.end(), 0u);
        BMV_CHECK(bmv::ring_read(ro_ptrs, false, offset, dst.data(), dst.size()));
        BMV_CHECK(std::memcmp(src.data(), dst.data(), kSlotBytes) == 0);
    }

    /* Verify out-of-bounds read/write is rejected cleanly */
    const uint64_t capacity = static_cast<uint64_t>(data_chunks) * BMV_CHUNK_PAYLOAD_SIZE;
    BMV_CHECK(!bmv::ring_write(rw_ptrs, false, capacity - 16u, src.data(), 32u));
    BMV_CHECK(!bmv::ring_read(ro_ptrs, false, capacity - 16u, dst.data(), 32u));
    BMV_CHECK(!bmv::ring_read(ro_ptrs, false, UINT64_MAX - 8u, dst.data(), 16u));

    /* Verify Phase 2 inline Chunk 0 ring bounds */
    std::vector<uint8_t> encoded(256u * 1024u, 0xA5u);
    std::vector<uint8_t> encoded_out(encoded.size(), 0u);
    BMV_CHECK(bmv::ring_write(rw_ptrs, true, 0u, encoded.data(), encoded.size()));
    BMV_CHECK(bmv::ring_read(ro_ptrs, true, 0u, encoded_out.data(), encoded_out.size()));
    BMV_CHECK(std::memcmp(encoded.data(), encoded_out.data(), encoded.size()) == 0);
    BMV_CHECK(!bmv::ring_write(rw_ptrs, true, BMV_INLINE_RING_SIZE - 8u, encoded.data(), 16u));

    std::puts("[PASS] test_ring_scatter_gather_across_2mib_boundaries");
}

void test_seqlock_and_validation() {
    std::vector<uint8_t> chunk0(BMV_CHUNK_SIZE, 0u);
    auto *ctrl_rw       = bmv::control_block_rw(chunk0.data());
    const auto *ctrl_ro = bmv::control_block_ro(chunk0.data());

    ctrl_rw->width       = 1920u;
    ctrl_rw->height      = 1080u;
    ctrl_rw->refresh_mhz = 120000u;
    ctrl_rw->format      = BMV_FMT_RAW_NV12;
    ctrl_rw->slot_count  = 4u;
    ctrl_rw->slot_bytes  = 1920u * 1080u * 3u / 2u;

    const auto snap = bmv::snapshot_pod(ctrl_ro);
    BMV_CHECK(bmv::validate_control_geometry(snap, 7u));
    BMV_CHECK(!bmv::validate_control_geometry(snap, 2u)); /* too few chunks */

    /* Valid NV12 slot */
    bmv_slot_desc_t slot{};
    slot.seq              = 1u;
    slot.width            = 1920u;
    slot.height           = 1080u;
    slot.stride_y         = 1920u;
    slot.stride_uv        = 1920u;
    slot.uv_offset        = 1920u * 1080u;
    slot.payload_bytes    = 1920u * 1080u * 3u / 2u;
    slot.format           = BMV_FMT_RAW_NV12;
    slot.flags            = BMV_SLOT_FLAG_FULL_FRAME;
    slot.dirty_rect_count = 1u;
    slot.dirty_rects[0]   = {0u, 0u, 1920u, 1080u};
    BMV_CHECK(bmv::validate_slot_desc(slot, snap.slot_bytes));

    /* Malformed dirty rect (out of bounds / inverted) must fail */
    auto bad_slot = slot;
    bad_slot.dirty_rects[0] = {100u, 100u, 50u, 200u};
    BMV_CHECK(!bmv::validate_slot_desc(bad_slot, snap.slot_bytes));

    bad_slot = slot;
    bad_slot.dirty_rect_count = BMV_MAX_DIRTY_RECTS + 1u;
    BMV_CHECK(!bmv::validate_slot_desc(bad_slot, snap.slot_bytes));

    /* Malformed NV12 odd height or overlapping UV offset must fail */
    bad_slot = slot;
    bad_slot.uv_offset = 100u;
    BMV_CHECK(!bmv::validate_slot_desc(bad_slot, snap.slot_bytes));

    bad_slot = slot;
    bad_slot.payload_bytes = snap.slot_bytes + 4u;
    BMV_CHECK(!bmv::validate_slot_desc(bad_slot, snap.slot_bytes));

    /* Publish sequence and verify release/acquire */
    ctrl_rw->slots[1] = slot;
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl_rw->frame_seq, 1u);
    BMV_CHECK(bmv::atomic_load_acquire(&ctrl_ro->frame_seq) == 1u);

    /* Cursor validation: COLOR, MONOCHROME (h = 2*display_h), MASKED_COLOR */
    bmv_cursor_state_t cur{};
    cur.shape_seq   = 1u;
    cur.x           = 500;
    cur.y           = 300;
    cur.visible     = 1u;
    cur.shape_type  = BMV_CURSOR_COLOR;
    cur.shape_w     = 32u;
    cur.shape_h     = 32u;
    cur.shape_pitch = 32u * 4u;
    cur.shape_bytes = 32u * 32u * 4u;
    BMV_CHECK(bmv::validate_cursor_state(cur));

    /* Double-buffered cursor pointer alternation */
    BMV_CHECK(bmv::cursor_buffer_ro(chunk0.data(), 0u) == chunk0.data() + BMV_CURSOR_BUF0_OFFSET);
    BMV_CHECK(bmv::cursor_buffer_ro(chunk0.data(), 1u) == chunk0.data() + BMV_CURSOR_BUF1_OFFSET);

    /* Monochrome cursor with odd raw height must fail */
    cur.shape_type  = BMV_CURSOR_MONOCHROME;
    cur.shape_w     = 32u;
    cur.shape_h     = 64u;
    cur.shape_pitch = 4u;
    cur.shape_bytes = 4u * 64u;
    BMV_CHECK(bmv::validate_cursor_state(cur));

    cur.shape_h = 63u;
    BMV_CHECK(!bmv::validate_cursor_state(cur));

    /* Oversized cursor buffer must fail */
    cur.shape_type  = BMV_CURSOR_COLOR;
    cur.shape_h     = 32u;
    cur.shape_bytes = BMV_MAX_CURSOR_BYTES + 1u;
    BMV_CHECK(!bmv::validate_cursor_state(cur));

    std::puts("[PASS] test_seqlock_and_validation");
}

} /* namespace */

int main() {
    test_chunk_header_invariant();
    test_ring_scatter_gather_across_2mib_boundaries();
    test_seqlock_and_validation();
    std::puts("All BarelyMetalView protocol tests passed.");
    return 0;
}
