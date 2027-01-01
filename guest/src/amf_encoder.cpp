#include "amf_encoder.hpp"
#include "hw_encoder.hpp"

#include <bmv/seqlock.hpp>

#include <components/VideoEncoderHEVC.h>
#include <components/VideoEncoderVCE.h>
#include <core/Factory.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace bmv::guest {

namespace {

template <typename Fn>
Fn load_proc(HMODULE mod, const char *name) noexcept {
    if (mod == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(reinterpret_cast<uintptr_t>(GetProcAddress(mod, name)));
}

bool is_annexb_keyframe_bytes(const uint8_t *data, size_t len, bmv_format_t fmt) noexcept {
    if (data == nullptr || len < 5u) {
        return false;
    }
    for (size_t i = 0; i + 4u < len; ++i) {
        size_t nal_off = 0;
        if (data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u) {
            nal_off = i + 3u;
        } else if (data[i] == 0u && data[i + 1u] == 0u &&
                   data[i + 2u] == 0u && data[i + 3u] == 1u) {
            nal_off = i + 4u;
        } else {
            continue;
        }
        if (nal_off >= len) {
            break;
        }
        if (fmt == BMV_FMT_H264_ANNEXB) {
            const uint8_t nal_type = data[nal_off] & 0x1Fu;
            if (nal_type == 5u) {
                return true;
            }
        } else if (fmt == BMV_FMT_HEVC_ANNEXB) {
            const uint8_t nal_type = (data[nal_off] >> 1u) & 0x3Fu;
            if (nal_type >= 19u && nal_type <= 21u) {
                return true;
            }
        }
    }
    return false;
}

} /* namespace */

struct AmfEncoder::Impl {
    HMODULE                 dll             = nullptr;
    amf::AMFFactory        *factory         = nullptr;
    amf::AMFContextPtr      context;
    amf::AMFComponentPtr    encoder;
    ComPtr<ID3D11Texture2D> input_tex;

    bmv_format_t            format          = BMV_FMT_NONE;
    uint32_t                width           = 0;
    uint32_t                height          = 0;
    uint32_t                idr_interval    = 60;
    uint64_t                frame_index     = 0;
    int64_t                 frame_dur_hns   = 166667;
    bool                    force_next_idr  = true;
    bool                    cir_active      = false;
    uint32_t                oversized_drops = 0;
};

AmfEncoder::AmfEncoder() : impl_(new Impl()) {}

AmfEncoder::~AmfEncoder() {
    reset();
    delete impl_;
    impl_ = nullptr;
}

bool AmfEncoder::is_initialized() const noexcept {
    return impl_ != nullptr && impl_->encoder != nullptr && static_cast<bool>(impl_->input_tex);
}

void AmfEncoder::force_keyframe() noexcept {
    if (impl_ != nullptr) {
        impl_->force_next_idr = true;
    }
}

ID3D11Texture2D *AmfEncoder::input_bgra_texture() const noexcept {
    return (impl_ != nullptr) ? impl_->input_tex.get() : nullptr;
}

void AmfEncoder::reset() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->encoder != nullptr) {
        impl_->encoder->Terminate();
        impl_->encoder.Release();
    }
    if (impl_->context != nullptr) {
        impl_->context->Terminate();
        impl_->context.Release();
    }
    impl_->input_tex.reset();
    impl_->factory = nullptr;
    if (impl_->dll != nullptr) {
        FreeLibrary(impl_->dll);
        impl_->dll = nullptr;
    }
    impl_->format          = BMV_FMT_NONE;
    impl_->width           = 0;
    impl_->height          = 0;
    impl_->frame_index     = 0;
    impl_->force_next_idr  = true;
    impl_->cir_active      = false;
    impl_->oversized_drops = 0;
}

