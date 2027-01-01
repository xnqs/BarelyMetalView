#pragma once

#include <unistd.h>

#include <cstdint>
#include <utility>

namespace bmv::host {

struct DmabufPlane {
    int      fd       = -1;
    uint32_t offset   = 0;
    uint32_t pitch    = 0;
    uint64_t modifier = 0;
    bool     has_mod  = false;
};

struct DmabufLayer {
    uint32_t    drm_format = 0;
    uint32_t    width      = 0;
    uint32_t    height     = 0;
    uint32_t    num_planes = 0;
    DmabufPlane planes[4]{};
};

/*
 * Move-only RAII container for a zero-copy VA-API DRM PRIME NV12 surface.
 *
 * - Owns exported DMA-BUF file descriptors (closed automatically via close_fds()
 *   right after EGLImage creation, or on destruction).
 * - Holds an opaque ref-counted AVFrame handle so FFmpeg's VA-API surface pool
 *   cannot recycle the VASurfaceID while OpenGL is still sampling it.
 */
struct DmabufFrame {
    uint32_t    display_width  = 0;
    uint32_t    display_height = 0;
    uint32_t    surface_width  = 0;
    uint32_t    surface_height = 0;
    bool        limited_range  = true;
    uint32_t    num_layers     = 0;
    DmabufLayer layers[2]{};

    uint32_t    num_fds = 0;
    int         fds[4]  = {-1, -1, -1, -1};

    void *owner_ref = nullptr;
    void (*owner_release)(void *) noexcept = nullptr;

    DmabufFrame() = default;
    ~DmabufFrame() { release(); }

    DmabufFrame(const DmabufFrame &)            = delete;
    DmabufFrame &operator=(const DmabufFrame &) = delete;

    DmabufFrame(DmabufFrame &&other) noexcept { *this = std::move(other); }

    DmabufFrame &operator=(DmabufFrame &&other) noexcept {
        if (this != &other) {
            release();
            display_width  = std::exchange(other.display_width, 0u);
            display_height = std::exchange(other.display_height, 0u);
            surface_width  = std::exchange(other.surface_width, 0u);
            surface_height = std::exchange(other.surface_height, 0u);
            limited_range  = std::exchange(other.limited_range, true);
            num_layers     = std::exchange(other.num_layers, 0u);
            for (uint32_t i = 0; i < 2u; ++i) {
                layers[i] = other.layers[i];
                other.layers[i] = {};
            }
            num_fds = std::exchange(other.num_fds, 0u);
            for (uint32_t i = 0; i < 4u; ++i) {
                fds[i] = std::exchange(other.fds[i], -1);
            }
            owner_ref     = std::exchange(other.owner_ref, nullptr);
            owner_release = std::exchange(other.owner_release, nullptr);
        }
        return *this;
    }

    void close_fds() noexcept {
        for (uint32_t i = 0; i < num_fds && i < 4u; ++i) {
            if (fds[i] >= 0) {
                ::close(fds[i]);
                fds[i] = -1;
            }
        }
        num_fds = 0;
        for (uint32_t l = 0; l < 2u; ++l) {
            for (uint32_t p = 0; p < 4u; ++p) {
                layers[l].planes[p].fd = -1;
            }
        }
    }

    void release() noexcept {
        close_fds();
        if (owner_ref != nullptr && owner_release != nullptr) {
            owner_release(owner_ref);
        }
        owner_ref      = nullptr;
        owner_release  = nullptr;
        display_width  = 0;
        display_height = 0;
        surface_width  = 0;
        surface_height = 0;
        num_layers     = 0;
    }

    bool valid() const noexcept {
        return display_width > 0u && display_height > 0u && num_layers == 2u;
    }
};

} /* namespace bmv::host */
