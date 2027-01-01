#include "dxgi_capture.hpp"

#include <bmv/seqlock.hpp>

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>

namespace bmv::guest {

namespace {

bmv_cursor_type_t map_dxgi_cursor_type(UINT type) noexcept {
    switch (type) {
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
            return BMV_CURSOR_MONOCHROME;
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
            return BMV_CURSOR_COLOR;
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
            return BMV_CURSOR_MASKED_COLOR;
        default:
            return BMV_CURSOR_NONE;
    }
}

struct FrameReleaseGuard {
    IDXGIOutputDuplication *dupl = nullptr;
    void release_now() noexcept {
        if (dupl != nullptr) {
            dupl->ReleaseFrame();
            dupl = nullptr;
        }
    }
    ~FrameReleaseGuard() { release_now(); }
};

std::wstring query_desktop_name(HDESK desk) {
    if (desk == nullptr) {
        return {};
    }
    DWORD needed = 0;
    GetUserObjectInformationW(desk, UOI_NAME, nullptr, 0, &needed);
    if (needed == 0 || needed > 512) {
        return {};
    }
    std::wstring name(needed / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desk, UOI_NAME, name.data(), needed, &needed)) {
        return {};
    }
    while (!name.empty() && name.back() == L'\0') {
        name.pop_back();
    }
    return name;
}

HDESK open_active_input_desktop() noexcept {
    HDESK desk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (desk == nullptr) {
        desk = OpenInputDesktop(0, FALSE, GENERIC_READ);
    }
    return desk;
}

} /* namespace */

bool DxgiCapture::attach_capture_thread_to_input_desktop() {
    HDESK input = open_active_input_desktop();
    if (input == nullptr) {
        return false;
    }
    const std::wstring name = query_desktop_name(input);
    if (!SetThreadDesktop(input)) {
        CloseDesktop(input);
        return false;
    }
    if (held_desktop_ != nullptr) {
        CloseDesktop(held_desktop_);
    }
    held_desktop_ = input;
    desktop_name_ = name;
    return true;
}

bool DxgiCapture::input_desktop_changed() const {
    if (desktop_name_.empty()) {
        return false;
    }
    HDESK input = open_active_input_desktop();
    if (input == nullptr) {
        return false;
    }
    const std::wstring cur_name = query_desktop_name(input);
    CloseDesktop(input);
    return !cur_name.empty() && cur_name != desktop_name_;
}

void DxgiCapture::stop_cursor_thread() noexcept {
    cursor_thread_run_.store(false, std::memory_order_release);
    if (cursor_thread_.joinable()) {
        cursor_thread_.join();
    }
}

void DxgiCapture::start_cursor_thread(MemRing &ring) {
    stop_cursor_thread();
    if (!cfg_.enable_cursor) {
        return;
    }
    cursor_thread_run_.store(true, std::memory_order_release);
    cursor_thread_ = std::thread(&DxgiCapture::cursor_thread_loop, this, &ring);
}

/*
 * Dedicated cursor position publisher using GetCursorPos().
 * Runs at 250 Hz (4 ms) when cursor is visible on desktop, and backs off to 60 Hz (16 ms)
 * when cursor is hidden (e.g. inside 3D games) to avoid unnecessary KVM timer VM-exits.
 */
