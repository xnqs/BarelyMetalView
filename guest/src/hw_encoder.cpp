#include "hw_encoder.hpp"

#include <bmv/seqlock.hpp>

#include <codecapi.h>
#include <dxgi.h>
#include <mferror.h>
#include <objbase.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace bmv::guest {

namespace {

void set_codec_u32(ICodecAPI *api, const GUID &key, uint32_t val) {
    if (api == nullptr) {
        return;
    }
    VARIANT v{};
    v.vt     = VT_UI4;
    v.ulVal  = val;
    api->SetValue(&key, &v);
}

void set_codec_bool(ICodecAPI *api, const GUID &key, bool val) {
    if (api == nullptr) {
        return;
    }
    VARIANT v{};
    v.vt      = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&key, &v);
}

} /* namespace */

bool HwEncoder::is_annexb_keyframe(const uint8_t *data, size_t len, bmv_format_t fmt) noexcept {
    if (data == nullptr || len < 5u) {
        return false;
    }
    /* Scan Annex-B start codes (00 00 01 or 00 00 00 01) for IDR / CRA NAL units */
    const size_t scan_limit = std::min<size_t>(len, 4096u);
    for (size_t i = 0; i + 4u < scan_limit; ++i) {
        size_t nal_off = 0;
        if (data[i] == 0u && data[i + 1] == 0u && data[i + 2] == 1u) {
            nal_off = i + 3u;
        } else if (data[i] == 0u && data[i + 1] == 0u && data[i + 2] == 0u && data[i + 3] == 1u) {
            nal_off = i + 4u;
            ++i;
        } else {
            continue;
        }
        if (nal_off >= len) {
            break;
        }
        const uint8_t nal = data[nal_off];
        if (fmt == BMV_FMT_H264_ANNEXB) {
            const uint8_t ntype = nal & 0x1Fu;
            if (ntype == 5u) { /* IDR slice */
                return true;
            }
        } else if (fmt == BMV_FMT_HEVC_ANNEXB) {
            const uint8_t ntype = (nal >> 1) & 0x3Fu;
            if (ntype == 19u || ntype == 20u || ntype == 21u) { /* IDR_W_RADL / IDR_N_LP / CRA */
                return true;
            }
        }
    }
    return false;
}

void HwEncoder::reset() noexcept {
    nvenc_.reset();
    amf_.reset();
    active_backend_ = EncoderBackend::MediaFoundation;

    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    codec_api_.reset();
    event_gen_.reset();
    mft_.reset();
    dxgi_mgr_.reset();

    for (uint32_t i = 0; i < kNv12PoolSize; ++i) {
        vp_out_view_[i].reset();
        nv12_tex_[i].reset();
    }
    vp_in_view_.reset();
    vp_src_tex_.reset();
    vp_.reset();
    vp_enum_.reset();
    vid_ctx_.reset();
    vid_dev_.reset();
    nv12_pool_idx_   = 0;
    oversized_drops_ = 0;

    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    if (com_inited_) {
        CoUninitialize();
        com_inited_ = false;
    }

    format_             = BMV_FMT_NONE;
    out_width_          = 0;
    out_height_         = 0;
    frame_index_        = 0;
    is_async_           = false;
    mft_provides_out_   = false;
    out_min_buf_size_   = 0;
    pending_need_input_ = 0;
    force_next_idr_     = true;
}

