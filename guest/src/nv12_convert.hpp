#pragma once

#include "com_ptr.hpp"

#include <bmv/protocol.h>

#include <d3d11.h>

#include <cstdint>
#include <span>

namespace bmv::guest {

struct ExtractedFrameInfo {
    uint32_t width         = 0;
    uint32_t height        = 0;
    uint32_t stride_y      = 0;
    uint32_t stride_uv     = 0;
    uint32_t uv_offset     = 0;
    uint32_t payload_bytes = 0;
};

/*
 * Vendor-agnostic D3D11 frame extractor supporting:
 *   - BMV_FMT_RAW_BGRA: direct GPU -> staging readback (4:4:4 crisp text)
 *   - BMV_FMT_RAW_NV12: D3D11 cs_5_0 compute shader (full-range BT.709) -> staging readback
 * Works identically on NVIDIA, AMD, and Intel GPUs.
 */
class FrameConverter {
public:
    FrameConverter() = default;
    ~FrameConverter() = default;

    FrameConverter(const FrameConverter &)            = delete;
    FrameConverter &operator=(const FrameConverter &) = delete;

    bool initialize(ID3D11Device *device,
                    uint32_t width,
                    uint32_t height,
                    bmv_format_t format);

    void reset() noexcept;

    uint32_t out_width() const noexcept { return out_width_; }
    uint32_t out_height() const noexcept { return out_height_; }
    uint32_t slot_bytes() const noexcept { return slot_bytes_; }
    bmv_format_t format() const noexcept { return format_; }

    /*
     * Converts/copies `src_tex` (DXGI_FORMAT_B8G8R8A8_UNORM) and writes tightly-packed
     * planes into the ring at `slot_virtual_offset`.
     */
    bool extract_to_ring(ID3D11DeviceContext *ctx,
                         ID3D11Texture2D *src_tex,
                         std::span<uint8_t *const> chunks,
                         bool is_4k,
                         uint64_t slot_virtual_offset,
                         ExtractedFrameInfo &out_info);

private:
    bool init_bgra(ID3D11Device *device);
    bool init_nv12(ID3D11Device *device);

    bmv_format_t format_ = BMV_FMT_NONE;
    uint32_t out_width_  = 0;
    uint32_t out_height_ = 0;
    uint32_t slot_bytes_ = 0;

    /* BGRA staging texture */
    ComPtr<ID3D11Texture2D> bgra_staging_;

    /* NV12 compute pipeline resources */
    ComPtr<ID3D11Texture2D>           src_srv_tex_;
    ComPtr<ID3D11ShaderResourceView>  src_srv_;
    ComPtr<ID3D11Texture2D>           y_uav_tex_;
    ComPtr<ID3D11UnorderedAccessView> y_uav_;
    ComPtr<ID3D11Texture2D>           uv_uav_tex_;
    ComPtr<ID3D11UnorderedAccessView> uv_uav_;
    ComPtr<ID3D11Texture2D>           y_staging_;
    ComPtr<ID3D11Texture2D>           uv_staging_;
    ComPtr<ID3D11ComputeShader>       cs_bgra_to_nv12_;
    ComPtr<ID3D11Buffer>              cs_params_;
};

} /* namespace bmv::guest */
