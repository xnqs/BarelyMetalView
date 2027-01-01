#pragma once

#include "amf_encoder.hpp"
#include "com_ptr.hpp"
#include "nvenc_encoder.hpp"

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

enum class EncoderBackend {
    Auto,            /* Auto-select native NVENC (NVIDIA) or AMF (AMD), fallback to Media Foundation MFT */
    Nvenc,           /* Prefer native NVIDIA nvEncodeAPI64.dll (fallback to MF MFT) */
    Amf,             /* Prefer native AMD amfrt64.dll (fallback to MF MFT) */
    MediaFoundation  /* Force D3D11 VideoProcessor + Media Foundation HW MFT */
};

struct EncodedFrameInfo {
    uint32_t width         = 0;
    uint32_t height        = 0;
    uint32_t payload_bytes = 0;
    bool     is_keyframe   = false;
};

/*
 * Hardware video encoder facade supporting:
 * - Direct native NVIDIA NVENC (nvEncodeAPI64.dll, direct BGRA input, zero VideoProcessorBlt, CIR)
 * - Direct native AMD AMF (amfrt64.dll, direct BGRA input, zero VideoProcessorBlt, CIR)
 * - Vendor-agnostic fallback via D3D11 VideoProcessor (BGRA -> NV12) + Media Foundation HW MFT (Intel QSV, etc.)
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
                    uint32_t gop_frames,
                    EncoderBackend backend = EncoderBackend::Auto,
                    bool enable_intra_refresh = true,
                    uint32_t preset_level = 3);

    void reset() noexcept;
    void force_keyframe() noexcept {
        if (active_backend_ == EncoderBackend::Nvenc) {
            nvenc_.force_keyframe();
        } else if (active_backend_ == EncoderBackend::Amf) {
            amf_.force_keyframe();
        } else {
            force_next_idr_ = true;
        }
    }

    uint32_t out_width() const noexcept { return out_width_; }
    uint32_t out_height() const noexcept { return out_height_; }
    uint32_t slot_bytes() const noexcept { return BMV_ENCODED_SLOT_BYTES; }
    bmv_format_t format() const noexcept { return format_; }
    EncoderBackend active_backend() const noexcept { return active_backend_; }
    ID3D11Texture2D *input_bgra_texture() const noexcept {
        if (active_backend_ == EncoderBackend::Nvenc) {
            return nvenc_.input_bgra_texture();
        }
        if (active_backend_ == EncoderBackend::Amf) {
            return amf_.input_bgra_texture();
        }
        return vp_src_tex_.get();
    }

    /*
     * Hardware-encodes `src_tex` (BGRA) to Annex-B H.264/HEVC directly into the ring.
     * Native NVENC/AMF feed BGRA straight into encoder silicon; MF MFT runs VideoProcessorBlt first.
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

    EncoderBackend active_backend_ = EncoderBackend::MediaFoundation;
    NvencEncoder   nvenc_;
    AmfEncoder     amf_;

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