bool HwEncoder::init_video_processor(ID3D11Device *device, ID3D11DeviceContext *context) {
    if (FAILED(device->QueryInterface(__uuidof(ID3D11VideoDevice), vid_dev_.put_void()))) {
        std::fprintf(stderr, "[bmv-guest] QueryInterface(ID3D11VideoDevice) failed\n");
        return false;
    }
    if (FAILED(context->QueryInterface(__uuidof(ID3D11VideoContext), vid_ctx_.put_void()))) {
        std::fprintf(stderr, "[bmv-guest] QueryInterface(ID3D11VideoContext) failed\n");
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat            = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth                  = out_width_;
    desc.InputHeight                 = out_height_;
    desc.OutputWidth                 = out_width_;
    desc.OutputHeight                = out_height_;
    desc.Usage                       = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    desc.InputFrameRate.Numerator    = 60;
    desc.InputFrameRate.Denominator  = 1;
    desc.OutputFrameRate.Numerator   = 60;
    desc.OutputFrameRate.Denominator = 1;

    HRESULT hr = vid_dev_->CreateVideoProcessorEnumerator(&desc, vp_enum_.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] CreateVideoProcessorEnumerator failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    hr = vid_dev_->CreateVideoProcessor(vp_enum_.get(), 0, vp_.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] CreateVideoProcessor failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    /* Input BGRA VRAM texture */
    D3D11_TEXTURE2D_DESC src_desc{};
    src_desc.Width            = out_width_;
    src_desc.Height           = out_height_;
    src_desc.MipLevels        = 1;
    src_desc.ArraySize        = 1;
    src_desc.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    src_desc.SampleDesc.Count = 1;
    src_desc.Usage            = D3D11_USAGE_DEFAULT;
    src_desc.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&src_desc, nullptr, vp_src_tex_.put()))) {
        return false;
    }

    /* Triple-buffered output NV12 VRAM textures so VideoProcessor never stalls on NVENC/AMF */
    D3D11_TEXTURE2D_DESC nv12_desc{};
    nv12_desc.Width            = out_width_;
    nv12_desc.Height           = out_height_;
    nv12_desc.MipLevels        = 1;
    nv12_desc.ArraySize        = 1;
    nv12_desc.Format           = DXGI_FORMAT_NV12;
    nv12_desc.SampleDesc.Count = 1;
    nv12_desc.Usage            = D3D11_USAGE_DEFAULT;
    nv12_desc.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_view_desc{};
    in_view_desc.FourCC               = 0;
    in_view_desc.ViewDimension        = D3D11_VPIV_DIMENSION_TEXTURE2D;
    in_view_desc.Texture2D.MipSlice   = 0;
    in_view_desc.Texture2D.ArraySlice = 0;
    if (FAILED(vid_dev_->CreateVideoProcessorInputView(
            vp_src_tex_.get(), vp_enum_.get(), &in_view_desc, vp_in_view_.put()))) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_view_desc{};
    out_view_desc.ViewDimension      = D3D11_VPOV_DIMENSION_TEXTURE2D;
    out_view_desc.Texture2D.MipSlice = 0;
    for (uint32_t i = 0; i < kNv12PoolSize; ++i) {
        if (FAILED(device->CreateTexture2D(&nv12_desc, nullptr, nv12_tex_[i].put()))) {
            return false;
        }
        if (FAILED(vid_dev_->CreateVideoProcessorOutputView(
                nv12_tex_[i].get(), vp_enum_.get(), &out_view_desc, vp_out_view_[i].put()))) {
            return false;
        }
    }

    /* Full-range RGB input -> Studio BT.709 NV12 output (standard for H.264/HEVC decoders) */
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.Usage         = 0;
    in_cs.RGB_Range     = 0; /* 0-255 */
    in_cs.YCbCr_Matrix  = 1; /* BT.709 */
    in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    vid_ctx_->VideoProcessorSetStreamColorSpace(vp_.get(), 0, &in_cs);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.Usage         = 0;
    out_cs.RGB_Range     = 0;
    out_cs.YCbCr_Matrix  = 1; /* BT.709 */
    out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    vid_ctx_->VideoProcessorSetOutputColorSpace(vp_.get(), &out_cs);
    vid_ctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.get(), 0, FALSE);
    return true;
}

