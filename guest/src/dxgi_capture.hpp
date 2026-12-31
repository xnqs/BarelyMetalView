#pragma once

#include "com_ptr.hpp"
#include "mem_ring.hpp"
#include "nv12_convert.hpp"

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

struct CaptureConfig {
    uint32_t     adapter_index = 0;
    uint32_t     output_index  = 0;
    bmv_format_t format        = BMV_FMT_RAW_NV12;
    uint32_t     slot_count    = 4;
    bool         enable_cursor = true;
    PageMode     page_mode     = PageMode::Auto;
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
    void start_cursor_thread(MemRing &ring);
    void stop_cursor_thread() noexcept;
    void cursor_thread_loop(MemRing *ring);

    CaptureConfig cfg_{};
    int32_t       desktop_left_  = 0;
    int32_t       desktop_top_   = 0;
    uint32_t      width_         = 0;
    uint32_t      height_        = 0;
    uint32_t      refresh_mhz_   = 60000;
    uint64_t      frame_seq_     = 0;
    uint64_t      cursor_seq_    = 0; /* always even when stable; odd while writing */
    uint64_t      shape_seq_     = 0;
    uint32_t      idle_timeouts_ = 0;
    bool          first_frame_   = true;
    bool          logged_denied_ = false;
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

    FrameConverter converter_;
    std::vector<uint8_t> cursor_scratch_;
    std::vector<RECT>    dirty_scratch_;
};

} /* namespace bmv::guest */
