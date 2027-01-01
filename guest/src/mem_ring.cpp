#include "mem_ring.hpp"

#include <bmv/seqlock.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <cstring>

namespace bmv::guest {

MemRing::~MemRing() {
    shutdown();
}

bool MemRing::enable_large_page_privilege(bool verbose) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        if (verbose) {
            std::fprintf(stderr, "[bmv-guest] OpenProcessToken failed (err=%lu)\n", GetLastError());
        }
        return false;
    }

    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, SE_LOCK_MEMORY_NAME, &luid)) {
        if (verbose) {
            std::fprintf(stderr, "[bmv-guest] LookupPrivilegeValue(SeLockMemoryPrivilege) failed (err=%lu)\n",
                         GetLastError());
        }
        CloseHandle(token);
        return false;
    }

    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount           = 1;
    tp.Privileges[0].Luid       = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    SetLastError(ERROR_SUCCESS);
    const BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(token);

    if (!ok || err != ERROR_SUCCESS) {
        if (verbose) {
            std::fprintf(stderr,
                         "[bmv-guest] SeLockMemoryPrivilege unavailable (err=%lu); "
                         "using 4 KiB page mode instead.\n",
                         err);
        }
        return false;
    }
    return true;
}

uint64_t MemRing::random_u64_nonzero() {
    uint64_t val = 0;
    for (int attempt = 0; attempt < 8 && val == 0; ++attempt) {
        const NTSTATUS st = BCryptGenRandom(
            nullptr,
            reinterpret_cast<PUCHAR>(&val),
            static_cast<ULONG>(sizeof(val)),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (st != 0) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            val = bmv_mix64(static_cast<uint64_t>(qpc.QuadPart) ^
                            static_cast<uint64_t>(GetCurrentProcessId()));
        }
    }
    return val != 0 ? val : UINT64_C(0x1);
}

bool MemRing::init_2m(uint32_t slot_count, uint32_t slot_bytes, bool allow_inline_chunk0) {
    const SIZE_T large_page_min = GetLargePageMinimum();
    if (large_page_min == 0u || (BMV_CHUNK_SIZE % large_page_min) != 0u) {
        return false;
    }

    const uint64_t total_payload = static_cast<uint64_t>(slot_bytes) * slot_count;
    const bool use_inline = allow_inline_chunk0 && (total_payload <= BMV_INLINE_RING_SIZE);
    const uint32_t data_chunks = use_inline ? 0u : bmv_calc_data_chunks_needed(slot_bytes, slot_count);
    const uint32_t total_chunks = 1u + data_chunks;
    if (total_chunks > BMV_MAX_CHUNKS_2M) {
        return false;
    }

    chunks_.reserve(total_chunks);
    for (uint32_t i = 0; i < total_chunks; ++i) {
        void *mem = VirtualAlloc(nullptr,
                                 BMV_CHUNK_SIZE,
                                 MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES,
                                 PAGE_READWRITE);
        if (mem == nullptr) {
            const DWORD err = GetLastError();
            std::fprintf(stderr,
                         "[bmv-guest] 2 MiB MEM_LARGE_PAGES allocation failed at chunk %u/%u (err=%lu: %s)\n",
                         i, total_chunks, err,
                         err == ERROR_NO_SYSTEM_RESOURCES ? "fragmented physical RAM" : "OS error");
            for (uint8_t *ptr : chunks_) {
                VirtualFree(ptr, 0, MEM_RELEASE);
            }
            chunks_.clear();
            return false;
        }
        std::memset(mem, 0, BMV_CHUNK_SIZE);
        chunks_.push_back(static_cast<uint8_t *>(mem));
    }

    is_4k_         = false;
    inline_chunk0_ = use_inline;
    return true;
}

bool MemRing::init_4k(uint32_t slot_count, uint32_t slot_bytes) {
    const uint32_t data_chunks  = bmv_calc_data_chunks_needed_4k(slot_bytes, slot_count);
    const uint32_t total_chunks = BMV_4K_FIRST_DATA_CHUNK + data_chunks;
    if (total_chunks > BMV_MAX_CHUNKS_4K) {
        std::fprintf(stderr, "[bmv-guest] Required 4 KiB chunks (%u) exceed max (%u)\n",
                     total_chunks, BMV_MAX_CHUNKS_4K);
        return false;
    }

    const size_t total_bytes = static_cast<size_t>(total_chunks) * BMV_PAGE4K_SIZE;
    void *mem = VirtualAlloc(nullptr, total_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (mem == nullptr) {
        std::fprintf(stderr, "[bmv-guest] VirtualAlloc(%zu bytes, 4 KiB) failed (err=%lu)\n",
                     total_bytes, GetLastError());
        return false;
    }

    /* Fault/commit every physical 4 KiB page immediately */
    std::memset(mem, 0, total_bytes);

    /* Best-effort working-set raise + VirtualLock to discourage paging/trimming */
    SIZE_T cur_min = 0, cur_max = 0;
    DWORD flags = 0;
    if (GetProcessWorkingSetSizeEx(GetCurrentProcess(), &cur_min, &cur_max, &flags)) {
        const SIZE_T want_min = cur_min + total_bytes + (4u * 1024u * 1024u);
        const SIZE_T want_max = (cur_max > want_min) ? cur_max : (want_min + (32u * 1024u * 1024u));
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), want_min, want_max, 0);
    }
    locked_4k_ = (VirtualLock(mem, total_bytes) != FALSE);

    base_4k_       = static_cast<uint8_t *>(mem);
    base_4k_bytes_ = total_bytes;
    is_4k_         = true;
    inline_chunk0_ = false;

    chunks_.reserve(total_chunks);
    for (uint32_t i = 0; i < total_chunks; ++i) {
        chunks_.push_back(base_4k_ + static_cast<size_t>(i) * BMV_PAGE4K_SIZE);
    }
    return true;
}

