#pragma once

#include <d3d11.h>
#include <windows.h>

#include <cstdint>

namespace bmv::guest {

enum class WgcAcquireResult {
    Ok,
    Timeout,
    AccessLost
};

/*
 * Windows.Graphics.Capture (WGC) free-threaded monitor capture backend.
 *
 * Uses CreateFreeThreaded() (Win10 1903+ / Win11) with dynamically loaded WinRT
 * entry points (combase.dll + d3d11.dll) so bmv-guest.exe adds zero static WinRT
 * DLL imports. Works across NVIDIA, AMD, and Intel GPUs without DXGI OutputDuplication.
 */
class WgcBackend {
public:
    WgcBackend();
    ~WgcBackend();

    WgcBackend(const WgcBackend &)            = delete;
    WgcBackend &operator=(const WgcBackend &) = delete;

    bool initialize(ID3D11Device *device,
                    HMONITOR monitor,
                    bool enable_cursor,
                    uint32_t &out_width,
                    uint32_t &out_height);

    void shutdown() noexcept;

    WgcAcquireResult acquire_to_texture(ID3D11DeviceContext *context,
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
