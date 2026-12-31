#include "nv12_convert.hpp"

#include <bmv/seqlock.hpp>

#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>

namespace bmv::guest {

namespace {

/*
 * Full-range BT.709 RGB -> NV12 compute shader (one thread per 2x2 pixel block).
 * Matched with exact inverse coefficients in the Linux host GLSL fragment shader.
 */
constexpr const char *kBgraToNv12Hlsl = R"HLSL(
Texture2D<float4> srcTex : register(t0);
RWTexture2D<unorm float>  outY  : register(u0);
RWTexture2D<unorm float2> outUV : register(u1);

cbuffer Params : register(b0) {
    uint width;
    uint height;
    uint pad0;
    uint pad1;
};

float luma709(float3 rgb) {
    return saturate(0.2126f * rgb.r + 0.7152f * rgb.g + 0.0722f * rgb.b);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint px = dtid.x * 2u;
    uint py = dtid.y * 2u;
    if (px + 1u >= width || py + 1u >= height) {
        return;
    }

    float3 c00 = srcTex.Load(int3(px,      py,      0)).rgb;
    float3 c10 = srcTex.Load(int3(px + 1u, py,      0)).rgb;
    float3 c01 = srcTex.Load(int3(px,      py + 1u, 0)).rgb;
    float3 c11 = srcTex.Load(int3(px + 1u, py + 1u, 0)).rgb;

    outY[uint2(px,      py     )] = luma709(c00);
    outY[uint2(px + 1u, py     )] = luma709(c10);
    outY[uint2(px,      py + 1u)] = luma709(c01);
    outY[uint2(px + 1u, py + 1u)] = luma709(c11);

    float3 avg = 0.25f * (c00 + c10 + c01 + c11);
    float u = saturate(-0.114572f * avg.r - 0.385428f * avg.g + 0.500000f * avg.b + 0.5f);
    float v = saturate( 0.500000f * avg.r - 0.454153f * avg.g - 0.045847f * avg.b + 0.5f);
    outUV[dtid.xy] = float2(u, v);
}
)HLSL";

struct CsParams {
    uint32_t width;
    uint32_t height;
    uint32_t pad0;
    uint32_t pad1;
};

/* Tightly pack a 2D mapped surface directly into the scattered chunk ring */
bool write_surface_rows_to_ring(std::span<uint8_t *const> chunks,
                                bool is_4k,
                                uint64_t dst_virtual_offset,
                                const uint8_t *src_data,
                                uint32_t src_row_pitch,
                                uint32_t dst_row_bytes,
                                uint32_t rows) noexcept {
    if (src_row_pitch == dst_row_bytes) {
        return bmv::ring_write(chunks, false, dst_virtual_offset,
                               src_data, static_cast<size_t>(dst_row_bytes) * rows, is_4k);
    }
    uint64_t dst_pos = dst_virtual_offset;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t *row_ptr = src_data + static_cast<size_t>(y) * src_row_pitch;
        if (!bmv::ring_write(chunks, false, dst_pos, row_ptr, dst_row_bytes, is_4k)) {
            return false;
        }
        dst_pos += dst_row_bytes;
    }
    return true;
}

} /* namespace */

void FrameConverter::reset() noexcept {
    bgra_staging_.reset();
    src_srv_.reset();
    src_srv_tex_.reset();
    y_uav_.reset();
    y_uav_tex_.reset();
    uv_uav_.reset();
    uv_uav_tex_.reset();
    y_staging_.reset();
    uv_staging_.reset();
    cs_bgra_to_nv12_.reset();
    cs_params_.reset();
    format_     = BMV_FMT_NONE;
    out_width_  = 0;
    out_height_ = 0;
    slot_bytes_ = 0;
}

bool FrameConverter::initialize(ID3D11Device *device,
                                uint32_t width,
                                uint32_t height,
                                bmv_format_t format) {
    reset();
    if (device == nullptr || width == 0u || height == 0u ||
        width > BMV_MAX_WIDTH || height > BMV_MAX_HEIGHT) {
        return false;
    }

    format_ = format;
    if (format == BMV_FMT_RAW_BGRA) {
        out_width_  = width;
        out_height_ = height;
        slot_bytes_ = out_width_ * out_height_ * 4u;
        return init_bgra(device);
    }
    if (format == BMV_FMT_RAW_NV12) {
        out_width_  = width & ~1u;
        out_height_ = height & ~1u;
        if (out_width_ == 0u || out_height_ == 0u) {
            return false;
        }
        slot_bytes_ = out_width_ * out_height_ + (out_width_ * (out_height_ / 2u));
        return init_nv12(device);
    }

    std::fprintf(stderr, "[bmv-guest] Unsupported Phase 1 format: %u\n", static_cast<unsigned>(format));
    return false;
}

