#pragma once

#include <bmv/protocol.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace bmv {

inline uint64_t atomic_load_acquire(const uint64_t *ptr) noexcept {
#if defined(_MSC_VER)
    const uint64_t val = *reinterpret_cast<const volatile uint64_t *>(ptr);
    _ReadWriteBarrier();
    return val;
#else
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
#endif
}

inline void atomic_store_release(uint64_t *ptr, uint64_t val) noexcept {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    *reinterpret_cast<volatile uint64_t *>(ptr) = val;
#else
    __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
#endif
}

inline void memory_fence_release() noexcept {
    std::atomic_thread_fence(std::memory_order_release);
}

inline void memory_fence_acquire() noexcept {
    std::atomic_thread_fence(std::memory_order_acquire);
}

/* Safe copy of an untrusted/concurrently-mutated POD struct from guest memory */
template <typename T>
inline T snapshot_pod(const T *src) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    T out{};
    std::memcpy(&out, src, sizeof(T));
    return out;
}

inline const bmv_control_block_t *control_block_ro(const uint8_t *chunk0) noexcept {
    return reinterpret_cast<const bmv_control_block_t *>(chunk0 + BMV_CONTROL_BLOCK_OFFSET);
}

inline bmv_control_block_t *control_block_rw(uint8_t *chunk0) noexcept {
    return reinterpret_cast<bmv_control_block_t *>(chunk0 + BMV_CONTROL_BLOCK_OFFSET);
}

inline const uint8_t *cursor_buffer_ro(const uint8_t *chunk0, uint64_t shape_seq) noexcept {
    const size_t offset = (shape_seq & 1u) == 0u ? BMV_CURSOR_BUF0_OFFSET : BMV_CURSOR_BUF1_OFFSET;
    return chunk0 + offset;
}

inline uint8_t *cursor_buffer_rw(uint8_t *chunk0, uint64_t shape_seq) noexcept {
    const size_t offset = (shape_seq & 1u) == 0u ? BMV_CURSOR_BUF0_OFFSET : BMV_CURSOR_BUF1_OFFSET;
    return chunk0 + offset;
}

/* Validate control block geometry copied into local stack memory */
inline bool validate_control_geometry(const bmv_control_block_t &ctrl,
                                      uint32_t total_chunks,
                                      bool is_4k = false) noexcept {
    const uint32_t max_chunks = is_4k ? BMV_MAX_CHUNKS_4K : BMV_MAX_CHUNKS_2M;
    if (total_chunks == 0u || total_chunks > max_chunks) {
        return false;
    }
    if (ctrl.slot_count < BMV_MIN_SLOTS || ctrl.slot_count > BMV_MAX_SLOTS) {
        return false;
    }
    if (ctrl.width == 0u || ctrl.width > BMV_MAX_WIDTH ||
        ctrl.height == 0u || ctrl.height > BMV_MAX_HEIGHT) {
        return false;
    }
    if (ctrl.slot_bytes == 0u || ctrl.slot_bytes > BMV_MAX_SLOT_BYTES) {
        return false;
    }
    const uint64_t total_needed = static_cast<uint64_t>(ctrl.slot_bytes) * ctrl.slot_count;
    if (is_4k) {
        if (total_chunks <= BMV_4K_FIRST_DATA_CHUNK) {
            return false;
        }
        const uint64_t data_chunks = total_chunks - BMV_4K_FIRST_DATA_CHUNK;
        return total_needed <= data_chunks * BMV_PAGE4K_PAYLOAD_SIZE;
    }
    if (total_chunks == 1u) {
        /* Phase 2 inline Chunk 0 ring */
        return total_needed <= BMV_INLINE_RING_SIZE;
    }
    const uint64_t available = static_cast<uint64_t>(total_chunks - 1u) * BMV_CHUNK_PAYLOAD_SIZE;
    return total_needed <= available;
}