bool HwEncoder::configure_mft(IMFTransform *mft,
                              uint32_t refresh_mhz,
                              uint32_t bitrate_mbps,
                              uint32_t gop_frames) {
    ComPtr<IMFAttributes> attrs;
    bool is_async = false;
    if (SUCCEEDED(mft->GetAttributes(attrs.put())) && attrs) {
        UINT32 async_flag = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag != 0u) {
            if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
                return false;
            }
            is_async = true;
        }
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    }

    /* Bind our D3D11 device manager (fails cleanly if this MFT belongs to a different GPU vendor) */
    if (FAILED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                   reinterpret_cast<ULONG_PTR>(dxgi_mgr_.get())))) {
        return false;
    }

    DWORD in_count = 0, out_count = 0;
    if (FAILED(mft->GetStreamCount(&in_count, &out_count)) || in_count == 0u || out_count == 0u) {
        return false;
    }
    DWORD in_id = 0, out_id = 0;
    if (FAILED(mft->GetStreamIDs(1, &in_id, 1, &out_id))) {
        in_id  = 0;
        out_id = 0;
    }

    const uint32_t fps_num     = std::clamp<uint32_t>((refresh_mhz + 500u) / 1000u, 30u, 240u);
    const uint32_t fps_den     = 1u;
    const uint32_t bitrate_bps = std::clamp<uint32_t>(bitrate_mbps, 5u, 150u) * 1000000u;

    /*
     * Configure low-latency ICodecAPI properties BEFORE SetOutputType/SetInputType
     * (many NVENC/AMF/QSV MFTs latch B-frame count & lookahead depth during type negotiation).
     */
    ComPtr<ICodecAPI> api;
    auto apply_low_latency_codec_api = [&]() {
        if (!api) {
            return;
        }
        /* Tight VBV buffer (~0.15s) keeps 3D game IDR spikes comfortably under 375 KiB inline slots */
        const uint32_t vbv_bytes = std::clamp<uint32_t>(bitrate_bps / 50u, 128000u, 320000u);
        set_codec_bool(api.get(), CODECAPI_AVLowLatencyMode, true);
        set_codec_u32(api.get(), CODECAPI_AVEncCommonRateControlMode,
                      eAVEncCommonRateControlMode_CBR);
        set_codec_u32(api.get(), CODECAPI_AVEncCommonMeanBitRate, bitrate_bps);
        set_codec_u32(api.get(), CODECAPI_AVEncCommonMaxBitRate, bitrate_bps);
        set_codec_u32(api.get(), CODECAPI_AVEncCommonBufferSize, vbv_bytes);
        set_codec_u32(api.get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0u);
        set_codec_u32(api.get(), CODECAPI_AVEncVideoMaxNumRefFrame, 1u);
        set_codec_u32(api.get(), CODECAPI_AVEncMPVGOPSize, std::max<uint32_t>(gop_frames, 1u));
        set_codec_u32(api.get(), CODECAPI_AVEncCommonQualityVsSpeed, 0u);
    };
    if (SUCCEEDED(mft->QueryInterface(IID_ICodecAPI, api.put_void())) && api) {
        apply_low_latency_codec_api();
    }

    /* 1. Configure Output Media Type (H.264 or HEVC Annex-B) */
    ComPtr<IMFMediaType> out_type;
    if (FAILED(MFCreateMediaType(out_type.put()))) {
        return false;
    }
    const GUID out_subtype = (format_ == BMV_FMT_HEVC_ANNEXB) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, out_subtype);
    out_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate_bps);
    out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(out_type.get(), MF_MT_FRAME_SIZE, out_width_, out_height_);
    MFSetAttributeRatio(out_type.get(), MF_MT_FRAME_RATE, fps_num, fps_den);
    MFSetAttributeRatio(out_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (format_ == BMV_FMT_H264_ANNEXB) {
        out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    } else {
        out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
    }

    if (FAILED(mft->SetOutputType(out_id, out_type.get(), 0))) {
        return false;
    }

    /* 2. Configure Input Media Type (NV12) */
    ComPtr<IMFMediaType> in_type;
    if (FAILED(MFCreateMediaType(in_type.put()))) {
        return false;
    }
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in_type.get(), MF_MT_FRAME_SIZE, out_width_, out_height_);
    MFSetAttributeRatio(in_type.get(), MF_MT_FRAME_RATE, fps_num, fps_den);
    MFSetAttributeRatio(in_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    in_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    in_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    in_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    if (FAILED(mft->SetInputType(in_id, in_type.get(), 0))) {
        return false;
    }

    /* 3. Re-apply low-latency ICodecAPI properties after type negotiation as well */
    apply_low_latency_codec_api();

    MFT_OUTPUT_STREAM_INFO out_info{};
    if (FAILED(mft->GetOutputStreamInfo(out_id, &out_info))) {
        return false;
    }

    ComPtr<IMFMediaEventGenerator> ev_gen;
    if (is_async) {
        if (FAILED(mft->QueryInterface(__uuidof(IMFMediaEventGenerator), ev_gen.put_void()))) {
            return false;
        }
    }

    if (FAILED(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0))) {
        return false;
    }
    if (FAILED(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
        return false;
    }

    in_stream_id_       = in_id;
    out_stream_id_      = out_id;
    is_async_           = is_async;
    mft_provides_out_   = (out_info.dwFlags &
                           (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                            MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0u;
    out_min_buf_size_   = out_info.cbSize;
    event_gen_          = std::move(ev_gen);
    codec_api_          = std::move(api);
    pending_need_input_ = 0;
    frame_dur_hns_      = INT64_C(10000000) / static_cast<int64_t>(fps_num);
    return true;
}

bool HwEncoder::init_mf_encoder(ID3D11Device *device,
                                uint32_t refresh_mhz,
                                uint32_t bitrate_mbps,
                                uint32_t gop_frames) {
    UINT reset_token = 0;
    if (FAILED(MFCreateDXGIDeviceManager(&reset_token, dxgi_mgr_.put()))) {
        std::fprintf(stderr, "[bmv-guest] MFCreateDXGIDeviceManager failed\n");
        return false;
    }
    if (FAILED(dxgi_mgr_->ResetDevice(device, reset_token))) {
        std::fprintf(stderr, "[bmv-guest] IMFDXGIDeviceManager::ResetDevice failed\n");
        return false;
    }

    MFT_REGISTER_TYPE_INFO out_filter{};
    out_filter.guidMajorType = MFMediaType_Video;
    out_filter.guidSubtype   = (format_ == BMV_FMT_HEVC_ANNEXB) ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    IMFActivate **activates = nullptr;
    UINT32 count            = 0;
    const HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr,
        &out_filter,
        &activates,
        &count);
    if (FAILED(hr) || count == 0u || activates == nullptr) {
        std::fprintf(stderr,
                     "[bmv-guest] No hardware %s Media Foundation encoder found (hr=0x%08lx, count=%u)\n",
                     format_ == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264",
                     static_cast<unsigned long>(hr), count);
        return false;
    }

    bool configured = false;
    for (UINT32 i = 0; i < count && !configured; ++i) {
        ComPtr<IMFTransform> candidate;
        if (FAILED(activates[i]->ActivateObject(__uuidof(IMFTransform), candidate.put_void()))) {
            continue;
        }
        if (configure_mft(candidate.get(), refresh_mhz, bitrate_mbps, gop_frames)) {
            WCHAR name_buf[128]{};
            UINT32 name_len = 0;
            if (SUCCEEDED(activates[i]->GetString(MFT_FRIENDLY_NAME_Attribute,
                                                  name_buf, 128, &name_len))) {
                std::wprintf(L"[bmv-guest] Hardware encoder: %ls (%u Mbps, GOP=%u, %ls)\n",
                             name_buf, bitrate_mbps, gop_frames,
                             is_async_ ? L"async MFT" : L"sync MFT");
            }
            mft_       = std::move(candidate);
            configured = true;
        } else {
            activates[i]->ShutdownObject();
        }
    }

    for (UINT32 i = 0; i < count; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);

    if (!configured) {
        std::fprintf(stderr, "[bmv-guest] Failed to configure any hardware %s MFT on active D3D11 device\n",
                     format_ == BMV_FMT_HEVC_ANNEXB ? "HEVC" : "H.264");
        return false;
    }
    return true;
}

bool HwEncoder::initialize(ID3D11Device *device,
                           ID3D11DeviceContext *context,
                           uint32_t width,
                           uint32_t height,
                           uint32_t refresh_mhz,
                           bmv_format_t format,
                           uint32_t bitrate_mbps,
                           uint32_t gop_frames,
                           EncoderBackend backend,
                           bool enable_intra_refresh,
                           uint32_t preset_level) {
    reset();
    if (device == nullptr || context == nullptr ||
        !bmv_format_is_encoded(static_cast<uint32_t>(format))) {
        return false;
    }

    out_width_  = width & ~1u;
    out_height_ = height & ~1u;
    if (out_width_ == 0u || out_height_ == 0u ||
        out_width_ > BMV_MAX_WIDTH || out_height_ > BMV_MAX_HEIGHT) {
        return false;
    }

    format_     = format;
    gop_frames_ = std::max<uint32_t>(gop_frames, 1u);

    /* Query GPU vendor ID for native NVENC (0x10DE) / AMD AMF (0x1002) dispatch */
    UINT vendor_id = 0;
    {
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), dxgi_dev.put_void())) &&
            dxgi_dev && SUCCEEDED(dxgi_dev->GetAdapter(adapter.put())) && adapter &&
            SUCCEEDED(adapter->GetDesc(&desc))) {
            vendor_id = desc.VendorId;
        }
    }

    const bool try_nvenc =
        (backend == EncoderBackend::Nvenc) ||
        (backend == EncoderBackend::Auto && vendor_id == 0x10DEu);
    const bool try_amf =
        (backend == EncoderBackend::Amf) ||
        (backend == EncoderBackend::Auto && vendor_id == 0x1002u);

    if (try_nvenc) {
        if (nvenc_.initialize(device, out_width_, out_height_, refresh_mhz,
                              format_, bitrate_mbps, gop_frames_, enable_intra_refresh, preset_level)) {
            active_backend_ = EncoderBackend::Nvenc;
            return true;
        }
        std::fprintf(stderr,
                     "[bmv-guest] Native NVENC unavailable; falling back to Media Foundation MFT\n");
    } else if (try_amf) {
        if (amf_.initialize(device, out_width_, out_height_, refresh_mhz,
                            format_, bitrate_mbps, gop_frames_, enable_intra_refresh, preset_level)) {
            active_backend_ = EncoderBackend::Amf;
            return true;
        }
        std::fprintf(stderr,
                     "[bmv-guest] Native AMF unavailable; falling back to Media Foundation MFT\n");
    }

    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(co_hr)) {
        com_inited_ = true;
    }
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::fprintf(stderr, "[bmv-guest] MFStartup failed\n");
        reset();
        return false;
    }
    mf_started_ = true;

    if (!init_video_processor(device, context) ||
        !init_mf_encoder(device, refresh_mhz, bitrate_mbps, gop_frames_)) {
        reset();
        return false;
    }
    active_backend_ = EncoderBackend::MediaFoundation;
    return true;
}