bool FrameConverter::init_bgra(ID3D11Device *device) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width              = out_width_;
    desc.Height             = out_height_;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count   = 1;
    desc.Usage              = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;

    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, bgra_staging_.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] CreateTexture2D(BGRA staging) failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool FrameConverter::init_nv12(ID3D11Device *device) {
    /* 1. Compile BGRA->NV12 compute shader */
    ComPtr<ID3DBlob> cs_blob;
    ComPtr<ID3DBlob> err_blob;
    HRESULT hr = D3DCompile(
        kBgraToNv12Hlsl,
        std::strlen(kBgraToNv12Hlsl),
        "bgra_to_nv12.hlsl",
        nullptr,
        nullptr,
        "main",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        cs_blob.put(),
        err_blob.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] D3DCompile(NV12 CS) failed: 0x%08lx (%s)\n",
                     static_cast<unsigned long>(hr),
                     err_blob ? static_cast<const char *>(err_blob->GetBufferPointer()) : "no details");
        return false;
    }

    hr = device->CreateComputeShader(
        cs_blob->GetBufferPointer(),
        cs_blob->GetBufferSize(),
        nullptr,
        cs_bgra_to_nv12_.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] CreateComputeShader failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    /* 2. Constant buffer */
    CsParams params{out_width_, out_height_, 0u, 0u};
    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(CsParams);
    cb_desc.Usage     = D3D11_USAGE_IMMUTABLE;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cb_init{};
    cb_init.pSysMem = &params;
    hr = device->CreateBuffer(&cb_desc, &cb_init, cs_params_.put());
    if (FAILED(hr)) {
        return false;
    }

    /* 3. VRAM source copy texture with SRV binding (guaranteed compatible with all DXGI outputs) */
    D3D11_TEXTURE2D_DESC src_desc{};
    src_desc.Width            = out_width_;
    src_desc.Height           = out_height_;
    src_desc.MipLevels        = 1;
    src_desc.ArraySize        = 1;
    src_desc.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    src_desc.SampleDesc.Count = 1;
    src_desc.Usage            = D3D11_USAGE_DEFAULT;
    src_desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&src_desc, nullptr, src_srv_tex_.put()))) {
        return false;
    }
    if (FAILED(device->CreateShaderResourceView(src_srv_tex_.get(), nullptr, src_srv_.put()))) {
        return false;
    }

    /* 4. Y plane UAV + staging */
    D3D11_TEXTURE2D_DESC y_desc{};
    y_desc.Width            = out_width_;
    y_desc.Height           = out_height_;
    y_desc.MipLevels        = 1;
    y_desc.ArraySize        = 1;
    y_desc.Format           = DXGI_FORMAT_R8_UNORM;
    y_desc.SampleDesc.Count = 1;
    y_desc.Usage            = D3D11_USAGE_DEFAULT;
    y_desc.BindFlags        = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&y_desc, nullptr, y_uav_tex_.put()))) {
        return false;
    }
    if (FAILED(device->CreateUnorderedAccessView(y_uav_tex_.get(), nullptr, y_uav_.put()))) {
        return false;
    }
    y_desc.Usage          = D3D11_USAGE_STAGING;
    y_desc.BindFlags      = 0;
    y_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&y_desc, nullptr, y_staging_.put()))) {
        return false;
    }

    /* 5. UV plane UAV + staging (half width x half height, R8G8_UNORM = interleaved UV) */
    D3D11_TEXTURE2D_DESC uv_desc{};
    uv_desc.Width            = out_width_ / 2u;
    uv_desc.Height           = out_height_ / 2u;
    uv_desc.MipLevels        = 1;
    uv_desc.ArraySize        = 1;
    uv_desc.Format           = DXGI_FORMAT_R8G8_UNORM;
    uv_desc.SampleDesc.Count = 1;
    uv_desc.Usage            = D3D11_USAGE_DEFAULT;
    uv_desc.BindFlags        = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&uv_desc, nullptr, uv_uav_tex_.put()))) {
        return false;
    }
    if (FAILED(device->CreateUnorderedAccessView(uv_uav_tex_.get(), nullptr, uv_uav_.put()))) {
        return false;
    }
    uv_desc.Usage          = D3D11_USAGE_STAGING;
    uv_desc.BindFlags      = 0;
    uv_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&uv_desc, nullptr, uv_staging_.put()))) {
        return false;
    }

    return true;
}

