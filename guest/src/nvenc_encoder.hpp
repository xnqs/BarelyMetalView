#pragma once

#include "com_ptr.hpp"

#include <bmv/protocol.h>

#include <d3d11.h>
#include <windows.h>

#include <cstdint>
#include <span>

namespace bmv::guest {

struct EncodedFrameInfo;

/*
 * Direct native NVIDIA NVENC hardware encoder via dynamically loaded nvEncodeAPI64.dll.
 *
 * - Feeds DXGI's DXGI_FORMAT_B8G8R8A8_UNORM texture directly (NV_ENC_BUFFER_FORMAT_ARGB)
 *   so BGRA -> Studio BT.709 YUV runs inside NVENC silicon with ZERO ID3D11VideoProcessor pass.
 * - Uses NV_ENC_PRESET_P1..P7 (default P3) + NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, 0 B-frames,
 *   tight VBV, and Cyclic Intra-Refresh (CIR) + periodic attach IDRs into Chunk 0's 2 MiB inline ring.
 * - Zero static DLL imports (dynamically loaded from System32).
 */
class NvencEncoder {
public:
    NvencEncoder();
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder &)            = delete;
    NvencEncoder &operator=(const NvencEncoder &) = delete;

    bool initialize(ID3D11Device *device,
                    uint32_t width,
                    uint32_t height,
                    uint32_t refresh_mhz,
                    bmv_format_t format,
                    uint32_t bitrate_mbps,
                    uint32_t gop_frames,
                    bool enable_intra_refresh,
                    uint32_t preset_level = 3);

    void reset() noexcept;
    void force_keyframe() noexcept;

    bool is_initialized() const noexcept;
    ID3D11Texture2D *input_bgra_texture() const noexcept;

    bool encode_to_ring(ID3D11DeviceContext *ctx,
                        ID3D11Texture2D *src_tex,
                        std::span<uint8_t *const> chunks,
                        bool inline_chunk0,
                        bool is_4k,
                        uint64_t slot_virtual_offset,
                        EncodedFrameInfo &out_info);

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

} /* namespace bmv::guest */