bool HwEncoder::drain_output(std::span<uint8_t *const> chunks,
                             bool inline_chunk0,
                             bool is_4k,
                             uint64_t slot_virtual_offset,
                             EncodedFrameInfo &out_info) {
    MFT_OUTPUT_DATA_BUFFER out_buf{};
    out_buf.dwStreamID = out_stream_id_;

    ComPtr<IMFSample> caller_sample;
    if (!mft_provides_out_) {
        if (FAILED(MFCreateSample(caller_sample.put()))) {
            return false;
        }
        ComPtr<IMFMediaBuffer> mem_buf;
        const DWORD sz = std::max<DWORD>(out_min_buf_size_, BMV_ENCODED_SLOT_BYTES);
        if (FAILED(MFCreateMemoryBuffer(sz, mem_buf.put()))) {
            return false;
        }
        caller_sample->AddBuffer(mem_buf.get());
        out_buf.pSample = caller_sample.get();
    }

    DWORD status = 0;
    const HRESULT hr = mft_->ProcessOutput(0, 1, &out_buf, &status);
    if (out_buf.pEvents != nullptr) {
        out_buf.pEvents->Release();
        out_buf.pEvents = nullptr;
    }

    ComPtr<IMFSample> owned_sample;
    if (mft_provides_out_ && out_buf.pSample != nullptr) {
        owned_sample = ComPtr<IMFSample>(out_buf.pSample);
    }

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> avail;
        if (SUCCEEDED(mft_->GetOutputAvailableType(out_stream_id_, 0, avail.put()))) {
            mft_->SetOutputType(out_stream_id_, avail.get(), 0);
        }
        return false;
    }
    if (FAILED(hr)) {
        return false;
    }

    IMFSample *sample = mft_provides_out_ ? owned_sample.get() : caller_sample.get();
    if (sample == nullptr) {
        return false;
    }

    ComPtr<IMFMediaBuffer> contig;
    if (FAILED(sample->ConvertToContiguousBuffer(contig.put())) || !contig) {
        return false;
    }

    BYTE *ptr = nullptr;
    DWORD cur_len = 0;
    if (FAILED(contig->Lock(&ptr, nullptr, &cur_len)) || ptr == nullptr || cur_len == 0u) {
        return false;
    }

    bool wrote = false;
    bool is_idr = false;
    if (cur_len <= BMV_ENCODED_SLOT_BYTES) {
        UINT32 clean_pt = 0;
        if (SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_pt)) && clean_pt != 0u) {
            is_idr = true;
        } else {
            is_idr = is_annexb_keyframe(ptr, cur_len, format_);
        }
        wrote = bmv::ring_write(chunks, inline_chunk0, slot_virtual_offset, ptr, cur_len, is_4k);
    } else {
        ++oversized_drops_;
        if (oversized_drops_ <= 5u || (oversized_drops_ % 30u) == 0u) {
            std::fprintf(stderr,
                         "[bmv-guest] Encoded frame (%lu B) exceeded %u B slot (drops=%u); try lower --bitrate\n",
                         static_cast<unsigned long>(cur_len), BMV_ENCODED_SLOT_BYTES, oversized_drops_);
        }
    }

    contig->Unlock();

    if (!wrote) {
        return false;
    }

    out_info.width         = out_width_;
    out_info.height        = out_height_;
    out_info.payload_bytes = cur_len;
    out_info.is_keyframe   = is_idr;
    return true;
}