bool FrameConverter::extract_to_ring(ID3D11DeviceContext *ctx,
                                     ID3D11Texture2D *src_tex,
                                     std::span<uint8_t *const> chunks,
                                     bool is_4k,
                                     uint64_t slot_virtual_offset,
                                     ExtractedFrameInfo &out_info) {
    if (ctx == nullptr || src_tex == nullptr) {
        return false;
    }

    if (format_ == BMV_FMT_RAW_BGRA) {
        ctx->CopyResource(bgra_staging_.get(), src_tex);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(bgra_staging_.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }

        const uint32_t row_bytes = out_width_ * 4u;
        const bool ok = write_surface_rows_to_ring(
            chunks,
            is_4k,
            slot_virtual_offset,
            static_cast<const uint8_t *>(mapped.pData),
            mapped.RowPitch,
            row_bytes,
            out_height_);
        ctx->Unmap(bgra_staging_.get(), 0);
        if (!ok) {
            return false;
        }

        out_info.width         = out_width_;
        out_info.height        = out_height_;
        out_info.stride_y      = row_bytes;
        out_info.stride_uv     = 0u;
        out_info.uv_offset     = 0u;
        out_info.payload_bytes = slot_bytes_;
        return true;
    }

    if (format_ == BMV_FMT_RAW_NV12) {
        /* Copy desktop texture (cropped to even dimensions if odd) into SRV texture */
        D3D11_BOX src_box{};
        src_box.left   = 0;
        src_box.top    = 0;
        src_box.front  = 0;
        src_box.right  = out_width_;
        src_box.bottom = out_height_;
        src_box.back   = 1;
        ctx->CopySubresourceRegion(src_srv_tex_.get(), 0, 0, 0, 0, src_tex, 0, &src_box);

        ID3D11ShaderResourceView *srvs[1]  = {src_srv_.get()};
        ID3D11UnorderedAccessView *uavs[2] = {y_uav_.get(), uv_uav_.get()};
        ID3D11Buffer *cbs[1]               = {cs_params_.get()};

        ctx->CSSetShader(cs_bgra_to_nv12_.get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetShaderResources(0, 1, srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

        const uint32_t gx = ((out_width_ / 2u) + 7u) / 8u;
        const uint32_t gy = ((out_height_ / 2u) + 7u) / 8u;
        ctx->Dispatch(gx, gy, 1u);

        /* Unbind UAVs/SRVs cleanly */
        ID3D11ShaderResourceView *null_srvs[1]  = {nullptr};
        ID3D11UnorderedAccessView *null_uavs[2] = {nullptr, nullptr};
        ctx->CSSetShaderResources(0, 1, null_srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);

        ctx->CopyResource(y_staging_.get(), y_uav_tex_.get());
        ctx->CopyResource(uv_staging_.get(), uv_uav_tex_.get());

        D3D11_MAPPED_SUBRESOURCE map_y{};
        if (FAILED(ctx->Map(y_staging_.get(), 0, D3D11_MAP_READ, 0, &map_y))) {
            return false;
        }
        const bool ok_y = write_surface_rows_to_ring(
            chunks,
            is_4k,
            slot_virtual_offset,
            static_cast<const uint8_t *>(map_y.pData),
            map_y.RowPitch,
            out_width_,
            out_height_);
        ctx->Unmap(y_staging_.get(), 0);
        if (!ok_y) {
            return false;
        }

        const uint32_t uv_offset = out_width_ * out_height_;
        D3D11_MAPPED_SUBRESOURCE map_uv{};
        if (FAILED(ctx->Map(uv_staging_.get(), 0, D3D11_MAP_READ, 0, &map_uv))) {
            return false;
        }
        const bool ok_uv = write_surface_rows_to_ring(
            chunks,
            is_4k,
            slot_virtual_offset + uv_offset,
            static_cast<const uint8_t *>(map_uv.pData),
            map_uv.RowPitch,
            out_width_, /* (out_width / 2) * 2 bytes per RG8 texel == out_width */
            out_height_ / 2u);
        ctx->Unmap(uv_staging_.get(), 0);
        if (!ok_uv) {
            return false;
        }

        out_info.width         = out_width_;
        out_info.height        = out_height_;
        out_info.stride_y      = out_width_;
        out_info.stride_uv     = out_width_;
        out_info.uv_offset     = uv_offset;
        out_info.payload_bytes = slot_bytes_;
        return true;
    }

    return false;
}

} /* namespace bmv::guest */