bool AmfEncoder::initialize(ID3D11Device *device,
                            uint32_t width,
                            uint32_t height,
                            uint32_t refresh_mhz,
                            bmv_format_t format,
                            uint32_t bitrate_mbps,
                            uint32_t gop_frames,
                            bool enable_intra_refresh,
                            uint32_t preset_level) {
    reset();
    if (device == nullptr ||
        (format != BMV_FMT_H264_ANNEXB && format != BMV_FMT_HEVC_ANNEXB)) {
        return false;
    }

    impl_->dll = LoadLibraryW(L"amfrt64.dll");
    if (impl_->dll == nullptr) {
        return false;
    }

    auto *fn_init = load_proc<AMFInit_Fn>(impl_->dll, AMF_INIT_FUNCTION_NAME);
    if (fn_init == nullptr) {
        reset();
        return false;
    }

    AMF_RESULT res = fn_init(AMF_FULL_VERSION, &impl_->factory);
    if (res != AMF_OK || impl_->factory == nullptr) {
        std::fprintf(stderr, "[bmv-guest] AMFInit failed (%d)\n", static_cast<int>(res));
        reset();
        return false;
    }

    res = impl_->factory->CreateContext(&impl_->context);
    if (res != AMF_OK || impl_->context == nullptr) {
        reset();
        return false;
    }

    res = impl_->context->InitDX11(device, amf::AMF_DX11_0);
    if (res != AMF_OK) {
        std::fprintf(stderr, "[bmv-guest] AMFContext::InitDX11 failed (%d)\n", static_cast<int>(res));
        reset();
        return false;
    }

    const wchar_t *comp_id = (format == BMV_FMT_HEVC_ANNEXB)
        ? AMFVideoEncoder_HEVC
        : AMFVideoEncoderVCE_AVC;
    res = impl_->factory->CreateComponent(impl_->context, comp_id, &impl_->encoder);
    if (res != AMF_OK || impl_->encoder == nullptr) {
        std::fprintf(stderr, "[bmv-guest] AMF CreateComponent(%s) failed (%d)\n",
                     format == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "AVC", static_cast<int>(res));
        reset();
        return false;
    }

    const uint32_t fps_num      = std::clamp<uint32_t>((refresh_mhz + 500u) / 1000u, 30u, 240u);
    const uint32_t p_lvl        = std::clamp<uint32_t>(preset_level, 1u, 7u);
    const int64_t  bitrate_bps  = static_cast<int64_t>(std::clamp<uint32_t>(bitrate_mbps, 5u, 150u)) * 1000000;
    const int64_t  vbv_bits     = static_cast<int64_t>(std::clamp<uint32_t>(
        (static_cast<uint32_t>(bitrate_bps) / fps_num) * 2u, 160000u * 8u, 260000u * 8u));
    const int64_t  max_au_bits  = static_cast<int64_t>(BMV_ENCODED_SLOT_BYTES) * 8;
    const uint32_t safe_gop     = std::max<uint32_t>(gop_frames, 15u);

    auto &enc = impl_->encoder;
    if (format == BMV_FMT_HEVC_ANNEXB) {
        const amf_int64 hevc_preset =
            (p_lvl <= 2u) ? static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED) :
            (p_lvl <= 5u) ? static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED) :
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_QUALITY);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, hevc_preset);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE,
                               AMFConstructSize(static_cast<amf_int32>(width), static_cast<amf_int32>(height)));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE,
                               AMFConstructRate(fps_num, 1u));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, bitrate_bps);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, bitrate_bps);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv_bits);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_AU_SIZE, max_au_bits);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE,
                               static_cast<amf_int64>(enable_intra_refresh ? 0 : safe_gop));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR,
                               static_cast<amf_int64>(enable_intra_refresh ? 0 : 1));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, static_cast<amf_int64>(50));
        /* Full-range BGRA input -> Studio BT.709 output matching host VA-API */
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_FULL_RANGE_COLOR, true);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                               static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                               static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                               static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_MATRIX_COEFF,
                               static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
        if (enable_intra_refresh) {
            const uint32_t ctbs_x   = (width + 63u) / 64u;
            const uint32_t ctbs_y   = (height + 63u) / 64u;
            const uint32_t per_slot = std::max<uint32_t>((ctbs_x * ctbs_y) / 15u, 1u);
            if (enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT,
                                 static_cast<amf_int64>(per_slot)) == AMF_OK) {
                impl_->cir_active = true;
            }
        }
    } else {
        const amf_int64 avc_preset =
            (p_lvl <= 2u) ? static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED) :
            (p_lvl <= 5u) ? static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED) :
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_QUALITY);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_USAGE,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_PROFILE,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_PROFILE_MAIN));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, avc_preset);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE,
                               AMFConstructSize(static_cast<amf_int32>(width), static_cast<amf_int32>(height)));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE,
                               AMFConstructRate(fps_num, 1u));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                               static_cast<amf_int64>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, bitrate_bps);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, bitrate_bps);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv_bits);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_MAX_AU_SIZE, max_au_bits);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, static_cast<amf_int64>(0));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD,
                               static_cast<amf_int64>(enable_intra_refresh ? 0 : safe_gop));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, static_cast<amf_int64>(50));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_INPUT_FULL_RANGE_COLOR, true);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, false);
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE,
                               static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES,
                               static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC,
                               static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
        (void)enc->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_MATRIX_COEFF,
                               static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
        if (enable_intra_refresh) {
            const uint32_t mbs_x    = (width + 15u) / 16u;
            const uint32_t mbs_y    = (height + 15u) / 16u;
            const uint32_t per_slot = std::max<uint32_t>((mbs_x * mbs_y) / 15u, 1u);
            if (enc->SetProperty(AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT,
                                 static_cast<amf_int64>(per_slot)) == AMF_OK) {
                impl_->cir_active = true;
            }
        }
    }

    res = enc->Init(amf::AMF_SURFACE_BGRA,
                    static_cast<amf_int32>(width),
                    static_cast<amf_int32>(height));
    if (res != AMF_OK) {
        std::fprintf(stderr, "[bmv-guest] AMF encoder Init(BGRA) failed (%d)\n",
                     static_cast<int>(res));
        reset();
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, impl_->input_tex.put()))) {
        std::fprintf(stderr, "[bmv-guest] Native AMF CreateTexture2D(BGRA) failed\n");
        reset();
        return false;
    }

    impl_->format        = format;
    impl_->width         = width;
    impl_->height        = height;
    impl_->idr_interval  = impl_->cir_active ? std::max<uint32_t>(safe_gop * 2u, 60u) : safe_gop;
    impl_->frame_dur_hns = INT64_C(10000000) / static_cast<int64_t>(fps_num);
    impl_->frame_index   = 0;
    impl_->force_next_idr = true;

    std::printf("[bmv-guest] Hardware encoder: Native AMD AMF (%s, direct BGRA, ULTRA_LOW_LATENCY, %u Mbps, CIR=%s, attach-IDR=%u)\n",
                format == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264",
                bitrate_mbps,
                impl_->cir_active ? "on" : "off",
                impl_->idr_interval);
    return true;
}

