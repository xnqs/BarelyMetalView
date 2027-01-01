#include "nvenc_encoder.hpp"
#include "hw_encoder.hpp"

#include <bmv/seqlock.hpp>

#include <nvEncodeAPI.h>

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

using PfnNvEncodeAPICreateInstance        = NVENCSTATUS(NVENCAPI *)(NV_ENCODE_API_FUNCTION_LIST *);
using PfnNvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI *)(uint32_t *);

} /* namespace */

struct NvencEncoder::Impl {
    HMODULE                     dll             = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    void                       *encoder         = nullptr;
    ComPtr<ID3D11Texture2D>     input_tex;
    NV_ENC_REGISTERED_PTR       registered_res  = nullptr;
    NV_ENC_OUTPUT_PTR           bitstream_buf   = nullptr;

    bmv_format_t                format          = BMV_FMT_NONE;
    uint32_t                    width           = 0;
    uint32_t                    height          = 0;
    uint32_t                    idr_interval    = 60;
    uint64_t                    frame_index     = 0;
    uint64_t                    frame_dur_hns   = 166667;
    bool                        force_next_idr  = true;
    bool                        cir_active      = false;
    uint32_t                    oversized_drops = 0;
};

NvencEncoder::NvencEncoder() : impl_(new Impl()) {}

NvencEncoder::~NvencEncoder() {
    reset();
    delete impl_;
    impl_ = nullptr;
}

bool NvencEncoder::is_initialized() const noexcept {
    return impl_ != nullptr && impl_->encoder != nullptr && impl_->bitstream_buf != nullptr;
}

void NvencEncoder::force_keyframe() noexcept {
    if (impl_ != nullptr) {
        impl_->force_next_idr = true;
    }
}

ID3D11Texture2D *NvencEncoder::input_bgra_texture() const noexcept {
    return (impl_ != nullptr) ? impl_->input_tex.get() : nullptr;
}

void NvencEncoder::reset() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->encoder != nullptr) {
        if (impl_->bitstream_buf != nullptr && impl_->api.nvEncDestroyBitstreamBuffer != nullptr) {
            impl_->api.nvEncDestroyBitstreamBuffer(impl_->encoder, impl_->bitstream_buf);
            impl_->bitstream_buf = nullptr;
        }
        if (impl_->registered_res != nullptr && impl_->api.nvEncUnregisterResource != nullptr) {
            impl_->api.nvEncUnregisterResource(impl_->encoder, impl_->registered_res);
            impl_->registered_res = nullptr;
        }
        if (impl_->api.nvEncDestroyEncoder != nullptr) {
            impl_->api.nvEncDestroyEncoder(impl_->encoder);
        }
        impl_->encoder = nullptr;
    }
    impl_->input_tex.reset();
    std::memset(&impl_->api, 0, sizeof(impl_->api));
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