/* Validate a single frame slot descriptor against active stream bounds */
inline bool validate_slot_desc(const bmv_slot_desc_t &slot,
                               uint32_t max_slot_bytes) noexcept {
    if (slot.width == 0u || slot.width > BMV_MAX_WIDTH ||
        slot.height == 0u || slot.height > BMV_MAX_HEIGHT) {
        return false;
    }
    if (slot.payload_bytes == 0u || slot.payload_bytes > max_slot_bytes ||
        slot.payload_bytes > BMV_MAX_SLOT_BYTES) {
        return false;
    }
    if (slot.dirty_rect_count > BMV_MAX_DIRTY_RECTS) {
        return false;
    }
    for (uint32_t i = 0; i < slot.dirty_rect_count; ++i) {
        const auto &r = slot.dirty_rects[i];
        if (r.left >= r.right || r.top >= r.bottom ||
            r.right > slot.width || r.bottom > slot.height) {
            return false;
        }
    }

    switch (static_cast<bmv_format_t>(slot.format)) {
        case BMV_FMT_RAW_BGRA: {
            const uint64_t min_stride = static_cast<uint64_t>(slot.width) * 4u;
            if (slot.stride_y < min_stride) {
                return false;
            }
            const uint64_t needed = static_cast<uint64_t>(slot.stride_y) * slot.height;
            return needed <= slot.payload_bytes;
        }
        case BMV_FMT_RAW_NV12: {
            if ((slot.width & 1u) != 0u || (slot.height & 1u) != 0u) {
                return false;
            }
            if (slot.stride_y < slot.width || slot.stride_uv < slot.width) {
                return false;
            }
            const uint64_t y_bytes  = static_cast<uint64_t>(slot.stride_y) * slot.height;
            const uint64_t uv_bytes = static_cast<uint64_t>(slot.stride_uv) * (slot.height / 2u);
            if (slot.uv_offset < y_bytes) {
                return false;
            }
            return static_cast<uint64_t>(slot.uv_offset) + uv_bytes <= slot.payload_bytes;
        }
        case BMV_FMT_H264_ANNEXB:
        case BMV_FMT_HEVC_ANNEXB:
            return true;
        case BMV_FMT_NONE:
        default:
            return false;
    }
}

/* Validate a cursor state snapshot copied from Chunk 0 */
inline bool validate_cursor_state(const bmv_cursor_state_t &cur) noexcept {
    if (cur.visible > 1u) {
        return false;
    }
    if (cur.shape_type == BMV_CURSOR_NONE) {
        return true;
    }
    if (cur.shape_w == 0u || cur.shape_w > BMV_MAX_CURSOR_DIM ||
        cur.shape_h == 0u || cur.shape_h > (BMV_MAX_CURSOR_DIM * 2u)) {
        return false;
    }
    if (cur.shape_bytes == 0u || cur.shape_bytes > BMV_MAX_CURSOR_BYTES) {
        return false;
    }
    if (cur.shape_pitch == 0u) {
        return false;
    }
    const uint64_t required = static_cast<uint64_t>(cur.shape_pitch) * cur.shape_h;
    if (required > cur.shape_bytes) {
        return false;
    }
    switch (static_cast<bmv_cursor_type_t>(cur.shape_type)) {
        case BMV_CURSOR_MONOCHROME:
            if ((cur.shape_h & 1u) != 0u || cur.shape_h > (BMV_MAX_CURSOR_DIM * 2u)) {
                return false;
            }
            return cur.shape_pitch >= ((cur.shape_w + 7u) / 8u);
        case BMV_CURSOR_COLOR:
        case BMV_CURSOR_MASKED_COLOR:
            if (cur.shape_h > BMV_MAX_CURSOR_DIM) {
                return false;
            }
            return cur.shape_pitch >= (cur.shape_w * 4u);
        case BMV_CURSOR_NONE:
        default:
            return false;
    }
}