void DxgiCapture::cursor_thread_loop(MemRing *ring) {
    /* Attach cursor thread to the active input desktop (WinSta0\Default or WinSta0\Winlogon) */
    HDESK cursor_desk = open_active_input_desktop();
    if (cursor_desk != nullptr) {
        if (!SetThreadDesktop(cursor_desk)) {
            CloseDesktop(cursor_desk);
            cursor_desk = nullptr;
        }
    }

    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    while (cursor_thread_run_.load(std::memory_order_acquire)) {
        bool visible_now = false;
        {
            std::lock_guard<std::mutex> lock(cursor_mtx_);
            visible_now = cur_visible_ && cur_has_shape_;
        }

        const int64_t wait_hns = visible_now ? -40000 : -160000; /* 4 ms visible / 16 ms hidden */
        if (timer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = wait_hns;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, visible_now ? 8u : 20u);
        } else {
            Sleep(visible_now ? 4u : 16u);
        }

        if (!cursor_thread_run_.load(std::memory_order_acquire)) {
            break;
        }

        POINT pt{};
        if (!GetCursorPos(&pt)) {
            continue;
        }

        std::lock_guard<std::mutex> lock(cursor_mtx_);
        if (!cur_visible_ || !cur_has_shape_ || !ring->is_initialized()) {
            continue;
        }

        const int32_t nx = static_cast<int32_t>(pt.x) - desktop_left_ - cur_hot_x_;
        const int32_t ny = static_cast<int32_t>(pt.y) - desktop_top_ - cur_hot_y_;
        if (nx == cur_last_x_ && ny == cur_last_y_) {
            continue;
        }

        uint8_t *chunk0 = ring->chunk0();
        if (chunk0 == nullptr) {
            continue;
        }
        auto *ctrl = bmv::control_block_rw(chunk0);
        /* Odd/even seqlock: odd signals write-in-progress to host reader */
        bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_ + 1u);
        ctrl->cursor.x = nx;
        ctrl->cursor.y = ny;
        bmv::memory_fence_release();
        cursor_seq_ += 2u;
        bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_);

        cur_last_x_ = nx;
        cur_last_y_ = ny;
    }

    if (timer != nullptr) {
        CloseHandle(timer);
    }
    if (cursor_desk != nullptr) {
        CloseDesktop(cursor_desk);
    }
}

void DxgiCapture::shutdown() noexcept {
    stop_cursor_thread();
    wgc_.shutdown();
    nvfbc_.shutdown();
    dupl_.reset();
    capture_copy_tex_.reset();
    encoder_.reset();
    converter_.reset();
    context_.reset();
    device_.reset();
    active_backend_         = CaptureBackend::Dxgi;
    use_encoder_            = false;
    last_capture_qpc_       = 0;
    last_publish_qpc_       = 0;
    last_idr_qpc_           = 0;
    min_frame_qpc_          = 0;
    encode_retry_count_     = 0;
    has_cached_frame_       = false;
    pending_encode_retry_   = false;
    last_published_was_idr_ = false;
    if (held_desktop_ != nullptr) {
        CloseDesktop(held_desktop_);
        held_desktop_ = nullptr;
    }
    if (pace_timer_ != nullptr) {
        CloseHandle(pace_timer_);
        pace_timer_ = nullptr;
    }
    desktop_name_.clear();
    desktop_left_  = 0;
    desktop_top_   = 0;
    width_         = 0;
    height_        = 0;
    idle_timeouts_ = 0;
    first_frame_   = true;
    cur_hot_x_     = 0;
    cur_hot_y_     = 0;
    cur_last_x_    = INT32_MIN;
    cur_last_y_    = INT32_MIN;
    cur_visible_   = false;
    cur_has_shape_ = false;
}

uint32_t DxgiCapture::query_refresh_mhz(const DXGI_OUTPUT_DESC &desc) const {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency > 0u && dm.dmDisplayFrequency < 1000u) {
        return dm.dmDisplayFrequency * 1000u;
    }
    return 60000u;
}

