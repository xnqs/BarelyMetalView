#pragma once

#include <d3d11.h>
#include <windows.h>

#include <cstdint>

namespace bmv::guest {

enum class NvfbcAcquireResult {
    Ok,
    Timeout,
    AccessLost
};

/*
 * Opt-in NVIDIA Framebuffer Capture (NvFBC) backend via dynamically loaded NvFBC64.dll.
 *
 * NOTE: NVIDIA officially restricts NvFBC on Windows 10/11 to Quadro / RTX Workstation /
 * GRID / vGPU cards (consumer GeForce GPUs return NVFBC_ERROR_UNSUPPORTED_PLATFORM unless
 * modified, which breaks Authenticode / HVCI / DSE stealth). When unavailable or unsupported,
 * initialize() logs a clear diagnostic and returns false so DxgiCapture falls back to DXGI.
 *
 * Build with -DBMV_NVFBC_SDK_DIR=/path/to/NVIDIA_Capture_SDK/inc to compile directly against
 * official NVIDIA Capture SDK headers; otherwise uses built-in Capture SDK 7.1 ABI structs.
 */
class NvfbcBackend {
public:
    NvfbcBackend();
    ~NvfbcBackend();

    NvfbcBackend(const NvfbcBackend &)            = delete;
    NvfbcBackend &operator=(const NvfbcBackend &) = delete;

    bool initialize(uint32_t adapter_index,
                    uint32_t expected_width,
                    uint32_t expected_height,
                    bool enable_cursor);

    void shutdown() noexcept;

    NvfbcAcquireResult acquire_to_texture(ID3D11DeviceContext *context,
                                          ID3D11Texture2D *dst_tex,
                                          uint32_t copy_width,
                                          uint32_t copy_height,
                                          uint32_t timeout_ms,
                                          uint64_t &out_timestamp_qpc);

    bool is_initialized() const noexcept;

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

} /* namespace bmv::guest */