/* Write cursor shape bitmap into Chunk 0 (2 MiB mode) or Cursor Chunks 1..132 (4 KiB mode). */
inline bool cursor_write(std::span<uint8_t *const> chunks,
                         bool is_4k,
                         uint64_t shape_seq,
                         const uint8_t *src,
                         size_t len) noexcept {
    if (chunks.empty() || len > BMV_MAX_CURSOR_BYTES || (len > 0u && src == nullptr)) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    if (!is_4k) {
        if (chunks[0] == nullptr) {
            return false;
        }
        std::memcpy(cursor_buffer_rw(chunks[0], shape_seq), src, len);
        return true;
    }
    if (chunks.size() < BMV_4K_FIRST_DATA_CHUNK) {
        return false;
    }
    const size_t first_chunk = 1u + ((shape_seq & 1u) == 0u ? 0u : BMV_4K_CURSOR_CHUNKS_PER_SLOT);
    size_t remaining = len;
    size_t pos       = 0;
    const uint8_t *p = src;
    while (remaining > 0u) {
        const size_t cidx = first_chunk + (pos / BMV_PAGE4K_PAYLOAD_SIZE);
        const size_t coff = pos % BMV_PAGE4K_PAYLOAD_SIZE;
        const size_t copy = std::min(remaining, BMV_PAGE4K_PAYLOAD_SIZE - coff);
        if (cidx >= BMV_4K_FIRST_DATA_CHUNK || chunks[cidx] == nullptr) {
            return false;
        }
        std::memcpy(chunks[cidx] + BMV_PAGE4K_DATA_OFFSET + coff, p, copy);
        p += copy;
        pos += copy;
        remaining -= copy;
    }
    return true;
}

/* Read cursor shape bitmap from Chunk 0 (2 MiB mode) or Cursor Chunks 1..132 (4 KiB mode). */
inline bool cursor_read(std::span<const uint8_t *const> chunks,
                        bool is_4k,
                        uint64_t expected_session_id,
                        uint64_t shape_seq,
                        uint8_t *dst,
                        size_t len) noexcept {
    if (chunks.empty() || len > BMV_MAX_CURSOR_BYTES || (len > 0u && dst == nullptr)) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    if (!is_4k) {
        if (chunks[0] == nullptr) {
            return false;
        }
        std::memcpy(dst, cursor_buffer_ro(chunks[0], shape_seq), len);
        return true;
    }
    if (chunks.size() < BMV_4K_FIRST_DATA_CHUNK) {
        return false;
    }
    const size_t first_chunk = 1u + ((shape_seq & 1u) == 0u ? 0u : BMV_4K_CURSOR_CHUNKS_PER_SLOT);
    size_t remaining = len;
    size_t pos       = 0;
    uint8_t *p       = dst;
    while (remaining > 0u) {
        const size_t cidx = first_chunk + (pos / BMV_PAGE4K_PAYLOAD_SIZE);
        const size_t coff = pos % BMV_PAGE4K_PAYLOAD_SIZE;
        const size_t copy = std::min(remaining, BMV_PAGE4K_PAYLOAD_SIZE - coff);
        if (cidx >= BMV_4K_FIRST_DATA_CHUNK || chunks[cidx] == nullptr) {
            return false;
        }
        if (expected_session_id != 0u) {
            const auto *hdr = reinterpret_cast<const bmv_chunk_header_t *>(chunks[cidx]);
            if (hdr->session_id != expected_session_id || hdr->chunk_index != cidx) {
                return false;
            }
        }
        std::memcpy(p, chunks[cidx] + BMV_PAGE4K_DATA_OFFSET + coff, copy);
        p += copy;
        pos += copy;
        remaining -= copy;
    }
    return true;
}

/*
 * Scatter-write bytes into virtual payload space starting at `virtual_offset`.
 * Supports both 2 MiB chunks (BMV_CHUNK_DATA_OFFSET = 4096) and 4 KiB chunks (BMV_PAGE4K_DATA_OFFSET = 64).
 */