bool DxgiCapture::initialize(const CaptureConfig &cfg, MemRing &ring) {
    shutdown();
    cfg_ = cfg;

    /*
     * Bind to the currently active input desktop (WinSta0\Default or WinSta0\Winlogon)
     * so a LocalSystem console worker seamlessly captures Logon, Lock, Ctrl+Alt+Del, and UAC.
     */
    attach_capture_thread_to_input_desktop();

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] CreateDXGIFactory1 failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(cfg.adapter_index, adapter.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] EnumAdapters1(%u) failed: 0x%08lx\n",
                     cfg.adapter_index, static_cast<unsigned long>(hr));
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    UINT dev_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (bmv_format_is_encoded(static_cast<uint32_t>(cfg.format))) {
        dev_flags |= D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    }
    hr = D3D11CreateDevice(
        adapter.get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        dev_flags,
        levels,
        static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
        D3D11_SDK_VERSION,
        device_.put(),
        &obtained,
        context_.put());
    if (FAILED(hr) && (dev_flags & D3D11_CREATE_DEVICE_VIDEO_SUPPORT) != 0u) {
        hr = D3D11CreateDevice(
            adapter.get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
            D3D11_SDK_VERSION,
            device_.put(),
            &obtained,
            context_.put());
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] D3D11CreateDevice failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    /* Required by Media Foundation hardware MFTs sharing our D3D11 device */
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread), mt.put_void())) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    /* Keep capture GPU priority gently below 3D games (priority 0) for smoother in-game pacing */
    ComPtr<IDXGIDevice> dxgi_dev;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), dxgi_dev.put_void())) && dxgi_dev) {
        dxgi_dev->SetGPUThreadPriority(-1);
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(cfg.output_index, output.put());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] EnumOutputs(%u) failed: 0x%08lx\n",
                     cfg.output_index, static_cast<unsigned long>(hr));
        return false;
    }

    DXGI_OUTPUT_DESC out_desc{};
    output->GetDesc(&out_desc);
    const LONG w = out_desc.DesktopCoordinates.right - out_desc.DesktopCoordinates.left;
    const LONG h = out_desc.DesktopCoordinates.bottom - out_desc.DesktopCoordinates.top;
    if (w <= 0 || h <= 0) {
        std::fprintf(stderr, "[bmv-guest] Output %u has no active desktop mode\n", cfg.output_index);
        return false;
    }

    desktop_left_ = static_cast<int32_t>(out_desc.DesktopCoordinates.left);
    desktop_top_  = static_cast<int32_t>(out_desc.DesktopCoordinates.top);
    width_        = static_cast<uint32_t>(w);
    height_       = static_cast<uint32_t>(h);
    refresh_mhz_  = query_refresh_mhz(out_desc);

    active_backend_ = CaptureBackend::Dxgi;
    const bool is_secure_desktop =
        (!desktop_name_.empty() && _wcsicmp(desktop_name_.c_str(), L"Default") != 0);

    if (cfg.capture == CaptureBackend::Wgc) {
        if (!is_secure_desktop && out_desc.Monitor != nullptr) {
            uint32_t wgc_w = 0;
            uint32_t wgc_h = 0;
            if (wgc_.initialize(device_.get(), out_desc.Monitor, cfg.enable_cursor, wgc_w, wgc_h)) {
                width_          = wgc_w;
                height_         = wgc_h;
                active_backend_ = CaptureBackend::Wgc;
            } else {
                std::fprintf(stderr,
                             "[bmv-guest] WGC init failed; falling back to DXGI Desktop Duplication\n");
            }
        } else if (is_secure_desktop) {
            std::puts("[bmv-guest] Secure Desktop active; using DXGI Desktop Duplication fallback");
        }
    } else if (cfg.capture == CaptureBackend::Nvfbc) {
        if (!is_secure_desktop &&
            nvfbc_.initialize(cfg.adapter_index, width_, height_, cfg.enable_cursor)) {
            active_backend_ = CaptureBackend::Nvfbc;
        } else if (is_secure_desktop) {
            std::puts("[bmv-guest] Secure Desktop active; using DXGI Desktop Duplication fallback");
        }
    }

    if (active_backend_ == CaptureBackend::Dxgi) {
        ComPtr<IDXGIOutput1> output1;
        hr = output->QueryInterface(__uuidof(IDXGIOutput1), output1.put_void());
        if (FAILED(hr)) {
            return false;
        }

        hr = output1->DuplicateOutput(device_.get(), dupl_.put());
        if (FAILED(hr)) {
            if (hr == E_ACCESSDENIED) {
                if (!logged_denied_) {
                    std::puts("[bmv-guest] Desktop unavailable (UAC / lock screen); waiting...");
                    logged_denied_ = true;
                }
            } else {
                std::fprintf(stderr, "[bmv-guest] DuplicateOutput failed: 0x%08lx\n",
                             static_cast<unsigned long>(hr));
            }
            return false;
        }
    }
    logged_denied_ = false;

    if (!logged_backend_ || last_logged_backend_ != active_backend_) {
        const char *backend_label = "DXGI Desktop Duplication";
        if (active_backend_ == CaptureBackend::Wgc) {
            backend_label = "WGC (Windows.Graphics.Capture, native cursor)";
        } else if (active_backend_ == CaptureBackend::Nvfbc) {
            backend_label = "NvFBC (NVFBC_TO_SYS ARGB, native cursor)";
        }
        std::printf("[bmv-guest] Capture backend: %s\n", backend_label);
        logged_backend_      = true;
        last_logged_backend_ = active_backend_;
    }

    use_encoder_ = (bmv_format_is_encoded(static_cast<uint32_t>(cfg.format)) != 0);
    uint32_t out_w      = 0;
    uint32_t out_h      = 0;
    uint32_t slot_bytes = 0;

    if (use_encoder_) {
        if (!encoder_.initialize(device_.get(), context_.get(), width_, height_,
                                 refresh_mhz_, cfg.format, cfg.bitrate_mbps, cfg.gop_frames,
                                 cfg.encoder, cfg.intra_refresh, cfg.preset_level)) {
            std::fprintf(stderr, "[bmv-guest] HwEncoder init failed\n");
            return false;
        }
        out_w      = encoder_.out_width();
        out_h      = encoder_.out_height();
        slot_bytes = encoder_.slot_bytes();
    } else {
        if (!converter_.initialize(device_.get(), width_, height_, cfg.format)) {
            std::fprintf(stderr, "[bmv-guest] FrameConverter init failed\n");
            return false;
        }
        out_w      = converter_.out_width();
        out_h      = converter_.out_height();
        slot_bytes = converter_.slot_bytes();
    }

    /* Local VRAM copy texture so we can release DXGI AcquireNextFrame in <0.05 ms (zero game jitter) */
    D3D11_TEXTURE2D_DESC copy_desc{};
    copy_desc.Width            = width_;
    copy_desc.Height           = height_;
    copy_desc.MipLevels        = 1;
    copy_desc.ArraySize        = 1;
    copy_desc.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    copy_desc.SampleDesc.Count = 1;
    copy_desc.Usage            = D3D11_USAGE_DEFAULT;
    copy_desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&copy_desc, nullptr, capture_copy_tex_.put()))) {
        std::fprintf(stderr, "[bmv-guest] CreateTexture2D(capture_copy_tex_) failed\n");
        return false;
    }

    LARGE_INTEGER qpc_freq{};
    QueryPerformanceFrequency(&qpc_freq);
    qpc_freq_ = std::max<int64_t>(qpc_freq.QuadPart, 1);

    /* Pace capture to target FPS (default: monitor refresh) so uncapped 300 FPS games don't saturate GPU */
    const uint32_t pace_fps = (cfg.max_fps > 0u)
        ? std::clamp<uint32_t>(cfg.max_fps, 15u, 240u)
        : std::clamp<uint32_t>((refresh_mhz_ + 500u) / 1000u, 30u, 240u);
    /*
     * Wake 25% before the next display vblank so AcquireNextFrame() is always armed
     * ahead of scanout (zero missed vblanks / HDMI lag) while still capping uncapped
     * 300+ FPS games to prevent GPU starvation.
     */
    min_frame_qpc_    = (qpc_freq_ * 75) / (static_cast<int64_t>(pace_fps) * 100);
    last_capture_qpc_ = 0;
    pace_timer_       = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    /*
     * Reuse the live MemRing across desktop switches (UAC / Ctrl+Alt+Del / Lock / Logon)
     * whenever resolution & format are unchanged — keeps 2 MiB MEM_LARGE_PAGES pinned
     * with zero host re-scan and zero black flash!
     */
    if (ring.matches(out_w, out_h, cfg.format, cfg.slot_count, slot_bytes)) {
        auto *ctrl        = bmv::control_block_rw(ring.chunk0());
        ctrl->refresh_mhz = refresh_mhz_;
        frame_seq_        = ctrl->frame_seq;
        cursor_seq_       = (ctrl->cursor_seq + 1u) & ~UINT64_C(1); /* ensure even */
        shape_seq_        = ctrl->cursor.shape_seq;
        if (ctrl->cursor.shape_type != BMV_CURSOR_NONE) {
            cur_hot_x_     = ctrl->cursor.hot_x;
            cur_hot_y_     = ctrl->cursor.hot_y;
            cur_visible_   = (ctrl->cursor.visible != 0u);
            cur_has_shape_ = true;
        }
    } else {
        frame_seq_  = 0;
        cursor_seq_ = 0;
        shape_seq_  = 0;
        if (!ring.initialize(out_w,
                             out_h,
                             refresh_mhz_,
                             cfg.format,
                             cfg.slot_count,
                             slot_bytes,
                             static_cast<uint64_t>(qpc_freq.QuadPart),
                             cfg.page_mode)) {
            return false;
        }
    }

    cursor_scratch_.reserve(BMV_MAX_CURSOR_BYTES);
    dirty_scratch_.resize(BMV_MAX_DIRTY_RECTS);
    if (active_backend_ == CaptureBackend::Dxgi) {
        start_cursor_thread(ring);
    } else {
        /* WGC and NvFBC composite cursor natively; hide separate cursor plane to prevent double cursor */
        clear_separate_cursor_plane(ring);
    }
    return true;
}

