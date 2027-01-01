#include "video_decoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

#include <cstdio>
#include <cstring>

namespace bmv::host {

namespace {

enum AVPixelFormat select_hw_pix_fmt(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts) {
    const auto want = static_cast<enum AVPixelFormat>(
        reinterpret_cast<intptr_t>(ctx->opaque));
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == want) {
            return *p;
        }
    }
    return pix_fmts[0];
}

void copy_nv12_planes(const AVFrame *src, FrameOutput &dst) {
    const uint32_t w = static_cast<uint32_t>(src->width);
    const uint32_t h = static_cast<uint32_t>(src->height);
    const uint32_t y_bytes  = w * h;
    const uint32_t uv_bytes = w * (h / 2u);
    const uint32_t total    = y_bytes + uv_bytes;

    dst.pixels.resize(total);
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(dst.pixels.data() + static_cast<size_t>(row) * w,
                    src->data[0] + static_cast<size_t>(row) * static_cast<size_t>(src->linesize[0]),
                    w);
    }

    uint8_t *uv_dst = dst.pixels.data() + y_bytes;
    if (src->format == AV_PIX_FMT_NV12) {
        for (uint32_t row = 0; row < h / 2u; ++row) {
            std::memcpy(uv_dst + static_cast<size_t>(row) * w,
                        src->data[1] + static_cast<size_t>(row) * static_cast<size_t>(src->linesize[1]),
                        w);
        }
    } else if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
        /* Interleave planar U + V -> NV12 UV plane */
        const uint32_t cw = w / 2u;
        const uint32_t ch = h / 2u;
        for (uint32_t row = 0; row < ch; ++row) {
            const uint8_t *u_row = src->data[1] + static_cast<size_t>(row) * static_cast<size_t>(src->linesize[1]);
            const uint8_t *v_row = src->data[2] + static_cast<size_t>(row) * static_cast<size_t>(src->linesize[2]);
            uint8_t *out_row = uv_dst + static_cast<size_t>(row) * w;
            for (uint32_t x = 0; x < cw; ++x) {
                out_row[x * 2u + 0u] = u_row[x];
                out_row[x * 2u + 1u] = v_row[x];
            }
        }
    }

    dst.desc               = {};
    dst.desc.width         = w;
    dst.desc.height        = h;
    dst.desc.stride_y      = w;
    dst.desc.stride_uv     = w;
    dst.desc.uv_offset     = y_bytes;
    dst.desc.payload_bytes = total;
    dst.desc.format        = BMV_FMT_RAW_NV12;
    dst.updated            = true;
}

} /* namespace */

void VideoDecoder::shutdown() noexcept {
    if (pkt_ != nullptr) {
        av_packet_free(&pkt_);
    }
    if (sw_frame_ != nullptr) {
        av_frame_free(&sw_frame_);
    }
    if (frame_ != nullptr) {
        av_frame_free(&frame_);
    }
    if (ctx_ != nullptr) {
        avcodec_free_context(&ctx_);
    }
    if (hw_device_ctx_ != nullptr) {
        av_buffer_unref(&hw_device_ctx_);
    }
    codec_fmt_  = BMV_FMT_NONE;
    hw_pix_fmt_ = AV_PIX_FMT_NONE;
    synced_     = false;
    last_seq_   = 0;
}

void VideoDecoder::reset_sync() noexcept {
    synced_   = false;
    last_seq_ = 0;
    if (ctx_ != nullptr) {
        avcodec_flush_buffers(ctx_);
    }
}

bool VideoDecoder::try_init_hw(int av_hw_type, const char *label) {
    const auto hw_type = static_cast<enum AVHWDeviceType>(av_hw_type);
    const AVCodec *codec = ctx_->codec;

    enum AVPixelFormat found_fmt = AV_PIX_FMT_NONE;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (cfg == nullptr) {
            break;
        }
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
            cfg->device_type == hw_type) {
            found_fmt = cfg->pix_fmt;
            break;
        }
    }
    if (found_fmt == AV_PIX_FMT_NONE) {
        return false;
    }

    bool created = (av_hwdevice_ctx_create(&hw_device_ctx_, hw_type, nullptr, nullptr, 0) >= 0);
    if (!created && hw_type == AV_HWDEVICE_TYPE_VAAPI) {
        const char *drm_nodes[2] = {"/dev/dri/renderD128", "/dev/dri/renderD129"};
        for (const char *node : drm_nodes) {
            if (av_hwdevice_ctx_create(&hw_device_ctx_, hw_type, node, nullptr, 0) >= 0) {
                created = true;
                break;
            }
        }
    }
    if (!created) {
        return false;
    }

    hw_pix_fmt_        = static_cast<int>(found_fmt);
    ctx_->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
    ctx_->opaque        = reinterpret_cast<void *>(static_cast<intptr_t>(found_fmt));
    ctx_->get_format    = select_hw_pix_fmt;
    std::printf("[bmv-host] Hardware video decode active (%s: %s)\n",
                label, codec_fmt_ == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264");
    return true;
}

