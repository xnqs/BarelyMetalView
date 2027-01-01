#pragma once

#include "com_ptr.hpp"

#include <bmv/protocol.h>

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <strmif.h>

#include <cstdint>
#include <span>

namespace bmv::guest {

struct EncodedFrameInfo {
    uint32_t width         = 0;
    uint32_t height        = 0;
    uint32_t payload_bytes = 0;
    bool     is_keyframe   = false;
};

/*
 * Vendor-agnostic Windows hardware video encoder (NVIDIA NVENC, AMD AMF, Intel QSV)
 * built on D3D11 VideoProcessor (VRAM BGRA -> NV12) + Media Foundation Hardware MFT.
 * Emits low-latency Annex-B H.264 / HEVC directly into Chunk 0's inline ring (1 x 2 MiB page).
 */
class HwEncoder {
public:
    HwEncoder() = default;
    ~HwEncoder() { reset(); }

    HwEncoder(const HwEncoder &)            = delete;
    HwEncoder &operator=(const HwEncoder &) = delete;

    bool initialize(ID3D11Device *device,
                    ID3D11DeviceContext *context,
                    uint32_t width,
                    uint32_t height,
                    uint32_t refresh_mhz,
                    bmv_format_t format,
                    uint32_t bitrate_mbps,
                    uint32_t gop_frames);

    void reset() noexcept;

    uint32_t out_width() const noexcept { return out_width_; }
    uint32_t out_height() const noexcept { return out_height_; }
    uint32_t slot_bytes() const noexcept { return BMV_ENCODED_SLOT_BYTES; }
    bmv_format_t format() const noexcept { return format_; }
    ID3D11Texture2D *input_bgra_texture() const noexcept { return vp_src_tex_.get(); }

    /*
     * Runs VRAM VideoProcessor (vp_src_tex_ -> triple-buffered NV12), hardware-encodes to
     * Annex-B H.264/HEVC, and writes the bitstream into the ring. If `src_tex != vp_src_tex_`,
     * copies `src_tex` into `vp_src_tex_` first.
     */
    bool encode_to_ring(ID3D11DeviceContext *ctx,
                        ID3D11Texture2D *src_tex,
                        std::span<uint8_t *const> chunks,
                        bool inline_chunk0,
                        bool is_4k,
                        uint64_t slot_virtual_offset,
                        EncodedFrameInfo &out_info);

private:
    bool init_video_processor(ID3D11Device *device, ID3D11DeviceContext *context);
    bool init_mf_encoder(ID3D11Device *device, uint32_t refresh_mhz,
                         uint32_t bitrate_mbps, uint32_t gop_frames);
    bool configure_mft(IMFTransform *mft, uint32_t refresh_mhz,
                       uint32_t bitrate_mbps, uint32_t gop_frames);
    bool drain_output(std::span<uint8_t *const> chunks,
                      bool inline_chunk0,
                      bool is_4k,
                      uint64_t slot_virtual_offset,
                      EncodedFrameInfo &out_info);

    static bool is_annexb_keyframe(const uint8_t *data, size_t len, bmv_format_t fmt) noexcept;

    bool         mf_started_  = false;
    bool         com_inited_  = false;
    bmv_format_t format_      = BMV_FMT_NONE;
    uint32_t     out_width_   = 0;
    uint32_t     out_height_  = 0;
    uint32_t     gop_frames_  = 30;
    uint64_t     frame_index_ = 0;
    int64_t      frame_dur_hns_ = 166667; /* 100-ns units */
    bool         force_next_idr_ = true;

    /* D3D11 VideoProcessor (VRAM BGRA -> triple-buffered NV12 to avoid GPU pipeline stalls) */
    static constexpr uint32_t kNv12PoolSize = 3u;
    ComPtr<ID3D11VideoDevice>              vid_dev_;
    ComPtr<ID3D11VideoContext>             vid_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor>           vp_;
    ComPtr<ID3D11Texture2D>                vp_src_tex_;
    ComPtr<ID3D11VideoProcessorInputView>  vp_in_view_;
    ComPtr<ID3D11Texture2D>                nv12_tex_[kNv12PoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> vp_out_view_[kNv12PoolSize];
    uint32_t                               nv12_pool_idx_ = 0;
    uint32_t                               oversized_drops_ = 0;

    /* Media Foundation Hardware MFT */
    ComPtr<IMFDXGIDeviceManager>   dxgi_mgr_;
    ComPtr<IMFTransform>           mft_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<ICodecAPI>              codec_api_;
    DWORD    in_stream_id_       = 0;
    DWORD    out_stream_id_      = 0;
    bool     is_async_           = false;
    bool     mft_provides_out_   = false;
    DWORD    out_min_buf_size_   = 0;
    uint32_t pending_need_input_ = 0;
};

} /* namespace bmv::guest */