bool AmfEncoder::encode_to_ring(ID3D11DeviceContext *ctx,
                                ID3D11Texture2D *src_tex,
                                std::span<uint8_t *const> chunks,
                                bool inline_chunk0,
                                bool is_4k,
                                uint64_t slot_virtual_offset,
                                EncodedFrameInfo &out_info) {
    if (!is_initialized() || ctx == nullptr || src_tex == nullptr) {
        return false;
    }

    if (src_tex != impl_->input_tex.get()) {
        D3D11_BOX box{};
        box.left   = 0;
        box.top    = 0;
        box.front  = 0;
        box.right  = impl_->width;
        box.bottom = impl_->height;
        box.back   = 1;
        ctx->CopySubresourceRegion(impl_->input_tex.get(), 0, 0, 0, 0, src_tex, 0, &box);
    }

    amf::AMFSurfacePtr surface;
    AMF_RESULT res = impl_->context->CreateSurfaceFromDX11Native(
        impl_->input_tex.get(), &surface, nullptr);
    if (res != AMF_OK || surface == nullptr) {
        return false;
    }

    surface->SetPts(static_cast<amf_pts>(impl_->frame_index) * impl_->frame_dur_hns);
    surface->SetDuration(impl_->frame_dur_hns);

    const bool want_idr = impl_->force_next_idr ||
                          (impl_->idr_interval > 0u && (impl_->frame_index % impl_->idr_interval) == 0u);
    if (want_idr) {
        if (impl_->format == BMV_FMT_HEVC_ANNEXB) {
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                       static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR));
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
        } else {
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                       static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR));
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
        }
    }

    for (int tries = 0; tries < 4; ++tries) {
        res = impl_->encoder->SubmitInput(surface);
        if (res != AMF_INPUT_FULL) {
            break;
        }
        amf::AMFDataPtr discard;
        (void)impl_->encoder->QueryOutput(&discard);
    }
    if (res != AMF_OK) {
        return false;
    }

    amf::AMFDataPtr out_data;
    for (int tries = 0; tries < 8; ++tries) {
        res = impl_->encoder->QueryOutput(&out_data);
        if (res == AMF_OK && out_data != nullptr) {
            break;
        }
        if (res != AMF_REPEAT) {
            break;
        }
    }
    if (res != AMF_OK || out_data == nullptr) {
        return false;
    }

    amf::AMFBufferPtr buffer(out_data);
    if (buffer == nullptr) {
        return false;
    }

    const auto *raw   = static_cast<const uint8_t *>(buffer->GetNative());
    const size_t size = buffer->GetSize();
    ++impl_->frame_index;

    if (raw == nullptr || size == 0u) {
        return false;
    }
    if (size > BMV_ENCODED_SLOT_BYTES) {
        impl_->force_next_idr = true;
        if ((impl_->oversized_drops++ % 30u) == 0u) {
            std::fprintf(stderr,
                         "[bmv-guest] Warning: AMF frame %zu B > %u B slot limit (lower --bitrate)\n",
                         size, BMV_ENCODED_SLOT_BYTES);
        }
        return false;
    }

    const bool ok = bmv::ring_write(chunks, inline_chunk0, slot_virtual_offset, raw, size, is_4k);
    if (!ok) {
        return false;
    }

    bool is_key = false;
    amf_int64 out_type = -1;
    if (impl_->format == BMV_FMT_HEVC_ANNEXB) {
        if (buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &out_type) == AMF_OK) {
            is_key = (out_type == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR);
        }
    } else {
        if (buffer->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &out_type) == AMF_OK) {
            is_key = (out_type == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR);
        }
    }
    if (!is_key) {
        is_key = is_annexb_keyframe_bytes(raw, size, impl_->format);
    }

    out_info.width         = impl_->width;
    out_info.height        = impl_->height;
    out_info.payload_bytes = static_cast<uint32_t>(size);
    out_info.is_keyframe   = is_key;
    impl_->force_next_idr  = false;
    return true;
}

} /* namespace bmv::guest */
