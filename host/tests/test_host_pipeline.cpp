#include "frame_reader.hpp"
#include "ram_scanner.hpp"

#include <bmv/protocol.h>
#include <bmv/seqlock.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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

/*
 * Simulates a 32 MiB QEMU shared guest RAM backing file with scattered 2 MiB
 * chunks (out-of-order GPAs, just like Windows MEM_LARGE_PAGES) and verifies
 * the Linux host RamScanner (PROT_READ) + FrameReader end-to-end under ASan/UBSan.
 */
void test_end_to_end_memfile_scanner_and_reader() {
    char path[] = "/tmp/bmv_test_ram_XXXXXX";
    const int fd = mkstemp(path);
    BMV_CHECK(fd >= 0);

    constexpr size_t kRamBytes = 32u * 1024u * 1024u; /* 16 x 2 MiB pages */
    BMV_CHECK(ftruncate(fd, static_cast<off_t>(kRamBytes)) == 0);

    /* Producer RW mapping (simulating guest RAM inside QEMU) */
    uint8_t *ram_rw = static_cast<uint8_t *>(
        mmap(nullptr, kRamBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    BMV_CHECK(ram_rw != MAP_FAILED);

    /* 1080p NV12 quad-buffered = 7 chunks (1 control + 6 data) placed at non-contiguous 2 MiB offsets */
    constexpr uint32_t kW         = 1920u;
    constexpr uint32_t kH         = 1080u;
    constexpr uint32_t kSlotBytes = kW * kH * 3u / 2u;
    constexpr uint32_t kSlots     = 4u;
    constexpr uint32_t kTotal     = 7u;
    const size_t scattered_page_idx[kTotal] = {11, 2, 14, 5, 0, 9, 7};

    std::vector<uint8_t *> guest_chunks(kTotal);
    for (uint32_t i = 0; i < kTotal; ++i) {
        guest_chunks[i] = ram_rw + scattered_page_idx[i] * BMV_CHUNK_SIZE;
    }

    const uint64_t sid = UINT64_C(0x778899AABBCCDDEE);
    auto *ctrl         = bmv::control_block_rw(guest_chunks[0]);
    ctrl->width        = kW;
    ctrl->height       = kH;
    ctrl->refresh_mhz  = 120000u;
    ctrl->format       = BMV_FMT_RAW_NV12;
    ctrl->slot_count   = kSlots;
    ctrl->slot_bytes   = kSlotBytes;

    for (uint32_t i = 1; i < kTotal; ++i) {
        auto *hdr = reinterpret_cast<bmv_chunk_header_t *>(guest_chunks[i]);
        bmv_fill_chunk_header(hdr, sid, bmv_mix64(sid + i), i, kTotal, BMV_ROLE_DATA);
    }
    bmv::memory_fence_release();
    bmv_fill_chunk_header(reinterpret_cast<bmv_chunk_header_t *>(guest_chunks[0]),
                          sid, bmv_mix64(sid), 0u, kTotal, BMV_ROLE_CONTROL);
    bmv::memory_fence_release();

    /* Host PROT_READ scanner opens and discovers scattered chunks */
    bmv::host::RamScanner scanner;
    BMV_CHECK(scanner.open_file(path));
    BMV_CHECK(scanner.scan_session());
    BMV_CHECK(scanner.session_id() == sid);
    BMV_CHECK(scanner.width() == kW && scanner.height() == kH);
    BMV_CHECK(scanner.chunks().size() == kTotal);

    /* Guest publishes frame #1 + COLOR cursor #1 */
    std::vector<uint8_t> frame_src(kSlotBytes);
    for (size_t i = 0; i < frame_src.size(); ++i) {
        frame_src[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xFFu);
    }
    BMV_CHECK(bmv::ring_write(guest_chunks, false, kSlotBytes * 1u, frame_src.data(), frame_src.size()));

    bmv_slot_desc_t slot{};
    slot.seq           = 1u;
    slot.width         = kW;
    slot.height        = kH;
    slot.stride_y      = kW;
    slot.stride_uv     = kW;
    slot.uv_offset     = kW * kH;
    slot.payload_bytes = kSlotBytes;
    slot.format        = BMV_FMT_RAW_NV12;
    slot.flags         = BMV_SLOT_FLAG_FULL_FRAME;
    ctrl->slots[1]     = slot;
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->frame_seq, 1u);

    std::vector<uint8_t> cur_src(32u * 32u * 4u, 0xCCu);
    std::memcpy(bmv::cursor_buffer_rw(guest_chunks[0], 1u), cur_src.data(), cur_src.size());
    ctrl->cursor.shape_seq   = 1u;
    ctrl->cursor.x           = 640;
    ctrl->cursor.y           = 360;
    ctrl->cursor.visible     = 1u;
    ctrl->cursor.shape_type  = BMV_CURSOR_COLOR;
    ctrl->cursor.shape_w     = 32u;
    ctrl->cursor.shape_h     = 32u;
    ctrl->cursor.shape_pitch = 32u * 4u;
    ctrl->cursor.shape_bytes = static_cast<uint32_t>(cur_src.size());
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->cursor_seq, 2u); /* even = stable seqlock */

    /* Host polls and verifies byte-for-byte identity */
    bmv::host::FrameReader  reader;
    bmv::host::FrameOutput  frame_out{};
    bmv::host::CursorOutput cur_out{};

    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::Updated);
    BMV_CHECK(frame_out.updated);
    BMV_CHECK(frame_out.desc.seq == 1u);
    BMV_CHECK(std::memcmp(frame_out.pixels.data(), frame_src.data(), kSlotBytes) == 0);
    BMV_CHECK(cur_out.updated && cur_out.shape_updated);
    BMV_CHECK(cur_out.state.x == 640 && cur_out.state.y == 360);
    BMV_CHECK(std::memcmp(cur_out.shape_raw.data(), cur_src.data(), cur_src.size()) == 0);

    /* Odd cursor_seq (writer mid-update) must be safely skipped without tearing */
    bmv::atomic_store_release(&ctrl->cursor_seq, 3u);
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::NoChange);
    bmv::atomic_store_release(&ctrl->cursor_seq, 4u);
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::Updated);
    BMV_CHECK(cur_out.updated && !cur_out.shape_updated);

    /* Subsequent poll with no changes returns NoChange */
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::NoChange);

    /* Guest shuts down (zeroes Chunk 0 header) -> Host detects SessionLost */
    std::memset(guest_chunks[0], 0, sizeof(bmv_chunk_header_t));
    bmv::memory_fence_release();
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::SessionLost);

    scanner.close();
    munmap(ram_rw, kRamBytes);
    ::close(fd);
    unlink(path);

    std::puts("[PASS] test_end_to_end_memfile_scanner_and_reader");
}