bool MemRing::initialize(uint32_t width,
                         uint32_t height,
                         uint32_t refresh_mhz,
                         bmv_format_t format,
                         uint32_t slot_count,
                         uint32_t slot_bytes,
                         uint64_t qpc_freq,
                         PageMode page_mode) {
    shutdown();

    if (slot_count < BMV_MIN_SLOTS || slot_count > BMV_MAX_SLOTS ||
        slot_bytes == 0u || slot_bytes > BMV_MAX_SLOT_BYTES) {
        std::fprintf(stderr, "[bmv-guest] Invalid ring geometry (slots=%u, slot_bytes=%u)\n",
                     slot_count, slot_bytes);
        return false;
    }

    const bool allow_inline = (bmv_format_is_encoded(static_cast<uint32_t>(format)) != 0);
    bool ok = false;
    if (page_mode == PageMode::Large2M) {
        if (enable_large_page_privilege(true)) {
            ok = init_2m(slot_count, slot_bytes, allow_inline);
        }
    } else if (page_mode == PageMode::Standard4K) {
        ok = init_4k(slot_count, slot_bytes);
    } else {
        /* Auto: prefer 2 MiB large pages when contiguous RAM & privilege are available */
        if (enable_large_page_privilege(false)) {
            ok = init_2m(slot_count, slot_bytes, allow_inline);
        }
        if (!ok) {
            std::puts("[bmv-guest] Falling back to 4 KiB page mode (fragmentation-proof).");
            ok = init_4k(slot_count, slot_bytes);
        }
    }

    if (!ok) {
        return false;
    }

    const uint32_t total_chunks = static_cast<uint32_t>(chunks_.size());
    session_id_ = random_u64_nonzero();
    width_      = width;
    height_     = height;
    format_     = format;
    slot_count_ = slot_count;
    slot_bytes_ = slot_bytes;

    /* Populate control block before publishing chunk headers */
    auto *ctrl        = bmv::control_block_rw(chunks_[0]);
    ctrl->frame_seq   = 0u;
    ctrl->qpc_freq    = qpc_freq;
    ctrl->cursor_seq  = 0u;
    ctrl->width       = width;
    ctrl->height      = height;
    ctrl->refresh_mhz = refresh_mhz;
    ctrl->format      = static_cast<uint32_t>(format);
    ctrl->slot_count  = slot_count;
    ctrl->slot_bytes  = slot_bytes;
    ctrl->flags       = 0u;

    const bmv_chunk_role_t ctrl_role = is_4k_ ? BMV_ROLE_CONTROL_4K : BMV_ROLE_CONTROL;
    const bmv_chunk_role_t data_role = is_4k_ ? BMV_ROLE_DATA_4K : BMV_ROLE_DATA;

    /* Stamp data chunks 1..N-1 first */
    for (uint32_t i = 1u; i < total_chunks; ++i) {
        auto *hdr = reinterpret_cast<bmv_chunk_header_t *>(chunks_[i]);
        const uint64_t nonce = random_u64_nonzero();
        bmv_fill_chunk_header(hdr, session_id_, nonce, i, total_chunks, data_role);
    }

    bmv::memory_fence_release();

    auto *hdr0 = reinterpret_cast<bmv_chunk_header_t *>(chunks_[0]);
    bmv_fill_chunk_header(hdr0, session_id_, random_u64_nonzero(), 0u, total_chunks, ctrl_role);
    bmv::memory_fence_release();

    const size_t total_mib = is_4k_
        ? (base_4k_bytes_ + (1024u * 1024u - 1u)) / (1024u * 1024u)
        : static_cast<size_t>(total_chunks) * 2u;

    std::printf("[bmv-guest] Initialized ring (%s%s): %ux%u @ %.2f Hz, fmt=%u, slots=%u, chunks=%u (~%zu MiB)\n",
                is_4k_ ? "4 KiB" : "2 MiB",
                (is_4k_ && locked_4k_) ? " locked" : "",
                width, height, static_cast<double>(refresh_mhz) / 1000.0,
                static_cast<unsigned>(format), slot_count, total_chunks, total_mib);
    return true;
}

void MemRing::shutdown() noexcept {
    if (chunks_.empty()) {
        return;
    }

    if (chunks_[0] != nullptr) {
        SecureZeroMemory(chunks_[0], sizeof(bmv_chunk_header_t));
        bmv::memory_fence_release();
    }

    for (size_t i = 1; i < chunks_.size(); ++i) {
        if (chunks_[i] != nullptr) {
            SecureZeroMemory(chunks_[i], sizeof(bmv_chunk_header_t));
        }
    }
    bmv::memory_fence_release();

    if (is_4k_) {
        if (base_4k_ != nullptr) {
            if (locked_4k_) {
                VirtualUnlock(base_4k_, base_4k_bytes_);
                locked_4k_ = false;
            }
            VirtualFree(base_4k_, 0, MEM_RELEASE);
            base_4k_       = nullptr;
            base_4k_bytes_ = 0;
        }
    } else {
        for (uint8_t *ptr : chunks_) {
            if (ptr != nullptr) {
                VirtualFree(ptr, 0, MEM_RELEASE);
            }
        }
    }

    chunks_.clear();
    is_4k_         = false;
    inline_chunk0_ = false;
    session_id_    = 0;
    width_      = 0;
    height_     = 0;
    format_     = BMV_FMT_NONE;
    slot_count_ = 0;
    slot_bytes_ = 0;
}

} /* namespace bmv::guest */