bool VideoDecoder::initialize(bmv_format_t codec_fmt, bool force_software) {
    if (codec_fmt_ == codec_fmt && ctx_ != nullptr) {
        return true;
    }
    shutdown();

    const enum AVCodecID cid =
        (codec_fmt == BMV_FMT_HEVC_ANNEXB) ? AV_CODEC_ID_HEVC :
        (codec_fmt == BMV_FMT_H264_ANNEXB) ? AV_CODEC_ID_H264 : AV_CODEC_ID_NONE;
    if (cid == AV_CODEC_ID_NONE) {
        return false;
    }

    const AVCodec *codec = avcodec_find_decoder(cid);
    if (codec == nullptr) {
        std::fprintf(stderr, "[bmv-host] FFmpeg decoder not found for codec %u\n",
                     static_cast<unsigned>(codec_fmt));
        return false;
    }

    ctx_ = avcodec_alloc_context3(codec);
    if (ctx_ == nullptr) {
        return false;
    }

    codec_fmt_  = codec_fmt;
    hw_pix_fmt_ = AV_PIX_FMT_NONE;

    ctx_->flags  |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

    bool hw_ok = false;
    if (!force_software) {
        hw_ok = try_init_hw(AV_HWDEVICE_TYPE_VAAPI, "VA-API") ||
                try_init_hw(AV_HWDEVICE_TYPE_CUDA, "NVDEC");
    }
    if (!hw_ok) {
        ctx_->thread_count = 4;
        ctx_->thread_type  = FF_THREAD_SLICE; /* slice threading keeps 0-frame delay */
        std::printf("[bmv-host] Software low-latency video decode active (%s)\n",
                    codec_fmt_ == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264");
    }

    if (avcodec_open2(ctx_, codec, nullptr) < 0) {
        std::fprintf(stderr, "[bmv-host] avcodec_open2 failed\n");
        shutdown();
        return false;
    }

    frame_    = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    pkt_      = av_packet_alloc();
    if (frame_ == nullptr || sw_frame_ == nullptr || pkt_ == nullptr) {
        shutdown();
        return false;
    }
    return true;
}

bool VideoDecoder::decode(const FrameOutput &encoded_in,
                          FrameOutput &decoded_out,
                          bool &out_limited_range) {
    decoded_out.updated = false;
    if (ctx_ == nullptr || encoded_in.desc.payload_bytes == 0u) {
        return false;
    }

    const bool is_keyframe = (encoded_in.desc.flags & BMV_SLOT_FLAG_KEYFRAME) != 0u;
    const bool seq_gap     = synced_ && (encoded_in.desc.seq != last_seq_ + 1u);

    if (!synced_ || seq_gap) {
        if (!is_keyframe) {
            /* Wait cleanly for the next IDR keyframe rather than feeding an orphaned P-frame */
            ++keyframe_drops_;
            return false;
        }
        if (seq_gap) {
            avcodec_flush_buffers(ctx_);
        }
        synced_ = true;
    }
    last_seq_ = encoded_in.desc.seq;

    av_packet_unref(pkt_);
    pkt_->data = const_cast<uint8_t *>(encoded_in.pixels.data());
    pkt_->size = static_cast<int>(encoded_in.desc.payload_bytes);

    if (avcodec_send_packet(ctx_, pkt_) < 0) {
        synced_ = false;
        avcodec_flush_buffers(ctx_);
        return false;
    }

    const int recv = avcodec_receive_frame(ctx_, frame_);
    if (recv < 0) {
        return false;
    }

    const AVFrame *src = frame_;
    if (hw_pix_fmt_ != AV_PIX_FMT_NONE && frame_->format == hw_pix_fmt_) {
        av_frame_unref(sw_frame_);
        sw_frame_->format = AV_PIX_FMT_NV12;
        if (av_hwframe_transfer_data(sw_frame_, frame_, 0) < 0) {
            av_frame_unref(frame_);
            return false;
        }
        sw_frame_->color_range = frame_->color_range;
        src = sw_frame_;
    }

    if (src->format != AV_PIX_FMT_NV12 &&
        src->format != AV_PIX_FMT_YUV420P &&
        src->format != AV_PIX_FMT_YUVJ420P) {
        av_frame_unref(frame_);
        return false;
    }

    out_limited_range = (src->color_range != AVCOL_RANGE_JPEG &&
                         src->format != AV_PIX_FMT_YUVJ420P);
    copy_nv12_planes(src, decoded_out);
    decoded_out.desc.seq = encoded_in.desc.seq;

    av_frame_unref(frame_);
    return true;
}

} /* namespace bmv::host */