void DxgiCapture::clear_separate_cursor_plane(MemRing &ring) {
    std::lock_guard<std::mutex> lock(cursor_mtx_);
    uint8_t *chunk0 = ring.chunk0();
    if (chunk0 == nullptr) {
        return;
    }
    auto *ctrl = bmv::control_block_rw(chunk0);
    bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_ + 1u);
    ctrl->cursor.visible    = 0u;
    ctrl->cursor.shape_type = BMV_CURSOR_NONE;
    bmv::memory_fence_release();
    cursor_seq_ += 2u;
    bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_);
    cur_visible_   = false;
    cur_has_shape_ = false;
}

void DxgiCapture::update_cursor(const DXGI_OUTDUPL_FRAME_INFO &info, MemRing &ring) {
    if (!cfg_.enable_cursor || info.LastMouseUpdateTime.QuadPart == 0) {
        return;
    }

    /* Fetch shape outside the mutex so the 1000 Hz position thread never blocks on DXGI */
    bool has_new_shape = false;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
    UINT required = 0;
    bmv_cursor_type_t ctype = BMV_CURSOR_NONE;

    if (info.PointerShapeBufferSize > 0u && info.PointerShapeBufferSize <= BMV_MAX_CURSOR_BYTES) {
        cursor_scratch_.resize(info.PointerShapeBufferSize);
        const HRESULT hr = dupl_->GetFramePointerShape(
            info.PointerShapeBufferSize,
            cursor_scratch_.data(),
            &required,
            &shape_info);
        if (SUCCEEDED(hr) && required > 0u && required <= BMV_MAX_CURSOR_BYTES) {
            ctype = map_dxgi_cursor_type(shape_info.Type);
            if (ctype != BMV_CURSOR_NONE && shape_info.Width <= BMV_MAX_CURSOR_DIM) {
                has_new_shape = true;
            }
        }
    }

    std::lock_guard<std::mutex> lock(cursor_mtx_);
    uint8_t *chunk0 = ring.chunk0();
    if (chunk0 == nullptr) {
        return;
    }
    auto *ctrl      = bmv::control_block_rw(chunk0);

    /* Write new cursor shape into the inactive double buffer BEFORE opening the seqlock */
    uint64_t next_shape_seq = shape_seq_;
    if (has_new_shape) {
        next_shape_seq = shape_seq_ + 1u;
        if (!bmv::cursor_write(ring.chunks(), ring.is_4k(), next_shape_seq,
                               cursor_scratch_.data(), required)) {
            has_new_shape = false;
        } else {
            bmv::memory_fence_release();
        }
    }

    /* Odd/even seqlock guarantees host never snapshots half-updated cursor metadata */
    bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_ + 1u);

    auto &cur         = ctrl->cursor;
    cur.x             = static_cast<int32_t>(info.PointerPosition.Position.x);
    cur.y             = static_cast<int32_t>(info.PointerPosition.Position.y);
    cur.visible       = info.PointerPosition.Visible ? 1u : 0u;
    cur.timestamp_qpc = static_cast<uint64_t>(info.LastMouseUpdateTime.QuadPart);

    if (has_new_shape) {
        cur.shape_type  = static_cast<uint32_t>(ctype);
        cur.shape_w     = shape_info.Width;
        cur.shape_h     = shape_info.Height;
        cur.shape_pitch = shape_info.Pitch;
        cur.shape_bytes = required;
        cur.hot_x       = static_cast<int32_t>(shape_info.HotSpot.x);
        cur.hot_y       = static_cast<int32_t>(shape_info.HotSpot.y);
        cur.shape_seq   = next_shape_seq;
        shape_seq_      = next_shape_seq;

        cur_hot_x_     = cur.hot_x;
        cur_hot_y_     = cur.hot_y;
        cur_has_shape_ = true;
    }

    cur_visible_ = (cur.visible != 0u);
    cur_last_x_  = cur.x;
    cur_last_y_  = cur.y;

    bmv::memory_fence_release();
    cursor_seq_ += 2u;
    bmv::atomic_store_release(&ctrl->cursor_seq, cursor_seq_);
}

