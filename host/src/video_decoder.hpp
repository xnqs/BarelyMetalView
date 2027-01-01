#pragma once

#include "dmabuf_frame.hpp"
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
 * automatic multi-threaded CPU fallback).
 *
 * Supports both:
 *  - Zero-copy VA-API DRM PRIME export (`export_vaapi_dmabuf()`) -> OpenGL EGLImage
 *  - CPU NV12 readback fallback (`download_to_cpu()`) -> OpenGL PBO upload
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
     * Decodes an encoded `FrameOutput` (H264_ANNEXB or HEVC_ANNEXB) into the decoder's
     * internal latest `AVFrame` without performing any GPU->CPU transfer yet.
     * Automatically gates on IDR keyframes after attach or sequence discontinuities.
     */
    bool decode_packet(const FrameOutput &encoded_in);

    /* True when the latest decoded frame is a live VA-API hardware surface. */
    bool has_vaapi_frame() const noexcept;

    /*
     * Zero-copy export of the latest VA-API decoded frame as DRM PRIME DMA-BUF descriptors.
     * Returns false if unavailable or unsupported (caller falls back to download_to_cpu()).
     */
    bool export_vaapi_dmabuf(DmabufFrame &out_dmabuf);

    /*
     * Downloads (if HW) and packs the latest decoded frame into `decoded_out` (RAW_NV12).
     */
    bool download_to_cpu(FrameOutput &decoded_out, bool &out_limited_range);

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

    bool            has_frame_       = false;
    uint64_t        frame_seq_       = 0;
    bool            synced_          = false;
    uint64_t        last_seq_        = 0;
    uint64_t        keyframe_drops_  = 0;
};

} /* namespace bmv::host */
