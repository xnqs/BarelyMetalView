#include "ram_scanner.hpp"

#include <bmv/seqlock.hpp>

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace bmv::host {

RamScanner::~RamScanner() {
    close();
}

void RamScanner::close() noexcept {
    clear_session();
    if (map_base_ != nullptr) {
        munmap(const_cast<uint8_t *>(map_base_), map_size_);
        map_base_ = nullptr;
        map_size_ = 0;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void RamScanner::clear_session() noexcept {
    chunks_.clear();
    is_4k_       = false;
    session_id_  = 0;
    slot_count_  = 0;
    slot_bytes_  = 0;
    refresh_mhz_ = 60000;
    width_       = 0;
    height_      = 0;
    format_      = BMV_FMT_NONE;
}

bool RamScanner::map_fd_readonly(int fd, const std::string &label) {
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        std::fprintf(stderr, "[bmv-host] fstat(%s) failed: %s\n", label.c_str(), std::strerror(errno));
        return false;
    }
    if (st.st_size < static_cast<off_t>(BMV_CHUNK_SIZE)) {
        std::fprintf(stderr, "[bmv-host] Backing file %s is too small (%lld bytes)\n",
                     label.c_str(), static_cast<long long>(st.st_size));
        return false;
    }

    const size_t size = static_cast<size_t>(st.st_size);
    void *ptr = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        std::fprintf(stderr, "[bmv-host] mmap(PROT_READ, %s, %zu bytes) failed: %s\n",
                     label.c_str(), size, std::strerror(errno));
        return false;
    }

    /* Hint random/selective access so the kernel does not speculatively fault all guest RAM */
    madvise(ptr, size, MADV_RANDOM);

    fd_       = fd;
    map_base_ = static_cast<const uint8_t *>(ptr);
    map_size_ = size;

    std::printf("[bmv-host] Mapped %s read-only (%zu MiB)\n",
                label.c_str(), map_size_ / (1024u * 1024u));
    return true;
}

bool RamScanner::open_file(const std::string &path) {
    close();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        std::fprintf(stderr, "[bmv-host] Failed to open %s: %s\n",
                     path.c_str(), std::strerror(errno));
        return false;
    }
    if (!map_fd_readonly(fd, path)) {
        ::close(fd);
        return false;
    }
    return true;
}

bool RamScanner::open_qemu_pid(pid_t pid) {
    close();
    if (pid <= 0) {
        std::fprintf(stderr, "[bmv-host] Invalid QEMU PID: %d\n", static_cast<int>(pid));
        return false;
    }

    const std::string fd_dir = "/proc/" + std::to_string(pid) + "/fd";
    DIR *dir = opendir(fd_dir.c_str());
    if (dir == nullptr) {
        std::fprintf(stderr,
                     "[bmv-host] Cannot open %s: %s\n"
                     "           (Check permissions or use --file with an explicit memory-backend-file)\n",
                     fd_dir.c_str(), std::strerror(errno));
        return false;
    }

    std::string best_path;
    size_t best_size = 0;

    while (const struct dirent *ent = readdir(dir)) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        const std::string link_path = fd_dir + "/" + ent->d_name;
        char target[512]{};
        const ssize_t n = readlink(link_path.c_str(), target, sizeof(target) - 1);
        if (n <= 0) {
            continue;
        }
        target[n] = '\0';

        /* Match QEMU shared RAM backing: memfd, hugetlbfs, or /dev/shm */
        const bool is_ram_backing =
            std::strstr(target, "memfd:") != nullptr ||
            std::strstr(target, "hugepages") != nullptr ||
            std::strstr(target, "/dev/shm/") != nullptr;
        if (!is_ram_backing) {
            continue;
        }

        struct stat st{};
        if (stat(link_path.c_str(), &st) == 0 && st.st_size > 0) {
            const size_t sz = static_cast<size_t>(st.st_size);
            if (sz > best_size) {
                best_size = sz;
                best_path = link_path;
            }
        }
    }
    closedir(dir);

    if (best_path.empty() || best_size < (64u * 1024u * 1024u)) {
        std::fprintf(stderr,
                     "[bmv-host] No shared memfd/hugetlbfs RAM backing found for QEMU PID %d.\n"
                     "           Ensure <memoryBacking><source type='memfd'/><access mode='shared'/></memoryBacking>\n"
                     "           is set in libvirt XML (or -object memory-backend-memfd,...,share=on in QEMU).\n",
                     static_cast<int>(pid));
        return false;
    }

    return open_file(best_path);
}

bool RamScanner::open_libvirt_vm(const std::string &vm_name) {
    const std::string paths[2] = {
        "/run/libvirt/qemu/" + vm_name + ".pid",
        "/var/run/libvirt/qemu/" + vm_name + ".pid"
    };
    for (const auto &p : paths) {
        std::ifstream f(p);
        if (f.is_open()) {
            long pid = 0;
            f >> pid;
            if (pid > 0) {
                return open_qemu_pid(static_cast<pid_t>(pid));
            }
        }
    }
    std::fprintf(stderr,
                 "[bmv-host] Could not locate libvirt PID file for VM '%s' in /run/libvirt/qemu/.\n"
                 "           Try passing --pid <qemu-pid> or --file <backing-path> directly.\n",
                 vm_name.c_str());
    return false;
}

