#pragma once

#include "frame_reader.hpp"

#include <bmv/protocol.h>

#include <cstdint>

extern "C" {
struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
}

namespace bmv::host {

/*
 * Low-latency H.264 / HEVC Annex-B hardware decoder (FFmpeg + VA-API / CUDA, with
 * automatic multi-threaded CPU fallback). Outputs tightly-packed NV12 frames directly
 * consumable by Renderer::upload_frame().
 */
class VideoDecoder {
public:
    VideoDecoder() = default;
    ~VideoDecoder() { shutdown(); }

    VideoDecoder(const VideoDecoder &)            = delete;
    VideoDecoder &operator=(const VideoDecoder &) = delete;

    bool initialize(bmv_format_t codec_fmt, bool force_software = false);
    void shutdown() noexcept;
    void reset_sync() noexcept;

    /*
     * Decodes an encoded `FrameOutput` (H264_ANNEXB or HEVC_ANNEXB) into `decoded_out`
     * (RAW_NV12). Returns true when a new clean decoded frame is ready for upload.
     * Automatically gates on IDR keyframes after attach or sequence discontinuities.
     */
    bool decode(const FrameOutput &encoded_in,
                FrameOutput &decoded_out,
                bool &out_limited_range);

    bmv_format_t active_codec() const noexcept { return codec_fmt_; }
    bool is_hardware() const noexcept { return hw_device_ctx_ != nullptr; }
    uint64_t keyframe_drops() const noexcept { return keyframe_drops_; }

private:
    bool try_init_hw(int av_hw_type, const char *label);

    bmv_format_t    codec_fmt_       = BMV_FMT_NONE;
    AVCodecContext *ctx_             = nullptr;
    AVBufferRef    *hw_device_ctx_   = nullptr;
    AVFrame        *frame_           = nullptr;
    AVFrame        *sw_frame_        = nullptr;
    AVPacket       *pkt_             = nullptr;
    int             hw_pix_fmt_      = -1;

    bool            synced_          = false;
    uint64_t        last_seq_        = 0;
    uint64_t        keyframe_drops_  = 0;
};

} /* namespace bmv::host */