CaptureStepResult DxgiCapture::capture_once(MemRing &ring, uint32_t timeout_ms) {
    /*
     * Sleep BEFORE calling AcquireNextFrame() when we are ahead of the target capture cadence.
     * Prevents pounding DWM with hundreds of AcquireNextFrame/ReleaseFrame IPC calls per second
     * and prevents busy-spinning a vCPU core when a 3D game renders faster than display Hz.
     */
    if (!first_frame_ && last_capture_qpc_ != 0 && min_frame_qpc_ > 0) {
        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        const int64_t elapsed = now_qpc.QuadPart - last_capture_qpc_;
        if (elapsed < min_frame_qpc_) {
            const int64_t remain_hns = ((min_frame_qpc_ - elapsed) * INT64_C(10000000)) / qpc_freq_;
            if (remain_hns > 5000) { /* > 0.5 ms remaining */
                if (pace_timer_ != nullptr) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -remain_hns;
                    SetWaitableTimer(pace_timer_, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(pace_timer_, 32u);
                } else {
                    const DWORD ms = static_cast<DWORD>(remain_hns / 10000);
                    if (ms > 0u) {
                        Sleep(ms);
                    }
                }
            }
        }
    }

    ID3D11Texture2D *copy_dst = (use_encoder_ && encoder_.input_bgra_texture() != nullptr)
        ? encoder_.input_bgra_texture()
        : capture_copy_tex_.get();
    const uint32_t copy_w = use_encoder_ ? encoder_.out_width() : width_;
    const uint32_t copy_h = use_encoder_ ? encoder_.out_height() : height_;

    uint64_t   frame_timestamp_qpc = 0;
    uint32_t   dirty_valid         = 0;
    bmv_rect_t dirty_rects[BMV_MAX_DIRTY_RECTS]{};
    bool       reencode_cached     = false;

    auto maybe_reencode_cached = [&]() -> bool {
        if (!use_encoder_ || !has_cached_frame_) {
            return false;
        }
        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        if (pending_encode_retry_) {
            frame_timestamp_qpc = static_cast<uint64_t>(now_qpc.QuadPart);
            last_capture_qpc_   = now_qpc.QuadPart;
            return true;
        }
        /*
         * When desktop pixels go idle after a P-frame (e.g. after switching windows or before
         * bmv-host connects), publish one crisp settling IDR after 250 ms so:
         *  1. bmv-host always attaches instantly without having to move windows around.
         *  2. Any host seq_gap during a window-switch burst self-heals within 250 ms.
         *  3. Zero frames/sec are emitted while idle afterward (last_published_was_idr_ == true).
         */
        if (!last_published_was_idr_ && last_publish_qpc_ > 0 &&
            (now_qpc.QuadPart - last_publish_qpc_) >= (qpc_freq_ / 4)) {
            encoder_.force_keyframe();
            frame_timestamp_qpc = static_cast<uint64_t>(now_qpc.QuadPart);
            last_capture_qpc_   = now_qpc.QuadPart;
            return true;
        }
        return false;
    };

    if (active_backend_ == CaptureBackend::Wgc) {
        const auto wres = wgc_.acquire_to_texture(
            context_.get(), copy_dst, copy_w, copy_h, timeout_ms, frame_timestamp_qpc);
        if (wres == WgcAcquireResult::Timeout) {
            if (++idle_timeouts_ >= 5u) {
                idle_timeouts_ = 0u;
                if (input_desktop_changed()) {
                    return CaptureStepResult::AccessLost;
                }
            }
            if (!maybe_reencode_cached()) {
                return CaptureStepResult::Timeout;
            }
            reencode_cached = true;
        } else {
            idle_timeouts_ = 0u;
            if (wres == WgcAcquireResult::AccessLost) {
                return CaptureStepResult::AccessLost;
            }
            LARGE_INTEGER now_qpc{};
            QueryPerformanceCounter(&now_qpc);
            last_capture_qpc_   = now_qpc.QuadPart;
            has_cached_frame_   = true;
            encode_retry_count_ = 0u;
        }
    } else if (active_backend_ == CaptureBackend::Nvfbc) {
        const auto nres = nvfbc_.acquire_to_texture(
            context_.get(), copy_dst, copy_w, copy_h, timeout_ms, frame_timestamp_qpc);
        if (nres == NvfbcAcquireResult::Timeout) {
            if (++idle_timeouts_ >= 5u) {
                idle_timeouts_ = 0u;
                if (input_desktop_changed()) {
                    return CaptureStepResult::AccessLost;
                }
            }
            if (!maybe_reencode_cached()) {
                return CaptureStepResult::Timeout;
            }
            reencode_cached = true;
        } else {
            idle_timeouts_ = 0u;
            if (nres == NvfbcAcquireResult::AccessLost) {
                return CaptureStepResult::AccessLost;
            }
            LARGE_INTEGER now_qpc{};
            QueryPerformanceCounter(&now_qpc);
            last_capture_qpc_   = now_qpc.QuadPart;
            has_cached_frame_   = true;
            encode_retry_count_ = 0u;
        }
    } else {
        DXGI_OUTDUPL_FRAME_INFO frame_info{};
        ComPtr<IDXGIResource> desktop_res;

        const HRESULT hr = dupl_->AcquireNextFrame(timeout_ms, &frame_info, desktop_res.put());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            /* Periodically verify the active input desktop hasn't switched silently */
            if (++idle_timeouts_ >= 5u) {
                idle_timeouts_ = 0u;
                if (input_desktop_changed()) {
                    return CaptureStepResult::AccessLost;
                }
            }
            if (!maybe_reencode_cached()) {
                return CaptureStepResult::Timeout;
            }
            reencode_cached = true;
        } else if (hr == DXGI_ERROR_ACCESS_LOST) {
            idle_timeouts_ = 0u;
            return CaptureStepResult::AccessLost;
        } else if (FAILED(hr)) {
            idle_timeouts_ = 0u;
            std::fprintf(stderr, "[bmv-guest] AcquireNextFrame failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            return CaptureStepResult::AccessLost;
        } else {
            idle_timeouts_ = 0u;
            FrameReleaseGuard release_guard{dupl_.get()};

            /* 1. Publish cursor shape / visibility updates */
            update_cursor(frame_info, ring);

            /* 2. Publish desktop frame if pixels changed (or initial frame) */
            const bool has_frame = first_frame_ ||
                                   frame_info.LastPresentTime.QuadPart != 0 ||
                                   frame_info.AccumulatedFrames > 0u;
            if (!has_frame) {
                release_guard.release_now();
                if (!maybe_reencode_cached()) {
                    return CaptureStepResult::Ok;
                }
                reencode_cached = true;
            } else {
                LARGE_INTEGER now_qpc{};
                QueryPerformanceCounter(&now_qpc);

                ComPtr<ID3D11Texture2D> desktop_tex;
                if (FAILED(desktop_res->QueryInterface(__uuidof(ID3D11Texture2D), desktop_tex.put_void()))) {
                    return CaptureStepResult::Ok;
                }

                /* Collect dirty rects while DXGI frame is still acquired (raw modes only) */
                if (!use_encoder_ && !first_frame_ && frame_info.TotalMetadataBufferSize > 0u) {
                    UINT dirty_bytes = 0;
                    const UINT cap_bytes = static_cast<UINT>(dirty_scratch_.size() * sizeof(RECT));
                    if (SUCCEEDED(dupl_->GetFrameDirtyRects(cap_bytes, dirty_scratch_.data(), &dirty_bytes))) {
                        const uint32_t count = std::min<uint32_t>(
                            dirty_bytes / static_cast<UINT>(sizeof(RECT)),
                            BMV_MAX_DIRTY_RECTS);
                        for (uint32_t i = 0; i < count; ++i) {
                            const RECT &r = dirty_scratch_[i];
                            if (r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top) {
                                const uint32_t rx = std::min<uint32_t>(static_cast<uint32_t>(r.right), converter_.out_width());
                                const uint32_t ry = std::min<uint32_t>(static_cast<uint32_t>(r.bottom), converter_.out_height());
                                const uint32_t lx = static_cast<uint32_t>(r.left);
                                const uint32_t ty = static_cast<uint32_t>(r.top);
                                if (lx < rx && ty < ry) {
                                    dirty_rects[dirty_valid++] = {lx, ty, rx, ry};
                                }
                            }
                        }
                    }
                }

                /*
                 * Copy DXGI swapchain surface directly into our private VRAM texture (straight into
                 * HwEncoder's input BGRA texture when encoding to eliminate a redundant 1080p VRAM copy)
                 * and IMMEDIATELY release AcquireNextFrame BEFORE NVENC/AMF/MF/staging Map()!
                 */
                D3D11_BOX copy_box{};
                copy_box.left   = 0;
                copy_box.top    = 0;
                copy_box.front  = 0;
                copy_box.right  = copy_w;
                copy_box.bottom = copy_h;
                copy_box.back   = 1;
                context_->CopySubresourceRegion(copy_dst, 0, 0, 0, 0, desktop_tex.get(), 0, &copy_box);
                desktop_tex.reset();
                desktop_res.reset();
                release_guard.release_now();

                frame_timestamp_qpc = static_cast<uint64_t>(frame_info.LastPresentTime.QuadPart);
                last_capture_qpc_   = now_qpc.QuadPart;
                has_cached_frame_   = true;
                encode_retry_count_ = 0u;
            }
        }
    }
    (void)reencode_cached;

    const uint64_t next_seq  = frame_seq_ + 1u;
    const uint32_t slot_idx  = static_cast<uint32_t>(next_seq % ring.slot_count());
    const uint64_t slot_voff = static_cast<uint64_t>(slot_idx) * ring.slot_bytes();

    auto *ctrl = bmv::control_block_rw(ring.chunk0());
    bmv_slot_desc_t desc{};
    desc.seq           = next_seq;
    desc.timestamp_qpc = frame_timestamp_qpc;

    if (use_encoder_) {
        LARGE_INTEGER enc_qpc{};
        QueryPerformanceCounter(&enc_qpc);
        /* Guarantee <= 1.0 s wall-clock attach/recovery IDR even at low/sporadic desktop FPS */
        if (last_idr_qpc_ > 0 && (enc_qpc.QuadPart - last_idr_qpc_) >= qpc_freq_) {
            encoder_.force_keyframe();
        }

        EncodedFrameInfo enc{};
        if (!encoder_.encode_to_ring(context_.get(), copy_dst, ring.chunks(),
                                     ring.inline_chunk0(), ring.is_4k(), slot_voff, enc)) {
            /* Keep retrying the cached texture (up to 3x) so a dropped switch frame never freezes the host */
            pending_encode_retry_ = (++encode_retry_count_ < 3u);
            return CaptureStepResult::Ok;
        }
        pending_encode_retry_   = false;
        encode_retry_count_     = 0u;
        last_publish_qpc_       = enc_qpc.QuadPart;
        last_published_was_idr_ = enc.is_keyframe;
        if (enc.is_keyframe) {
            last_idr_qpc_ = enc_qpc.QuadPart;
        }

        desc.width         = enc.width;
        desc.height        = enc.height;
        desc.payload_bytes = enc.payload_bytes;
        desc.format        = static_cast<uint32_t>(encoder_.format());
        desc.flags         = BMV_SLOT_FLAG_FULL_FRAME;
        if (enc.is_keyframe) {
            desc.flags |= BMV_SLOT_FLAG_KEYFRAME;
        }
        if (ring.inline_chunk0()) {
            desc.flags |= BMV_SLOT_FLAG_INLINE_CHUNK0;
        }
    } else {
        ExtractedFrameInfo ext{};
        if (!converter_.extract_to_ring(context_.get(), capture_copy_tex_.get(), ring.chunks(), ring.is_4k(), slot_voff, ext)) {
            return CaptureStepResult::Ok;
        }
        desc.width            = ext.width;
        desc.height           = ext.height;
        desc.stride_y         = ext.stride_y;
        desc.stride_uv        = ext.stride_uv;
        desc.payload_bytes    = ext.payload_bytes;
        desc.format           = static_cast<uint32_t>(converter_.format());
        desc.uv_offset        = ext.uv_offset;
        desc.flags            = BMV_SLOT_FLAG_FULL_FRAME;
        desc.dirty_rect_count = dirty_valid;
        for (uint32_t i = 0; i < dirty_valid; ++i) {
            desc.dirty_rects[i] = dirty_rects[i];
        }
    }

    ctrl->slots[slot_idx] = desc;
    bmv::memory_fence_release();
    frame_seq_ = next_seq;
    bmv::atomic_store_release(&ctrl->frame_seq, frame_seq_);
    first_frame_ = false;

    return CaptureStepResult::Ok;
}

} /* namespace bmv::guest */