void test_end_to_end_4k_scattered_and_migration() {
    char path[] = "/tmp/bmv_test_4k_XXXXXX";
    const int fd = mkstemp(path);
    BMV_CHECK(fd >= 0);

    constexpr size_t kRamBytes = 8u * 1024u * 1024u; /* 2048 x 4 KiB pages */
    BMV_CHECK(ftruncate(fd, static_cast<off_t>(kRamBytes)) == 0);

    uint8_t *ram_rw = static_cast<uint8_t *>(
        mmap(nullptr, kRamBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    BMV_CHECK(ram_rw != MAP_FAILED);

    /* 640x360 NV12, 3 slots = 345,600 B/slot -> 1,036,800 B -> 258 data pages + 133 ctrl/cursor = 391 pages */
    constexpr uint32_t kW         = 640u;
    constexpr uint32_t kH         = 360u;
    constexpr uint32_t kSlotBytes = kW * kH * 3u / 2u;
    constexpr uint32_t kSlots     = 3u;
    const uint32_t data_chunks    = bmv_calc_data_chunks_needed_4k(kSlotBytes, kSlots);
    const uint32_t total_chunks   = BMV_4K_FIRST_DATA_CHUNK + data_chunks;

    /* Scatter 4 KiB pages out-of-order across the 8 MiB backing file */
    std::vector<uint8_t *> guest_chunks(total_chunks);
    for (uint32_t i = 0; i < total_chunks; ++i) {
        const size_t phys_page = ((static_cast<size_t>(i) * 37u + 19u) % 2048u);
        guest_chunks[i] = ram_rw + phys_page * BMV_PAGE4K_SIZE;
    }

    const uint64_t sid = UINT64_C(0x1122334455667788);
    auto *ctrl         = bmv::control_block_rw(guest_chunks[0]);
    ctrl->width        = kW;
    ctrl->height       = kH;
    ctrl->refresh_mhz  = 120000u;
    ctrl->format       = BMV_FMT_RAW_NV12;
    ctrl->slot_count   = kSlots;
    ctrl->slot_bytes   = kSlotBytes;

    for (uint32_t i = 1; i < total_chunks; ++i) {
        auto *hdr = reinterpret_cast<bmv_chunk_header_t *>(guest_chunks[i]);
        bmv_fill_chunk_header(hdr, sid, bmv_mix64(sid + i), i, total_chunks, BMV_ROLE_DATA_4K);
    }
    bmv::memory_fence_release();
    bmv_fill_chunk_header(reinterpret_cast<bmv_chunk_header_t *>(guest_chunks[0]),
                          sid, bmv_mix64(sid), 0u, total_chunks, BMV_ROLE_CONTROL_4K);
    bmv::memory_fence_release();

    bmv::host::RamScanner scanner;
    BMV_CHECK(scanner.open_file(path));
    BMV_CHECK(scanner.scan_session());
    BMV_CHECK(scanner.is_4k());
    BMV_CHECK(scanner.session_id() == sid);
    BMV_CHECK(scanner.chunks().size() == total_chunks);

    /* Publish frame #1 + 64x64 COLOR cursor across 4 KiB cursor chunks */
    std::vector<uint8_t> frame_src(kSlotBytes);
    for (size_t i = 0; i < frame_src.size(); ++i) {
        frame_src[i] = static_cast<uint8_t>((i * 29u + 5u) & 0xFFu);
    }
    BMV_CHECK(bmv::ring_write(guest_chunks, false, kSlotBytes * 1u, frame_src.data(), frame_src.size(), true));

    bmv_slot_desc_t slot{};
    slot.seq           = 1u;
    slot.width         = kW;
    slot.height        = kH;
    slot.stride_y      = kW;
    slot.stride_uv     = kW;
    slot.uv_offset     = kW * kH;
    slot.payload_bytes = kSlotBytes;
    slot.format        = BMV_FMT_RAW_NV12;
    slot.flags         = BMV_SLOT_FLAG_FULL_FRAME;
    ctrl->slots[1]     = slot;
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->frame_seq, 1u);

    std::vector<uint8_t> cur_src(64u * 64u * 4u, 0x7Au);
    BMV_CHECK(bmv::cursor_write(guest_chunks, true, 1u, cur_src.data(), cur_src.size()));
    ctrl->cursor.shape_seq   = 1u;
    ctrl->cursor.x           = 123;
    ctrl->cursor.y           = 45;
    ctrl->cursor.visible     = 1u;
    ctrl->cursor.shape_type  = BMV_CURSOR_COLOR;
    ctrl->cursor.shape_w     = 64u;
    ctrl->cursor.shape_h     = 64u;
    ctrl->cursor.shape_pitch = 64u * 4u;
    ctrl->cursor.shape_bytes = static_cast<uint32_t>(cur_src.size());
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->cursor_seq, 2u); /* even = stable seqlock */

    bmv::host::FrameReader  reader;
    bmv::host::FrameOutput  frame_out{};
    bmv::host::CursorOutput cur_out{};
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::Updated);
    BMV_CHECK(frame_out.updated && std::memcmp(frame_out.pixels.data(), frame_src.data(), kSlotBytes) == 0);
    BMV_CHECK(cur_out.updated && cur_out.shape_updated &&
              std::memcmp(cur_out.shape_raw.data(), cur_src.data(), cur_src.size()) == 0);

    /* Simulate a single 4 KiB data page inside slot 2 migrating away -> reader MUST detect SessionLost */
    const uint32_t victim = BMV_4K_FIRST_DATA_CHUNK + 200u;
    std::memset(guest_chunks[victim], 0, sizeof(bmv_chunk_header_t));
    slot.seq = 2u;
    ctrl->slots[2] = slot;
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->frame_seq, 2u);
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::SessionLost);

    scanner.close();
    munmap(ram_rw, kRamBytes);
    ::close(fd);
    unlink(path);

    std::puts("[PASS] test_end_to_end_4k_scattered_and_migration");
}