inline bool ring_write(std::span<uint8_t *const> chunks,
                       bool inline_chunk0,
                       uint64_t virtual_offset,
                       const uint8_t *src,
                       size_t len,
                       bool is_4k = false) noexcept {
    if (chunks.empty() || (len > 0u && src == nullptr)) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    if (inline_chunk0) {
        if (is_4k || chunks[0] == nullptr || virtual_offset > BMV_INLINE_RING_SIZE ||
            len > (BMV_INLINE_RING_SIZE - virtual_offset)) {
            return false;
        }
        std::memcpy(chunks[0] + BMV_INLINE_RING_OFFSET + virtual_offset, src, len);
        return true;
    }

    const size_t first_data  = is_4k ? BMV_4K_FIRST_DATA_CHUNK : 1u;
    const size_t data_offset = is_4k ? BMV_PAGE4K_DATA_OFFSET : BMV_CHUNK_DATA_OFFSET;
    const size_t pay_size    = is_4k ? BMV_PAGE4K_PAYLOAD_SIZE : BMV_CHUNK_PAYLOAD_SIZE;

    if (chunks.size() <= first_data) {
        return false;
    }
    const uint64_t capacity = static_cast<uint64_t>(chunks.size() - first_data) * pay_size;
    if (virtual_offset > capacity || len > (capacity - virtual_offset)) {
        return false;
    }

    size_t remaining = len;
    uint64_t pos     = virtual_offset;
    const uint8_t *p = src;
    while (remaining > 0u) {
        const size_t chunk_idx  = first_data + static_cast<size_t>(pos / pay_size);
        const size_t chunk_off  = static_cast<size_t>(pos % pay_size);
        const size_t avail      = pay_size - chunk_off;
        const size_t copy_bytes = std::min(remaining, avail);
        if (chunks[chunk_idx] == nullptr) {
            return false;
        }
        std::memcpy(chunks[chunk_idx] + data_offset + chunk_off, p, copy_bytes);
        p += copy_bytes;
        pos += copy_bytes;
        remaining -= copy_bytes;
    }
    return true;
}

/*
 * Gather-read bytes from PROT_READ guest chunks into a host staging buffer.
 * When `is_4k` and `expected_session_id != 0`, verifies every touched 4 KiB page's
 * header identity to catch any Windows physical page migration instantaneously.
 */
inline bool ring_read(std::span<const uint8_t *const> chunks,
                      bool inline_chunk0,
                      uint64_t virtual_offset,
                      uint8_t *dst,
                      size_t len,
                      bool is_4k = false,
                      uint64_t expected_session_id = 0u) noexcept {
    if (chunks.empty() || (len > 0u && dst == nullptr)) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    if (inline_chunk0) {
        if (is_4k || chunks[0] == nullptr || virtual_offset > BMV_INLINE_RING_SIZE ||
            len > (BMV_INLINE_RING_SIZE - virtual_offset)) {
            return false;
        }
        std::memcpy(dst, chunks[0] + BMV_INLINE_RING_OFFSET + virtual_offset, len);
        return true;
    }

    const size_t first_data  = is_4k ? BMV_4K_FIRST_DATA_CHUNK : 1u;
    const size_t data_offset = is_4k ? BMV_PAGE4K_DATA_OFFSET : BMV_CHUNK_DATA_OFFSET;
    const size_t pay_size    = is_4k ? BMV_PAGE4K_PAYLOAD_SIZE : BMV_CHUNK_PAYLOAD_SIZE;

    if (chunks.size() <= first_data) {
        return false;
    }
    const uint64_t capacity = static_cast<uint64_t>(chunks.size() - first_data) * pay_size;
    if (virtual_offset > capacity || len > (capacity - virtual_offset)) {
        return false;
    }

    size_t remaining = len;
    uint64_t pos     = virtual_offset;
    uint8_t *p       = dst;
    while (remaining > 0u) {
        const size_t chunk_idx  = first_data + static_cast<size_t>(pos / pay_size);
        const size_t chunk_off  = static_cast<size_t>(pos % pay_size);
        const size_t avail      = pay_size - chunk_off;
        const size_t copy_bytes = std::min(remaining, avail);
        if (chunks[chunk_idx] == nullptr) {
            return false;
        }
        if (is_4k && expected_session_id != 0u) {
            const auto *hdr = reinterpret_cast<const bmv_chunk_header_t *>(chunks[chunk_idx]);
            if (hdr->session_id != expected_session_id || hdr->chunk_index != chunk_idx) {
                return false;
            }
        }
        std::memcpy(p, chunks[chunk_idx] + data_offset + chunk_off, copy_bytes);
        p += copy_bytes;
        pos += copy_bytes;
        remaining -= copy_bytes;
    }
    return true;
}

} /* namespace bmv */
