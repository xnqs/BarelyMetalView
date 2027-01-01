#pragma once

#include <bmv/protocol.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace bmv::host {

/*
 * Maps QEMU guest RAM strictly PROT_READ and discovers BarelyMetalView's 2 MiB
 * MEM_LARGE_PAGES chunks via the zero-static-string 192-bit mix64 invariant.
 */
class RamScanner {
public:
    RamScanner() = default;
    ~RamScanner();

    RamScanner(const RamScanner &)            = delete;
    RamScanner &operator=(const RamScanner &) = delete;

    bool open_file(const std::string &path);
    bool open_qemu_pid(pid_t pid);
    bool open_libvirt_vm(const std::string &vm_name);
    void close() noexcept;

    /* Scans 2 MiB boundaries for a complete, valid guest session. */
    bool scan_session();

    /* Fast O(1) liveness check against Chunk 0's header. */
    bool is_session_alive() const noexcept;

    void clear_session() noexcept;

    bool is_mapped() const noexcept { return map_base_ != nullptr; }
    bool has_session() const noexcept { return !chunks_.empty(); }
    bool is_4k() const noexcept { return is_4k_; }
    uint64_t session_id() const noexcept { return session_id_; }
    uint32_t slot_count() const noexcept { return slot_count_; }
    uint32_t slot_bytes() const noexcept { return slot_bytes_; }
    uint32_t refresh_mhz() const noexcept { return refresh_mhz_; }
    uint32_t width() const noexcept { return width_; }
    uint32_t height() const noexcept { return height_; }
    bmv_format_t format() const noexcept { return format_; }
    size_t map_size() const noexcept { return map_size_; }

    std::span<const uint8_t *const> chunks() const noexcept { return chunks_; }
    const uint8_t *chunk0() const noexcept { return chunks_.empty() ? nullptr : chunks_[0]; }

private:
    bool map_fd_readonly(int fd, const std::string &label);
    bool scan_with_stride(size_t stride, bool want_4k);

    int            fd_          = -1;
    const uint8_t *map_base_    = nullptr;
    size_t         map_size_    = 0;

    std::vector<const uint8_t *> chunks_;
    bool     is_4k_       = false;
    uint64_t session_id_  = 0;
    uint32_t slot_count_  = 0;
    uint32_t slot_bytes_  = 0;
    uint32_t     refresh_mhz_ = 60000;
    uint32_t     width_       = 0;
    uint32_t     height_      = 0;
    bmv_format_t format_      = BMV_FMT_NONE;
};

} /* namespace bmv::host */