void test_single_page_2m_inline_encoded_ring() {
    char path[] = "/tmp/bmv_test_inline_XXXXXX";
    const int fd = mkstemp(path);
    BMV_CHECK(fd >= 0);

    constexpr size_t kRamBytes = 16u * 1024u * 1024u; /* 8 x 2 MiB pages */
    BMV_CHECK(ftruncate(fd, static_cast<off_t>(kRamBytes)) == 0);

    uint8_t *ram_rw = static_cast<uint8_t *>(
        mmap(nullptr, kRamBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    BMV_CHECK(ram_rw != MAP_FAILED);

    /* Phase 2: ONE single 2 MiB page (total_chunks == 1) placed at page #5 */
    uint8_t *chunk0 = ram_rw + 5u * BMV_CHUNK_SIZE;
    std::vector<uint8_t *> guest_chunks = {chunk0};

    const uint64_t sid = UINT64_C(0xABCDEF0123456789);
    auto *ctrl         = bmv::control_block_rw(chunk0);
    ctrl->width        = 1920u;
    ctrl->height       = 1080u;
    ctrl->refresh_mhz  = 120000u;
    ctrl->format       = BMV_FMT_HEVC_ANNEXB;
    ctrl->slot_count   = 4u;
    ctrl->slot_bytes   = BMV_ENCODED_SLOT_BYTES;

    bmv::memory_fence_release();
    bmv_fill_chunk_header(reinterpret_cast<bmv_chunk_header_t *>(chunk0),
                          sid, bmv_mix64(sid), 0u, 1u, BMV_ROLE_CONTROL);
    bmv::memory_fence_release();

    bmv::host::RamScanner scanner;
    BMV_CHECK(scanner.open_file(path));
    BMV_CHECK(scanner.scan_session());
    BMV_CHECK(!scanner.is_4k());
    BMV_CHECK(scanner.chunks().size() == 1u);
    BMV_CHECK(scanner.session_id() == sid);

    /* Publish an encoded IDR Annex-B frame into Chunk 0's inline ring */
    std::vector<uint8_t> nal_payload(180000u);
    for (size_t i = 0; i < nal_payload.size(); ++i) {
        nal_payload[i] = static_cast<uint8_t>((i * 17u + 11u) & 0xFFu);
    }
    nal_payload[0] = 0x00; nal_payload[1] = 0x00; nal_payload[2] = 0x00; nal_payload[3] = 0x01;
    BMV_CHECK(bmv::ring_write(guest_chunks, true, BMV_ENCODED_SLOT_BYTES * 1u,
                              nal_payload.data(), nal_payload.size(), false));

    bmv_slot_desc_t slot{};
    slot.seq           = 1u;
    slot.width         = 1920u;
    slot.height        = 1080u;
    slot.payload_bytes = static_cast<uint32_t>(nal_payload.size());
    slot.format        = BMV_FMT_HEVC_ANNEXB;
    slot.flags         = BMV_SLOT_FLAG_FULL_FRAME | BMV_SLOT_FLAG_KEYFRAME | BMV_SLOT_FLAG_INLINE_CHUNK0;
    ctrl->slots[1]     = slot;
    bmv::memory_fence_release();
    bmv::atomic_store_release(&ctrl->frame_seq, 1u);

    bmv::host::FrameReader  reader;
    bmv::host::FrameOutput  frame_out{};
    bmv::host::CursorOutput cur_out{};
    BMV_CHECK(reader.poll(scanner, frame_out, cur_out) == bmv::host::PollStatus::Updated);
    BMV_CHECK(frame_out.updated);
    BMV_CHECK((frame_out.desc.flags & BMV_SLOT_FLAG_KEYFRAME) != 0u);
    BMV_CHECK((frame_out.desc.flags & BMV_SLOT_FLAG_INLINE_CHUNK0) != 0u);
    BMV_CHECK(frame_out.desc.payload_bytes == nal_payload.size());
    BMV_CHECK(std::memcmp(frame_out.pixels.data(), nal_payload.data(), nal_payload.size()) == 0);

    scanner.close();
    munmap(ram_rw, kRamBytes);
    ::close(fd);
    unlink(path);

    std::puts("[PASS] test_single_page_2m_inline_encoded_ring");
}

} /* namespace */

int main() {
    test_end_to_end_memfile_scanner_and_reader();
    test_end_to_end_4k_scattered_and_migration();
    test_single_page_2m_inline_encoded_ring();
    std::puts("All BarelyMetalView host pipeline tests passed.");
    return 0;
}
