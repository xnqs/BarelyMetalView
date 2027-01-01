#pragma once

#include "frame_reader.hpp"
#include "gl_loader.hpp"

#include <SDL3/SDL.h>
#include <bmv/protocol.h>

#include <cstdint>
#include <string>
#include <vector>

namespace bmv::host {

struct RendererConfig {
    int         initial_width  = 1280;
    int         initial_height = 720;
    bool        fullscreen     = false;
    bool        borderless     = false; /* Desktop-sized borderless window (avoids X11 unredirection FIFO lag) */
    bool        vsync          = false;
    std::string title          = "BarelyMetalView";
};

/*
 * SDL3 + OpenGL 3.3 Core renderer supporting both Wayland and X11:
 *  - Raw BGRA (4:4:4) and Raw NV12 (full-range BT.709 Y + UV shader)
 *  - Independent hardware cursor plane composited in the same fragment pass
 *    (COLOR alpha blend, MONOCHROME 1-bpp AND/XOR, MASKED_COLOR bitwise XOR)
 */
class Renderer {
public:
    Renderer() = default;
    ~Renderer();

    Renderer(const Renderer &)            = delete;
    Renderer &operator=(const Renderer &) = delete;

    bool initialize(const RendererConfig &cfg);
    void shutdown() noexcept;

    /* Returns false when user closes the window or presses Ctrl+Q. */
    bool pump_events(bool &needs_redraw);

    void upload_frame(const FrameOutput &frame, bool limited_range = false);
    void update_cursor(const CursorOutput &cursor);
    void clear_display();
    void render();

    void set_title(const std::string &title);
    double host_refresh_hz() const noexcept;
    bool is_fullscreen() const noexcept { return fullscreen_; }

private:
    bool compile_shaders();
    void ensure_desktop_textures(uint32_t w, uint32_t h, bmv_format_t fmt);
    void ensure_pbos(size_t bytes);
    void build_idle_text_texture();
    void decode_and_upload_cursor(const CursorOutput &cursor);
    void apply_borderless_mode(bool enable);

    SDL_Window   *window_     = nullptr;
    SDL_GLContext gl_ctx_     = nullptr;
    GlFuncs       gl_{};
    bool          fullscreen_ = false;
    bool          borderless_ = false;
    SDL_Rect      saved_rect_ = {0, 0, 1280, 720};

    GLuint vao_     = 0;
    GLuint program_ = 0;

    /* 1-frame-in-flight fence prevents Mesa/X11 DRI3 swapchain queue buildup */
    GLsync frame_fence_ = nullptr;

    /* Double-buffered async upload PBOs */
    GLuint   pbos_[2]      = {0, 0};
    size_t   pbo_capacity_ = 0;
    unsigned pbo_idx_      = 0;

    /* Desktop textures */
    GLuint       tex_bgra_    = 0;
    GLuint       tex_y_       = 0;
    GLuint       tex_uv_      = 0;
    uint32_t     tex_w_           = 0;
    uint32_t     tex_h_           = 0;
    bmv_format_t active_fmt_      = BMV_FMT_NONE;
    bool         limited_range_   = false;
    bool         has_frame_       = false;

    /* Hardware cursor textures (decoded RGBA + XOR mask) */
    GLuint               tex_cur_color_ = 0;
    GLuint               tex_cur_xor_   = 0;
    uint32_t             cur_w_         = 0;
    uint32_t             cur_h_         = 0;
    int32_t              cur_x_         = 0;
    int32_t              cur_y_         = 0;
    bool                 cur_visible_   = false;
    bool                 has_cursor_    = false;
    std::vector<uint8_t> cur_rgba_buf_;
    std::vector<uint8_t> cur_xor_buf_;

    /* Idle HUD text texture ("Waiting for guest...") */
    GLuint   tex_idle_text_     = 0;
    uint32_t idle_text_w_       = 0;
    uint32_t idle_text_h_       = 0;
    uint32_t idle_text_dots_x_[4] = {0, 0, 0, 0};

    /* Uniform locations */
    GLint u_format_         = -1;
    GLint u_limited_range_  = -1;
    GLint u_desktop_size_   = -1;
    GLint u_cursor_en_      = -1;
    GLint u_cursor_pos_     = -1;
    GLint u_cursor_size_    = -1;
    GLint u_time_           = -1;
    GLint u_viewport_size_  = -1;
    GLint u_text_size_      = -1;
    GLint u_text_clip_px_   = -1;

    uint64_t start_ticks_ns_ = 0;
};

} /* namespace bmv::host */
