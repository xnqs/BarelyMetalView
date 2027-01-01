#pragma once

#include <bmv/protocol.h>

#include <cstdint>
#include <span>
#include <vector>

namespace bmv::guest {

enum class PageMode {
    Auto,     /* Try 2 MiB MEM_LARGE_PAGES first; fall back to 4 KiB pages on err=1450 / privilege failure */
    Large2M,  /* Require 2 MiB MEM_LARGE_PAGES */
    Standard4K /* Always use 4 KiB pages (zero privilege, fragmentation-proof) */
};

class MemRing {
public:
    MemRing() = default;
    ~MemRing();

    MemRing(const MemRing &)            = delete;
    MemRing &operator=(const MemRing &) = delete;

    bool initialize(uint32_t width,
                    uint32_t height,
                    uint32_t refresh_mhz,
                    bmv_format_t format,
                    uint32_t slot_count,
                    uint32_t slot_bytes,
                    uint64_t qpc_freq,
                    PageMode page_mode = PageMode::Auto);

    /* Zeroes Chunk 0 header first (fence), then data headers, then VirtualFree. */
    void shutdown() noexcept;

    bool is_initialized() const noexcept { return !chunks_.empty(); }
    bool is_4k() const noexcept { return is_4k_; }
    bool inline_chunk0() const noexcept { return inline_chunk0_; }
    bool matches(uint32_t width,
                 uint32_t height,
                 bmv_format_t format,
                 uint32_t slot_count,
                 uint32_t slot_bytes) const noexcept {
        return is_initialized() &&
               width_ == width &&
               height_ == height &&
               format_ == format &&
               slot_count_ == slot_count &&
               slot_bytes_ == slot_bytes;
    }
    uint64_t session_id() const noexcept { return session_id_; }
    uint32_t slot_count() const noexcept { return slot_count_; }
    uint32_t slot_bytes() const noexcept { return slot_bytes_; }
    uint32_t total_chunks() const noexcept { return static_cast<uint32_t>(chunks_.size()); }

    uint8_t *chunk0() noexcept { return chunks_.empty() ? nullptr : chunks_[0]; }
    std::span<uint8_t *const> chunks() const noexcept { return chunks_; }

    /* Best-effort attempt to enable SeLockMemoryPrivilege on the current process token. */
    static bool enable_large_page_privilege(bool verbose);

private:
    bool init_2m(uint32_t slot_count, uint32_t slot_bytes, bool allow_inline_chunk0);
    bool init_4k(uint32_t slot_count, uint32_t slot_bytes);
    static uint64_t random_u64_nonzero();

    std::vector<uint8_t *> chunks_;
    uint8_t     *base_4k_       = nullptr;
    size_t       base_4k_bytes_ = 0;
    bool         locked_4k_     = false;
    bool         is_4k_         = false;
    bool         inline_chunk0_ = false;
    uint64_t     session_id_    = 0;
    uint32_t     width_         = 0;
    uint32_t     height_        = 0;
    bmv_format_t format_        = BMV_FMT_NONE;
    uint32_t     slot_count_    = 0;
    uint32_t     slot_bytes_    = 0;
};

} /* namespace bmv::guest */