bool NvencEncoder::initialize(ID3D11Device *device,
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

    impl_->dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (impl_->dll == nullptr) {
        return false;
    }

    auto *fn_max_ver = load_proc<PfnNvEncodeAPIGetMaxSupportedVersion>(
        impl_->dll, "NvEncodeAPIGetMaxSupportedVersion");
    if (fn_max_ver != nullptr) {
        uint32_t max_ver = 0;
        if (fn_max_ver(&max_ver) == NV_ENC_SUCCESS) {
            const uint32_t drv_major = max_ver >> 4u;
            const uint32_t drv_minor = max_ver & 0xFu;
            if (drv_major < NVENCAPI_MAJOR_VERSION ||
                (drv_major == NVENCAPI_MAJOR_VERSION && drv_minor < NVENCAPI_MINOR_VERSION)) {
                std::fprintf(stderr,
                             "[bmv-guest] Native NVENC driver API %u.%u < required %u.%u; falling back to MF MFT\n",
                             drv_major, drv_minor, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
                reset();
                return false;
            }
        }
    }

    auto *fn_create = load_proc<PfnNvEncodeAPICreateInstance>(
        impl_->dll, "NvEncodeAPICreateInstance");
    if (fn_create == nullptr) {
        reset();
        return false;
    }

    impl_->api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS st = fn_create(&impl_->api);
    if (st != NV_ENC_SUCCESS ||
        impl_->api.nvEncOpenEncodeSessionEx == nullptr ||
        impl_->api.nvEncInitializeEncoder == nullptr) {
        std::fprintf(stderr, "[bmv-guest] NvEncodeAPICreateInstance failed (%d)\n",
                     static_cast<int>(st));
        reset();
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_params{};
    open_params.version    = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open_params.device     = device;
    open_params.apiVersion = NVENCAPI_VERSION;

    st = impl_->api.nvEncOpenEncodeSessionEx(&open_params, &impl_->encoder);
    if (st != NV_ENC_SUCCESS || impl_->encoder == nullptr) {
        std::fprintf(stderr, "[bmv-guest] nvEncOpenEncodeSessionEx failed (%d)\n",
                     static_cast<int>(st));
        reset();
        return false;
    }

    const uint32_t p_lvl = std::clamp<uint32_t>(preset_level, 1u, 7u);
    const GUID kPresets[7] = {
        NV_ENC_PRESET_P1_GUID,
        NV_ENC_PRESET_P2_GUID,
        NV_ENC_PRESET_P3_GUID,
        NV_ENC_PRESET_P4_GUID,
        NV_ENC_PRESET_P5_GUID,
        NV_ENC_PRESET_P6_GUID,
        NV_ENC_PRESET_P7_GUID,
    };
    const GUID codec_guid = (format == BMV_FMT_HEVC_ANNEXB)
        ? NV_ENC_CODEC_HEVC_GUID
        : NV_ENC_CODEC_H264_GUID;
    const GUID preset_guid = kPresets[p_lvl - 1u];
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    /* Verify requested codec is supported by this GPU */
    uint32_t guid_count = 0;
    bool codec_supported = false;
    if (impl_->api.nvEncGetEncodeGUIDCount(impl_->encoder, &guid_count) == NV_ENC_SUCCESS &&
        guid_count > 0u && guid_count <= 32u) {
        GUID guids[32]{};
        uint32_t got = 0;
        if (impl_->api.nvEncGetEncodeGUIDs(impl_->encoder, guids, guid_count, &got) == NV_ENC_SUCCESS) {
            for (uint32_t i = 0; i < got; ++i) {
                if (std::memcmp(&guids[i], &codec_guid, sizeof(GUID)) == 0) {
                    codec_supported = true;
                    break;
                }
            }
        }
    }
    if (!codec_supported) {
        std::fprintf(stderr, "[bmv-guest] Native NVENC does not support %s on this GPU\n",
                     format == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264");
        reset();
        return false;
    }

    /* Query preset base configuration for P3 + ULTRA_LOW_LATENCY */
    NV_ENC_PRESET_CONFIG preset_cfg{};
    preset_cfg.version           = NV_ENC_PRESET_CONFIG_VER;
    preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
    if (impl_->api.nvEncGetEncodePresetConfigEx != nullptr) {
        st = impl_->api.nvEncGetEncodePresetConfigEx(
            impl_->encoder, codec_guid, preset_guid, tuning, &preset_cfg);
    } else {
        st = impl_->api.nvEncGetEncodePresetConfig(
            impl_->encoder, codec_guid, preset_guid, &preset_cfg);
    }
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[bmv-guest] nvEncGetEncodePresetConfigEx failed (%d)\n",
                     static_cast<int>(st));
        reset();
        return false;
    }

    const uint32_t fps_num     = std::clamp<uint32_t>((refresh_mhz + 500u) / 1000u, 30u, 240u);
    const uint32_t bitrate_bps = std::clamp<uint32_t>(bitrate_mbps, 5u, 150u) * 1000000u;

    /* Tight VBV keeps crisp detail while capping full-screen switch IDRs comfortably under 384 KiB */
    const uint32_t vbv_bits = std::clamp<uint32_t>(
        (bitrate_bps / fps_num) * 2u, 160000u * 8u, 260000u * 8u);

    auto query_cap = [&](NV_ENC_CAPS cap) -> int {
        if (impl_->api.nvEncGetEncodeCaps == nullptr) {
            return 0;
        }
        NV_ENC_CAPS_PARAM p{};
        p.version     = NV_ENC_CAPS_PARAM_VER;
        p.capsToQuery = cap;
        int val       = 0;
        return (impl_->api.nvEncGetEncodeCaps(impl_->encoder, codec_guid, &p, &val) == NV_ENC_SUCCESS)
            ? val
            : 0;
    };

    const bool cir_supported          = enable_intra_refresh && (query_cap(NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0);
    const bool single_slice_cir       = (query_cap(NV_ENC_CAPS_SINGLE_SLICE_INTRA_REFRESH) != 0);
    const uint32_t safe_gop           = std::max<uint32_t>(gop_frames, 15u);
    const uint32_t cir_period         = std::max<uint32_t>(safe_gop, 30u);
    const uint32_t cir_count          = std::clamp<uint32_t>(cir_period / 4u, 5u, 20u);

    NV_ENC_CONFIG enc_cfg = preset_cfg.presetCfg;
    enc_cfg.version        = NV_ENC_CONFIG_VER;
    enc_cfg.profileGUID    = (format == BMV_FMT_HEVC_ANNEXB)
        ? NV_ENC_HEVC_PROFILE_MAIN_GUID
        : NV_ENC_H264_PROFILE_MAIN_GUID;
    enc_cfg.frameIntervalP = 1; /* 0 B-frames (IPP) */
    enc_cfg.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;
    enc_cfg.gopLength      = cir_supported ? NVENC_INFINITE_GOPLENGTH : safe_gop;

    auto &rc               = enc_cfg.rcParams;
    rc.version             = NV_ENC_RC_PARAMS_VER;
    rc.rateControlMode     = NV_ENC_PARAMS_RC_CBR;
    rc.averageBitRate      = bitrate_bps;
    rc.maxBitRate          = bitrate_bps;
    rc.vbvBufferSize       = vbv_bits;
    rc.vbvInitialDelay     = vbv_bits;
    rc.enableLookahead     = 0;
    rc.lookaheadDepth      = 0;
    rc.zeroReorderDelay    = 1;
    rc.lowDelayKeyFrameScale = 1;
    rc.multiPass           = NV_ENC_MULTI_PASS_DISABLED;

    if (format == BMV_FMT_HEVC_ANNEXB) {
        auto &hevc = enc_cfg.encodeCodecConfig.hevcConfig;
        hevc.chromaFormatIDC              = 1; /* 4:2:0 */
        hevc.pixelBitDepthMinus8          = 0; /* 8-bit */
        hevc.repeatSPSPPS                 = 1;
        hevc.idrPeriod                    = cir_supported ? NVENC_INFINITE_GOPLENGTH : safe_gop;
        hevc.maxNumRefFramesInDPB         = 1;
        hevc.enableIntraRefresh           = cir_supported ? 1u : 0u;
        hevc.intraRefreshPeriod           = cir_supported ? cir_period : 0u;
        hevc.intraRefreshCnt              = cir_supported ? cir_count : 0u;
        hevc.singleSliceIntraRefresh      = (cir_supported && single_slice_cir) ? 1u : 0u;
        hevc.outputRecoveryPointSEI       = cir_supported ? 1u : 0u;
        /* Signal Studio BT.709 so NVENC's internal ARGB->YUV CSC matches host VA-API */
        auto &vui = hevc.hevcVUIParameters;
        vui.videoSignalTypePresentFlag    = 1;
        vui.videoFormat                   = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag            = 0; /* Studio 16..235 */
        vui.colourDescriptionPresentFlag  = 1;
        vui.colourPrimaries               = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics       = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix                  = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    } else {
        auto &h264 = enc_cfg.encodeCodecConfig.h264Config;
        h264.repeatSPSPPS                 = 1;
        h264.idrPeriod                    = cir_supported ? NVENC_INFINITE_GOPLENGTH : safe_gop;
        h264.maxNumRefFrames              = 1;
        h264.entropyCodingMode            = NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
        h264.enableIntraRefresh           = cir_supported ? 1u : 0u;
        h264.intraRefreshPeriod           = cir_supported ? cir_period : 0u;
        h264.intraRefreshCnt              = cir_supported ? cir_count : 0u;
        h264.singleSliceIntraRefresh      = (cir_supported && single_slice_cir) ? 1u : 0u;
        h264.outputRecoveryPointSEI       = cir_supported ? 1u : 0u;
        auto &vui = h264.h264VUIParameters;
        vui.videoSignalTypePresentFlag    = 1;
        vui.videoFormat                   = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag            = 0; /* Studio 16..235 */
        vui.colourDescriptionPresentFlag  = 1;
        vui.colourPrimaries               = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics       = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix                  = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }

    NV_ENC_INITIALIZE_PARAMS init_params{};
    init_params.version           = NV_ENC_INITIALIZE_PARAMS_VER;
    init_params.encodeGUID        = codec_guid;
    init_params.presetGUID        = preset_guid;
    init_params.tuningInfo        = tuning;
    init_params.encodeWidth       = width;
    init_params.encodeHeight      = height;
    init_params.darWidth          = width;
    init_params.darHeight         = height;
    init_params.frameRateNum      = fps_num;
    init_params.frameRateDen      = 1;
    init_params.enablePTD         = 1;
    init_params.enableEncodeAsync = 0;
    init_params.encodeConfig      = &enc_cfg;

    st = impl_->api.nvEncInitializeEncoder(impl_->encoder, &init_params);
    if (st != NV_ENC_SUCCESS) {
        const char *err_str = (impl_->api.nvEncGetLastErrorString != nullptr)
            ? impl_->api.nvEncGetLastErrorString(impl_->encoder)
            : nullptr;
        std::fprintf(stderr, "[bmv-guest] nvEncInitializeEncoder failed (%d%s%s)\n",
                     static_cast<int>(st),
                     err_str ? ": " : "",
                     err_str ? err_str : "");
        reset();
        return false;
    }

    /* Dedicated VRAM BGRA texture registered once with NVENC (zero VideoProcessorBlt pass) */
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
        std::fprintf(stderr, "[bmv-guest] Native NVENC CreateTexture2D(BGRA) failed\n");
        reset();
        return false;
    }

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version            = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType       = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width              = width;
    reg.height             = height;
    reg.pitch              = 0;
    reg.subResourceIndex   = 0;
    reg.resourceToRegister = impl_->input_tex.get();
    reg.bufferFormat       = NV_ENC_BUFFER_FORMAT_ARGB; /* DXGI_FORMAT_B8G8R8A8_UNORM */
    reg.bufferUsage        = NV_ENC_INPUT_IMAGE;

    st = impl_->api.nvEncRegisterResource(impl_->encoder, &reg);
    if (st != NV_ENC_SUCCESS || reg.registeredResource == nullptr) {
        std::fprintf(stderr, "[bmv-guest] nvEncRegisterResource(ARGB) failed (%d)\n",
                     static_cast<int>(st));
        reset();
        return false;
    }
    impl_->registered_res = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = impl_->api.nvEncCreateBitstreamBuffer(impl_->encoder, &bs);
    if (st != NV_ENC_SUCCESS || bs.bitstreamBuffer == nullptr) {
        std::fprintf(stderr, "[bmv-guest] nvEncCreateBitstreamBuffer failed (%d)\n",
                     static_cast<int>(st));
        reset();
        return false;
    }
    impl_->bitstream_buf = bs.bitstreamBuffer;

    impl_->format        = format;
    impl_->width         = width;
    impl_->height        = height;
    impl_->cir_active    = cir_supported;
    impl_->idr_interval  = cir_supported ? std::max<uint32_t>(safe_gop * 2u, 60u) : safe_gop;
    impl_->frame_dur_hns = UINT64_C(10000000) / static_cast<uint64_t>(fps_num);
    impl_->frame_index   = 0;
    impl_->force_next_idr = true;

    std::printf("[bmv-guest] Hardware encoder: Native NVENC (%s, direct BGRA, P%u ULTRA_LOW_LATENCY, %u Mbps, CIR=%s, attach-IDR=%u)\n",
                format == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264",
                p_lvl,
                bitrate_mbps,
                cir_supported ? "on" : "off",
                impl_->idr_interval);
    return true;
}

bool NvencEncoder::encode_to_ring(ID3D11DeviceContext *ctx,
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
    ctx->Flush();

    NV_ENC_MAP_INPUT_RESOURCE map_res{};
    map_res.version            = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map_res.registeredResource = impl_->registered_res;
    NVENCSTATUS st = impl_->api.nvEncMapInputResource(impl_->encoder, &map_res);
    if (st != NV_ENC_SUCCESS || map_res.mappedResource == nullptr) {
        return false;
    }

    const bool want_idr = impl_->force_next_idr ||
                          (impl_->idr_interval > 0u && (impl_->frame_index % impl_->idr_interval) == 0u);

    NV_ENC_PIC_PARAMS pic{};
    pic.version         = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth      = impl_->width;
    pic.inputHeight     = impl_->height;
    pic.inputPitch      = impl_->width;
    pic.inputBuffer     = map_res.mappedResource;
    pic.outputBitstream = impl_->bitstream_buf;
    pic.bufferFmt       = map_res.mappedBufferFmt;
    pic.pictureStruct   = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx        = static_cast<uint32_t>(impl_->frame_index);
    pic.inputTimeStamp  = impl_->frame_index * impl_->frame_dur_hns;
    pic.inputDuration   = impl_->frame_dur_hns;
    if (want_idr) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    st = impl_->api.nvEncEncodePicture(impl_->encoder, &pic);
    if (st != NV_ENC_SUCCESS) {
        impl_->api.nvEncUnmapInputResource(impl_->encoder, map_res.mappedResource);
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version         = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = impl_->bitstream_buf;
    lock.doNotWait       = 0;

    st = impl_->api.nvEncLockBitstream(impl_->encoder, &lock);
    if (st != NV_ENC_SUCCESS) {
        impl_->api.nvEncUnmapInputResource(impl_->encoder, map_res.mappedResource);
        return false;
    }

    bool ok = false;
    const uint32_t bytes = lock.bitstreamSizeInBytes;
    const uint8_t *data  = static_cast<const uint8_t *>(lock.bitstreamBufferPtr);
    if (data != nullptr && bytes > 0u && bytes <= BMV_ENCODED_SLOT_BYTES) {
        ok = bmv::ring_write(chunks, inline_chunk0, slot_virtual_offset, data, bytes, is_4k);
        if (ok) {
            out_info.width         = impl_->width;
            out_info.height        = impl_->height;
            out_info.payload_bytes = bytes;
            out_info.is_keyframe   = (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
            impl_->force_next_idr  = false;
        }
    } else if (bytes > BMV_ENCODED_SLOT_BYTES) {
        impl_->force_next_idr = true;
        if ((impl_->oversized_drops++ % 30u) == 0u) {
            std::fprintf(stderr,
                         "[bmv-guest] Warning: NVENC frame %u B > %u B slot limit (lower --bitrate)\n",
                         bytes, BMV_ENCODED_SLOT_BYTES);
        }
    }

    impl_->api.nvEncUnlockBitstream(impl_->encoder, impl_->bitstream_buf);
    impl_->api.nvEncUnmapInputResource(impl_->encoder, map_res.mappedResource);
    ++impl_->frame_index;
    return ok;
}

} /* namespace bmv::guest */
