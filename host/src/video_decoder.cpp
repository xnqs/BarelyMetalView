#include "video_decoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
#ifdef BMV_HAVE_VAAPI_DMABUF
#include <libavutil/hwcontext_vaapi.h>
#include <libdrm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#endif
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

#ifdef BMV_HAVE_VAAPI_DMABUF
void release_avframe_ref(void *ptr) noexcept {
    if (ptr != nullptr) {
        auto *f = static_cast<AVFrame *>(ptr);
        av_frame_free(&f);
    }
}
#endif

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
    has_frame_  = false;
    frame_seq_  = 0;
    synced_     = false;
    last_seq_   = 0;
}

void VideoDecoder::reset_sync() noexcept {
    has_frame_ = false;
    synced_    = false;
    last_seq_  = 0;
    if (frame_ != nullptr) {
        av_frame_unref(frame_);
    }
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

    hw_pix_fmt_         = static_cast<int>(found_fmt);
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

bool VideoDecoder::decode_packet(const FrameOutput &encoded_in) {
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
        synced_    = false;
        has_frame_ = false;
        avcodec_flush_buffers(ctx_);
        return false;
    }

    av_frame_unref(frame_);
    const int recv = avcodec_receive_frame(ctx_, frame_);
    if (recv < 0) {
        has_frame_ = false;
        if (recv == AVERROR(EAGAIN)) {
            static bool logged_eagain = false;
            if (!logged_eagain) {
                std::fprintf(stderr,
                             "[bmv-host] Note: decoder buffered a frame (EAGAIN, has_b_frames=%d)\n",
                             ctx_->has_b_frames);
                logged_eagain = true;
            }
        }
        return false;
    }

    has_frame_ = true;
    frame_seq_ = encoded_in.desc.seq;
    return true;
}

bool VideoDecoder::has_vaapi_frame() const noexcept {
#ifdef BMV_HAVE_VAAPI_DMABUF
    return has_frame_ && frame_ != nullptr && hw_device_ctx_ != nullptr &&
           hw_pix_fmt_ == static_cast<int>(AV_PIX_FMT_VAAPI) &&
           frame_->format == AV_PIX_FMT_VAAPI;
#else
    return false;
#endif
}

bool VideoDecoder::export_vaapi_dmabuf(DmabufFrame &out_dmabuf) {
    out_dmabuf.release();
#ifndef BMV_HAVE_VAAPI_DMABUF
    return false;
#else
    if (!has_vaapi_frame()) {
        return false;
    }

    auto *dev_ctx = reinterpret_cast<AVHWDeviceContext *>(hw_device_ctx_->data);
    if (dev_ctx == nullptr || dev_ctx->hwctx == nullptr) {
        return false;
    }
    auto *va_ctx = static_cast<AVVAAPIDeviceContext *>(dev_ctx->hwctx);
    if (va_ctx->display == nullptr) {
        return false;
    }

    const VASurfaceID surface_id =
        static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(frame_->data[3]));
    if (surface_id == VA_INVALID_SURFACE) {
        return false;
    }

    VADRMPRIMESurfaceDescriptor prime{};
    const VAStatus st = vaExportSurfaceHandle(
        va_ctx->display,
        surface_id,
        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
        &prime);
    if (st != VA_STATUS_SUCCESS) {
        return false;
    }

    /* Transfer FD ownership into RAII DmabufFrame immediately so early returns never leak FDs */
    const uint32_t obj_count = (prime.num_objects <= 4u) ? prime.num_objects : 4u;
    out_dmabuf.num_fds = obj_count;
    for (uint32_t i = 0; i < obj_count; ++i) {
        out_dmabuf.fds[i] = prime.objects[i].fd;
    }

    if (prime.num_layers != 2u || prime.width == 0u || prime.height == 0u ||
        frame_->width <= 0 || frame_->height <= 0) {
        out_dmabuf.release();
        return false;
    }

    /* Expect NV12 separate layers: Layer 0 = R8 (Y), Layer 1 = GR88 (UV) */
    if (prime.layers[0].drm_format != DRM_FORMAT_R8 ||
        prime.layers[1].drm_format != DRM_FORMAT_GR88) {
        out_dmabuf.release();
        return false;
    }

    out_dmabuf.display_width  = static_cast<uint32_t>(frame_->width);
    out_dmabuf.display_height = static_cast<uint32_t>(frame_->height);
    out_dmabuf.surface_width  = prime.width;
    out_dmabuf.surface_height = prime.height;
    out_dmabuf.limited_range  = (frame_->color_range != AVCOL_RANGE_JPEG);
    out_dmabuf.num_layers     = 2u;

    for (uint32_t l = 0; l < 2u; ++l) {
        const auto &src_layer = prime.layers[l];
        if (src_layer.num_planes == 0u || src_layer.num_planes > 4u) {
            out_dmabuf.release();
            return false;
        }
        auto &dst_layer      = out_dmabuf.layers[l];
        dst_layer.drm_format = src_layer.drm_format;
        dst_layer.width      = (l == 0u) ? prime.width : (prime.width / 2u);
        dst_layer.height     = (l == 0u) ? prime.height : (prime.height / 2u);
        dst_layer.num_planes = src_layer.num_planes;

        for (uint32_t p = 0; p < src_layer.num_planes; ++p) {
            const uint32_t oidx = src_layer.object_index[p];
            if (oidx >= obj_count || prime.objects[oidx].fd < 0) {
                out_dmabuf.release();
                return false;
            }
            auto &dp    = dst_layer.planes[p];
            dp.fd       = prime.objects[oidx].fd;
            dp.offset   = src_layer.offset[p];
            dp.pitch    = src_layer.pitch[p];
            dp.modifier = prime.objects[oidx].drm_format_modifier;
            dp.has_mod  = (dp.modifier != DRM_FORMAT_MOD_INVALID);
        }
    }

    /* Hold a reference to the AVFrame so FFmpeg's VA-API pool won't recycle this surface while GL samples it */
    AVFrame *ref = av_frame_clone(frame_);
    if (ref == nullptr) {
        out_dmabuf.release();
        return false;
    }
    out_dmabuf.owner_ref     = ref;
    out_dmabuf.owner_release = release_avframe_ref;
    return true;
#endif
}

bool VideoDecoder::download_to_cpu(FrameOutput &decoded_out, bool &out_limited_range) {
    decoded_out.updated = false;
    if (!has_frame_ || frame_ == nullptr) {
        return false;
    }

    const AVFrame *src = frame_;
    if (hw_pix_fmt_ != AV_PIX_FMT_NONE && frame_->format == hw_pix_fmt_) {
        av_frame_unref(sw_frame_);
        sw_frame_->format = AV_PIX_FMT_NV12;
        if (av_hwframe_transfer_data(sw_frame_, frame_, 0) < 0) {
            return false;
        }
        sw_frame_->color_range = frame_->color_range;
        src = sw_frame_;
    }

    if (src->format != AV_PIX_FMT_NV12 &&
        src->format != AV_PIX_FMT_YUV420P &&
        src->format != AV_PIX_FMT_YUVJ420P) {
        return false;
    }

    out_limited_range = (src->color_range != AVCOL_RANGE_JPEG &&
                         src->format != AV_PIX_FMT_YUVJ420P);
    copy_nv12_planes(src, decoded_out);
    decoded_out.desc.seq = frame_seq_;
    return true;
}

} /* namespace bmv::host */