bool RamScanner::scan_with_stride(size_t stride, bool want_4k) {
    if (map_base_ == nullptr || map_size_ < stride) {
        return false;
    }

    struct Candidate {
        uint32_t total_chunks = 0;
        std::vector<const uint8_t *> chunks;
        uint32_t found_count = 0;
    };

    std::unordered_map<uint64_t, Candidate> candidates;

    for (size_t off = 0; off + stride <= map_size_; off += stride) {
        const uint8_t *page = map_base_ + off;

        /* Ultra-fast 2-word pre-filter (rejects >99.99999% of pages in 1 cache line) */
        uint64_t nonce = 0;
        uint64_t sig1  = 0;
        std::memcpy(&nonce, page, sizeof(nonce));
        if (nonce == 0u) {
            continue;
        }
        std::memcpy(&sig1, page + 8u, sizeof(sig1));
        if (sig1 != bmv_mix64(nonce ^ BMV_SIG_K1)) {
            continue;
        }

        const auto hdr = bmv::snapshot_pod(reinterpret_cast<const bmv_chunk_header_t *>(page));
        if (!bmv_verify_chunk_header(&hdr)) {
            continue;
        }
        if ((bmv_role_is_4k(hdr.role) != 0) != want_4k) {
            continue;
        }

        auto &cand = candidates[hdr.session_id];
        if (cand.total_chunks == 0u) {
            cand.total_chunks = hdr.total_chunks;
            cand.chunks.assign(hdr.total_chunks, nullptr);
        }
        if (cand.total_chunks != hdr.total_chunks || hdr.chunk_index >= cand.total_chunks) {
            continue;
        }
        if (cand.chunks[hdr.chunk_index] == nullptr) {
            cand.chunks[hdr.chunk_index] = page;
            cand.found_count += 1u;
        }
    }

    /* Select the best complete, geometry-valid session (highest frame_seq if multiple) */
    uint64_t best_session = 0;
    uint64_t best_seq     = 0;
    bool     found_any    = false;
    bmv_control_block_t best_ctrl{};

    for (const auto &[sid, cand] : candidates) {
        if (cand.found_count != cand.total_chunks || cand.chunks.empty() || cand.chunks[0] == nullptr) {
            continue;
        }
        const auto *ctrl_ro = bmv::control_block_ro(cand.chunks[0]);
        const auto ctrl_snap = bmv::snapshot_pod(ctrl_ro);
        if (!bmv::validate_control_geometry(ctrl_snap, cand.total_chunks, want_4k)) {
            continue;
        }
        const uint64_t seq = bmv::atomic_load_acquire(&ctrl_ro->frame_seq);
        if (!found_any || seq >= best_seq) {
            found_any    = true;
            best_session = sid;
            best_seq     = seq;
            best_ctrl    = ctrl_snap;
        }
    }

    if (!found_any) {
        return false;
    }

    chunks_      = std::move(candidates[best_session].chunks);
    is_4k_       = want_4k;
    session_id_  = best_session;
    slot_count_  = best_ctrl.slot_count;
    slot_bytes_  = best_ctrl.slot_bytes;
    refresh_mhz_ = best_ctrl.refresh_mhz != 0u ? best_ctrl.refresh_mhz : 60000u;
    width_       = best_ctrl.width;
    height_      = best_ctrl.height;
    format_      = static_cast<bmv_format_t>(best_ctrl.format);

    std::printf("[bmv-host] Attached session 0x%016llx (%s pages): %ux%u @ %.2f Hz, fmt=%u, slots=%u, chunks=%zu\n",
                static_cast<unsigned long long>(session_id_),
                is_4k_ ? "4 KiB" : "2 MiB",
                width_, height_, static_cast<double>(refresh_mhz_) / 1000.0,
                best_ctrl.format, slot_count_, chunks_.size());
    return true;
}

bool RamScanner::scan_session() {
    clear_session();
    /* Pass 1: fast 2 MiB boundary scan (< 1 ms) */
    if (scan_with_stride(BMV_CHUNK_SIZE, false)) {
        return true;
    }
    /* Pass 2: fragmentation-proof 4 KiB page scan (~40 ms for 16 GiB RAM) */
    return scan_with_stride(BMV_PAGE4K_SIZE, true);
}

bool RamScanner::is_session_alive() const noexcept {
    if (chunks_.empty() || chunks_[0] == nullptr || session_id_ == 0u) {
        return false;
    }
    const auto hdr = bmv::snapshot_pod(reinterpret_cast<const bmv_chunk_header_t *>(chunks_[0]));
    return bmv_verify_chunk_header(&hdr) == 1 && hdr.session_id == session_id_;
}

} /* namespace bmv::host */