bool HwEncoder::encode_to_ring(ID3D11DeviceContext *ctx,
                               ID3D11Texture2D *src_tex,
                               std::span<uint8_t *const> chunks,
                               bool inline_chunk0,
                               bool is_4k,
                               uint64_t slot_virtual_offset,
                               EncodedFrameInfo &out_info) {
    if (active_backend_ == EncoderBackend::Nvenc) {
        return nvenc_.encode_to_ring(
            ctx, src_tex, chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info);
    }
    if (active_backend_ == EncoderBackend::Amf) {
        return amf_.encode_to_ring(
            ctx, src_tex, chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info);
    }
    if (ctx == nullptr || src_tex == nullptr || !mft_ || !vp_) {
        return false;
    }

    /* 1. Convert BGRA -> triple-buffered NV12 in VRAM (skip redundant copy if caller already copied into vp_src_tex_) */
    const uint32_t pool_idx = nv12_pool_idx_;
    nv12_pool_idx_ = (nv12_pool_idx_ + 1u) % kNv12PoolSize;

    if (src_tex != vp_src_tex_.get()) {
        D3D11_BOX src_box{};
        src_box.left   = 0;
        src_box.top    = 0;
        src_box.front  = 0;
        src_box.right  = out_width_;
        src_box.bottom = out_height_;
        src_box.back   = 1;
        ctx->CopySubresourceRegion(vp_src_tex_.get(), 0, 0, 0, 0, src_tex, 0, &src_box);
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable        = TRUE;
    stream.pInputSurface = vp_in_view_.get();
    if (FAILED(vid_ctx_->VideoProcessorBlt(vp_.get(), vp_out_view_[pool_idx].get(), 0, 1, &stream))) {
        return false;
    }
    ctx->Flush();

    /* 2. Wrap NV12 VRAM texture into an IMFSample (zero CPU pixel readback!) */
    ComPtr<IMFMediaBuffer> dxgi_buf;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                         nv12_tex_[pool_idx].get(), 0, FALSE, dxgi_buf.put()))) {
        return false;
    }

    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(dxgi_buf->QueryInterface(__uuidof(IMF2DBuffer), buf2d.put_void())) && buf2d) {
        DWORD buf_len = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&buf_len))) {
            dxgi_buf->SetCurrentLength(buf_len);
        }
    }

    ComPtr<IMFSample> in_sample;
    if (FAILED(MFCreateSample(in_sample.put()))) {
        return false;
    }
    in_sample->AddBuffer(dxgi_buf.get());
    in_sample->SetSampleTime(static_cast<LONGLONG>(frame_index_) * frame_dur_hns_);
    in_sample->SetSampleDuration(frame_dur_hns_);

    const bool want_idr = force_next_idr_ || ((frame_index_ % gop_frames_) == 0u);
    if (want_idr && codec_api_) {
        set_codec_u32(codec_api_.get(), CODECAPI_AVEncVideoForceKeyFrame, 1u);
        force_next_idr_ = false;
    }

    /* 3. Feed input and collect encoded Annex-B output */
    if (is_async_) {
        /* Drain any already-queued non-blocking events first */
        bool got_output = false;
        for (int i = 0; i < 8; ++i) {
            ComPtr<IMFMediaEvent> ev;
            if (FAILED(event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, ev.put())) || !ev) {
                break;
            }
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == METransformNeedInput) {
                ++pending_need_input_;
            } else if (met == METransformHaveOutput) {
                got_output = drain_output(chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info) || got_output;
            }
        }

        /* If MFT hasn't signaled NeedInput yet, wait briefly for NeedInput */
        int guard = 0;
        while (pending_need_input_ == 0u && guard++ < 8) {
            ComPtr<IMFMediaEvent> ev;
            if (FAILED(event_gen_->GetEvent(0, ev.put())) || !ev) {
                return got_output;
            }
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == METransformNeedInput) {
                ++pending_need_input_;
            } else if (met == METransformHaveOutput) {
                got_output = drain_output(chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info) || got_output;
            }
        }
        if (pending_need_input_ == 0u) {
            return got_output;
        }
        --pending_need_input_;

        if (FAILED(mft_->ProcessInput(in_stream_id_, in_sample.get(), 0))) {
            return got_output;
        }
        ++frame_index_;

        /*
         * Wait for the next MFT event:
         * - METransformHaveOutput -> emit immediately (0-frame pipeline delay).
         * - METransformNeedInput  -> MFT wants another priming frame; return immediately
         *                            instead of deadlocking inside GetEvent(0)!
         */
        ComPtr<IMFMediaEvent> ev;
        if (SUCCEEDED(event_gen_->GetEvent(0, ev.put())) && ev) {
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == METransformHaveOutput) {
                return drain_output(chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info);
            }
            if (met == METransformNeedInput) {
                ++pending_need_input_;
                /* Check if HaveOutput also arrived right behind NeedInput */
                ComPtr<IMFMediaEvent> ev2;
                if (SUCCEEDED(event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, ev2.put())) && ev2) {
                    MediaEventType met2 = MEUnknown;
                    ev2->GetType(&met2);
                    if (met2 == METransformHaveOutput) {
                        return drain_output(chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info);
                    }
                    if (met2 == METransformNeedInput) {
                        ++pending_need_input_;
                    }
                }
            }
        }
        return got_output;
    }

    /* Synchronous MFT fallback */
    if (FAILED(mft_->ProcessInput(in_stream_id_, in_sample.get(), 0))) {
        return false;
    }
    ++frame_index_;
    return drain_output(chunks, inline_chunk0, is_4k, slot_virtual_offset, out_info);
}

} /* namespace bmv::guest */
