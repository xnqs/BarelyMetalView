#pragma once

#include "com_ptr.hpp"
#include "hw_encoder.hpp"
#include "mem_ring.hpp"
#include "nv12_convert.hpp"
#include "nvfbc_backend.hpp"
#include "wgc_backend.hpp"

#include <bmv/protocol.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bmv::guest {

enum class CaptureBackend {
    Dxgi,  /* DXGI Desktop Duplication (default; supports Secure Desktop & separate HW cursor) */
    Wgc,   /* Windows.Graphics.Capture (free-threaded, Win10 1903+/Win11, auto-fallback to DXGI on Winlogon) */
    Nvfbc  /* Opt-in NVIDIA Framebuffer Capture via NvFBC64.dll (Quadro/Workstation/vGPU; fallback to DXGI) */
};

struct CaptureConfig {
    uint32_t       adapter_index = 0;
    uint32_t       output_index  = 0;
    bmv_format_t   format        = BMV_FMT_RAW_NV12;
    CaptureBackend capture       = CaptureBackend::Dxgi;
    EncoderBackend encoder       = EncoderBackend::Auto;
    bool           intra_refresh = true; /* Enable Cyclic Intra-Refresh on native NVENC/AMF */
    uint32_t       preset_level  = 3;    /* Native NVENC P1..P7 / AMF quality tier (default: 3 = P3) */
    uint32_t       slot_count    = 4;
    bool           enable_cursor = true;
    PageMode       page_mode     = PageMode::Auto;
    uint32_t       bitrate_mbps  = 25; /* Phase 2 H.264/HEVC target bitrate (Mbps) */
    uint32_t       gop_frames    = 30; /* Phase 2 IDR keyframe interval in frames */
    uint32_t       max_fps       = 0;  /* 0 = auto-pace to display refresh rate (prevents 300fps game GPU starvation) */
};

enum class CaptureStepResult {
    Ok,
    Timeout,
    AccessLost,
    FatalError
};

class DxgiCapture {
public:
    DxgiCapture() = default;
    ~DxgiCapture() { shutdown(); }

    DxgiCapture(const DxgiCapture &)            = delete;
    DxgiCapture &operator=(const DxgiCapture &) = delete;

    bool initialize(const CaptureConfig &cfg, MemRing &ring);
    void shutdown() noexcept;

    CaptureStepResult capture_once(MemRing &ring, uint32_t timeout_ms);

private:
    uint32_t query_refresh_mhz(const DXGI_OUTPUT_DESC &desc) const;
    bool attach_capture_thread_to_input_desktop();
    bool input_desktop_changed() const;
    void update_cursor(const DXGI_OUTDUPL_FRAME_INFO &info, MemRing &ring);
    void clear_separate_cursor_plane(MemRing &ring);
    void start_cursor_thread(MemRing &ring);
    void stop_cursor_thread() noexcept;
    void cursor_thread_loop(MemRing *ring);

    CaptureConfig  cfg_{};
    CaptureBackend active_backend_ = CaptureBackend::Dxgi;
    int32_t        desktop_left_   = 0;
    int32_t       desktop_top_   = 0;
    uint32_t      width_         = 0;
    uint32_t      height_        = 0;
    uint32_t      refresh_mhz_   = 60000;
    uint64_t      frame_seq_        = 0;
    uint64_t      cursor_seq_       = 0; /* always even when stable; odd while writing */
    uint64_t      shape_seq_        = 0;
    int64_t       qpc_freq_               = 1;
    int64_t       last_capture_qpc_       = 0;
    int64_t       last_publish_qpc_       = 0;
    int64_t       last_idr_qpc_           = 0;
    int64_t       min_frame_qpc_          = 0;
    HANDLE        pace_timer_             = nullptr;
    uint32_t      idle_timeouts_          = 0;
    uint32_t      encode_retry_count_     = 0;
    bool          first_frame_            = true;
    bool          has_cached_frame_       = false;
    bool          pending_encode_retry_   = false;
    bool          last_published_was_idr_ = false;
    bool          logged_denied_          = false;
    HDESK         held_desktop_  = nullptr;
    std::wstring  desktop_name_;

    /* Shared cursor state synchronized between DXGI thread and 1000 Hz cursor-pos thread */
    std::mutex        cursor_mtx_;
    std::atomic<bool> cursor_thread_run_{false};
    std::thread       cursor_thread_;
    int32_t           cur_hot_x_   = 0;
    int32_t           cur_hot_y_   = 0;
    int32_t           cur_last_x_  = INT32_MIN;
    int32_t           cur_last_y_  = INT32_MIN;
    bool              cur_visible_ = false;
    bool              cur_has_shape_ = false;

    ComPtr<ID3D11Device>           device_;
    ComPtr<ID3D11DeviceContext>    context_;
    ComPtr<IDXGIOutputDuplication> dupl_;
    ComPtr<ID3D11Texture2D>        capture_copy_tex_;

    WgcBackend           wgc_;
    NvfbcBackend         nvfbc_;
    FrameConverter       converter_;
    HwEncoder            encoder_;
    bool                 use_encoder_ = false;
    bool                 logged_backend_ = false;
    CaptureBackend       last_logged_backend_ = CaptureBackend::Dxgi;
    std::vector<uint8_t> cursor_scratch_;
    std::vector<RECT>    dirty_scratch_;
};

} /* namespace bmv::guest */
