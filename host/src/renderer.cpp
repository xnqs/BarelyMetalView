#include "renderer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace bmv::host {

namespace {

constexpr const char *kVertexShader = R"GLSL(
#version 330 core
out vec2 v_uv;
void main() {
    /* Fullscreen triangle covering [-1, 1] without a VBO */
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                    (gl_VertexID == 2) ? 3.0 : -1.0);
    gl_Position = vec4(pos, 0.0, 1.0);
    /* Flip V so top-left of Windows desktop maps to top-left of viewport */
    v_uv = vec2((pos.x + 1.0) * 0.5, 1.0 - (pos.y + 1.0) * 0.5);
}
)GLSL";

/*
 * Single-pass desktop + hardware cursor compositor + idle atmospheric starfield:
 *  - u_format == 0: Deep midnight-blue atmospheric background with slowly dispersing tiny white stars
 *  - u_format == 1: BGRA texture (GL_BGRA uploaded into GL_RGBA8 -> .rgb is true RGB)
 *  - u_format == 2: Full-range BT.709 NV12 (exact inverse of guest HLSL compute shader)
 *  - Hardware cursor: alpha blend + exact bitwise XOR for Windows MONOCHROME / MASKED_COLOR cursors
 */
constexpr const char *kFragmentShader = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 frag_color;

uniform sampler2D u_tex_bgra;
uniform sampler2D u_tex_y;
uniform sampler2D u_tex_uv;
uniform sampler2D u_tex_cur_color;
uniform sampler2D u_tex_cur_xor;
uniform sampler2D u_tex_idle_text;

uniform int   u_format;
uniform int   u_limited_range;
uniform vec2  u_uv_scale;
uniform vec2  u_uv_max;
uniform vec2  u_desktop_size;
uniform int   u_cursor_enabled;
uniform vec2  u_cursor_pos;
uniform vec2  u_cursor_size;
uniform float u_time;
uniform vec2  u_viewport_size;
uniform vec2  u_text_size;
uniform float u_text_clip_px;

vec3 hash32(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yxz + 33.33);
    return fract((p3.xxy + p3.yzz) * p3.zyx);
}

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec3 star_layer(vec2 p, float scale, float speed, float sharpness, float brightness, float seed) {
    vec2 uv = p * scale;
    vec2 base_cell = floor(uv);
    vec3 acc = vec3(0.0);

    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 cell = base_cell + vec2(float(dx), float(dy));
            vec3 h = hash32(cell + seed);

            /* Keep starfield sparse and clean */
            if (h.z < 0.58) {
                continue;
            }

            float cycle = floor(u_time * speed + h.x * 13.7);
            float life  = fract(u_time * speed + h.x * 13.7);

            /* Smooth fade-in and fade-out as each star slowly disperses */
            float fade = sin(3.14159265 * life);
            fade = fade * fade;

            /* Fresh random origin & dispersion direction per lifecycle */
            vec3 ch   = hash32(cell + seed + cycle * 7.13);
            float ang = hash12(cell + seed + cycle * 19.31 + 4.7) * 6.2831853;
            vec2 dir  = vec2(cos(ang), sin(ang));

            vec2 origin   = cell + 0.5 + (ch.xy - 0.5) * 0.40;
            vec2 star_pos = origin + dir * (life - 0.5) * 0.62;

            float d    = length(uv - star_pos);
            float core = exp(-d * d * sharpness);
            float halo = exp(-d * d * (sharpness * 0.08)) * 0.11;

            float twinkle = 0.84 + 0.16 * sin(u_time * (1.4 + 2.4 * ch.z) + h.y * 25.0);
            vec3 tint = mix(vec3(0.88, 0.94, 1.00), vec3(1.00, 0.99, 0.96), ch.z);

            acc += tint * (core + halo) * fade * twinkle * brightness;
        }
    }
    return acc;
}

vec3 render_idle_starfield() {
    float min_dim = max(min(u_viewport_size.x, u_viewport_size.y), 1.0);
    vec2 p = (gl_FragCoord.xy - 0.5 * u_viewport_size) / min_dim;

    /* Very, very dark midnight-blue atmospheric backdrop with subtle depth */
    float r = length(p);
    vec3 bg_center = vec3(0.011, 0.020, 0.050);
    vec3 bg_edge   = vec3(0.003, 0.006, 0.018);
    vec3 col = mix(bg_center, bg_edge, smoothstep(0.0, 1.05, r));

    /* Whisper-subtle atmospheric haze drift */
    float haze = 0.5 + 0.5 * sin(p.x * 2.1 + u_time * 0.05) * cos(p.y * 1.9 - u_time * 0.04);
    col += vec3(0.002, 0.005, 0.013) * haze * exp(-r * r * 1.4);

    /* Three depth layers of finer, slightly faster dispersing atmospheric white stars */
    col += star_layer(p, 18.0, 0.062, 6800.0, 0.36, 11.3);
    col += star_layer(p, 11.5, 0.088, 4800.0, 0.65, 47.9);
    col += star_layer(p,  7.5, 0.115, 3400.0, 0.92, 93.1);

    /* Bottom-left subtle status HUD: pulsing dot + "Waiting for guest..." */
    vec2 frag = gl_FragCoord.xy;
    float scale_px = 2.0;
    vec2 text_origin = vec2(46.0, 26.0);
    vec2 text_box    = u_text_size * scale_px;

    /* Soft pulsing status dot to the left of the text */
    vec2 dot_center = vec2(30.0, text_origin.y + text_box.y * 0.55);
    float dot_d     = length(frag - dot_center);
    float dot_pulse = 0.55 + 0.45 * sin(u_time * 2.4);
    float dot_core  = smoothstep(3.4, 2.0, dot_d);
    float dot_glow  = exp(-dot_d * dot_d * 0.045) * 0.35 * dot_pulse;
    vec3 hud_tint   = vec3(0.84, 0.90, 1.00);
    col = mix(col, hud_tint, clamp(dot_core * (0.65 + 0.30 * dot_pulse), 0.0, 1.0));
    col += hud_tint * dot_glow;

    /* Crisp 2x pixel-snapped bitmap text with subtle drop shadow */
    vec2 rel_px = frag - text_origin;
    if (rel_px.x >= -2.0 && rel_px.x < (u_text_clip_px * scale_px + 2.0) &&
        rel_px.y >= -2.0 && rel_px.y < (text_box.y + 2.0)) {
        /* Shadow offset (+1px right, -1px down in OpenGL bottom-left coords) */
        vec2 sh_uv = vec2((rel_px.x - 1.5) / text_box.x,
                          1.0 - (rel_px.y + 1.5) / text_box.y);
        if (sh_uv.x >= 0.0 && sh_uv.x < (u_text_clip_px / u_text_size.x) &&
            sh_uv.y >= 0.0 && sh_uv.y < 1.0) {
            float sh = texture(u_tex_idle_text, sh_uv).r;
            col = mix(col, vec3(0.0, 0.0, 0.01), sh * 0.55);
        }

        vec2 tx_uv = vec2(rel_px.x / text_box.x, 1.0 - rel_px.y / text_box.y);
        if (tx_uv.x >= 0.0 && tx_uv.x < (u_text_clip_px / u_text_size.x) &&
            tx_uv.y >= 0.0 && tx_uv.y < 1.0) {
            float glyph = texture(u_tex_idle_text, tx_uv).r;
            col = mix(col, hud_tint, glyph * 0.78);
        }
    }

    return clamp(col, 0.0, 1.0);
}

void main() {
    if (u_format == 0) {
        frag_color = vec4(render_idle_starfield(), 1.0);
        return;
    }

    vec3 rgb = vec3(0.0);
    if (u_format == 1) {
        rgb = texture(u_tex_bgra, v_uv).rgb;
    } else if (u_format == 2) {
        vec2 sample_uv = min(v_uv * u_uv_scale, u_uv_max);
        float y = texture(u_tex_y, sample_uv).r;
        vec2 uv = texture(u_tex_uv, sample_uv).rg;
        if (u_limited_range != 0) {
            /* Studio BT.709 (16..235 Y, 16..240 UV) for hardware-decoded H.264/HEVC */
            y  = (y - 0.0627451) * 1.16438356;
            uv = (uv - vec2(0.50196078, 0.50196078)) * 1.13839286;
        } else {
            /* Full-range BT.709 (0..255) for Phase 1 Raw NV12 */
            uv = uv - vec2(0.5, 0.5);
        }
        rgb.r = y + 1.574800 * uv.y;
        rgb.g = y - 0.187324 * uv.x - 0.468124 * uv.y;
        rgb.b = y + 1.855600 * uv.x;
        rgb = clamp(rgb, 0.0, 1.0);
    }

    if (u_cursor_enabled != 0 && u_cursor_size.x > 0.0 && u_cursor_size.y > 0.0) {
        vec2 desktop_px = v_uv * u_desktop_size;
        vec2 rel = (desktop_px - u_cursor_pos) / u_cursor_size;
        if (rel.x >= 0.0 && rel.x < 1.0 && rel.y >= 0.0 && rel.y < 1.0) {
            vec4 c = texture(u_tex_cur_color, rel);
            float xmask = texture(u_tex_cur_xor, rel).r;
            if (xmask > 0.5) {
                uvec3 bg_u = uvec3(round(rgb * 255.0));
                uvec3 fg_u = uvec3(round(c.rgb * 255.0));
                rgb = vec3(bg_u ^ fg_u) / 255.0;
            } else {
                rgb = mix(rgb, c.rgb, c.a);
            }
        }
    }

    frag_color = vec4(rgb, 1.0);
}
)GLSL";

GLuint compile_stage(const GlFuncs &gl, GLenum type, const char *src) {
    const GLuint sh = gl.CreateShader(type);
    gl.ShaderSource(sh, 1, &src, nullptr);
    gl.CompileShader(sh);
    GLint ok = 0;
    gl.GetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]{};
        gl.GetShaderInfoLog(sh, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[bmv-host] GLSL compile error: %s\n", log);
        gl.DeleteShader(sh);
        return 0;
    }
    return sh;
}

} /* namespace */

Renderer::~Renderer() {
    shutdown();
}

void Renderer::release_prev_dmabuf() noexcept {
#ifdef BMV_HAVE_VAAPI_DMABUF
    if (egl_display_ != EGL_NO_DISPLAY && egl_destroy_image_ != nullptr) {
        if (prev_dmabuf_img_y_ != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, prev_dmabuf_img_y_);
            prev_dmabuf_img_y_ = EGL_NO_IMAGE_KHR;
        }
        if (prev_dmabuf_img_uv_ != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, prev_dmabuf_img_uv_);
            prev_dmabuf_img_uv_ = EGL_NO_IMAGE_KHR;
        }
    }
#endif
    prev_dmabuf_frame_.release();
}

void Renderer::release_all_dmabuf() noexcept {
    if (frame_fence_ != nullptr && gl_.ClientWaitSync && gl_.DeleteSync) {
        gl_.ClientWaitSync(frame_fence_, GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_C(50000000));
        gl_.DeleteSync(frame_fence_);
        frame_fence_ = nullptr;
    }
    release_prev_dmabuf();
#ifdef BMV_HAVE_VAAPI_DMABUF
    if (egl_display_ != EGL_NO_DISPLAY && egl_destroy_image_ != nullptr) {
        if (dmabuf_img_y_ != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, dmabuf_img_y_);
            dmabuf_img_y_ = EGL_NO_IMAGE_KHR;
        }
        if (dmabuf_img_uv_ != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, dmabuf_img_uv_);
            dmabuf_img_uv_ = EGL_NO_IMAGE_KHR;
        }
    }
#endif
    active_dmabuf_frame_.release();
    using_dmabuf_ = false;
    uv_scale_x_   = 1.0f;
    uv_scale_y_   = 1.0f;
    uv_max_x_     = 1.0f;
    uv_max_y_     = 1.0f;
}

void Renderer::init_dmabuf_interop() {
    dmabuf_supported_     = false;
    has_dmabuf_modifiers_ = false;
#ifdef BMV_HAVE_VAAPI_DMABUF
    egl_display_ = eglGetCurrentDisplay();
    if (egl_display_ == EGL_NO_DISPLAY) {
        return;
    }

    const char *egl_exts = eglQueryString(egl_display_, EGL_EXTENSIONS);
    if (egl_exts == nullptr ||
        std::strstr(egl_exts, "EGL_EXT_image_dma_buf_import") == nullptr) {
        return;
    }
    has_dmabuf_modifiers_ =
        (std::strstr(egl_exts, "EGL_EXT_image_dma_buf_import_modifiers") != nullptr);

    /* OpenGL 3.3 Core: enumerate GL extensions via glGetStringi */
    bool has_gl_egl_image = false;
    GLint num_exts = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &num_exts);
    for (GLint i = 0; i < num_exts; ++i) {
        const auto *ext = reinterpret_cast<const char *>(gl_.GetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (ext != nullptr &&
            (std::strcmp(ext, "GL_OES_EGL_image") == 0 ||
             std::strcmp(ext, "GL_EXT_EGL_image_storage") == 0)) {
            has_gl_egl_image = true;
            break;
        }
    }
    if (!has_gl_egl_image) {
        return;
    }

    egl_create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        reinterpret_cast<uintptr_t>(eglGetProcAddress("eglCreateImageKHR")));
    egl_destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
        reinterpret_cast<uintptr_t>(eglGetProcAddress("eglDestroyImageKHR")));
    gl_egl_image_target_tex_ = reinterpret_cast<PfnGlEglImageTargetTexture2D>(
        reinterpret_cast<uintptr_t>(eglGetProcAddress("glEGLImageTargetTexture2DOES")));
    if (gl_egl_image_target_tex_ == nullptr) {
        gl_egl_image_target_tex_ = reinterpret_cast<PfnGlEglImageTargetTexture2D>(
            reinterpret_cast<uintptr_t>(SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES")));
    }

    if (egl_create_image_ != nullptr &&
        egl_destroy_image_ != nullptr &&
        gl_egl_image_target_tex_ != nullptr) {
        dmabuf_supported_ = true;
    }
#endif
}

void Renderer::shutdown() noexcept {
    if (gl_ctx_ != nullptr) {
        release_all_dmabuf();
        if (frame_fence_ != nullptr && gl_.DeleteSync) {
            gl_.DeleteSync(frame_fence_);
            frame_fence_ = nullptr;
        }
        if (tex_bgra_ != 0) glDeleteTextures(1, &tex_bgra_);
        if (tex_y_ != 0) glDeleteTextures(1, &tex_y_);
        if (tex_uv_ != 0) glDeleteTextures(1, &tex_uv_);
        if (tex_dmabuf_y_ != 0) glDeleteTextures(1, &tex_dmabuf_y_);
        if (tex_dmabuf_uv_ != 0) glDeleteTextures(1, &tex_dmabuf_uv_);
        if (tex_cur_color_ != 0) glDeleteTextures(1, &tex_cur_color_);
        if (tex_cur_xor_ != 0) glDeleteTextures(1, &tex_cur_xor_);
        if (tex_idle_text_ != 0) glDeleteTextures(1, &tex_idle_text_);
        if (pbos_[0] != 0 && gl_.DeleteBuffers) gl_.DeleteBuffers(2, pbos_);
        if (program_ != 0 && gl_.DeleteProgram) gl_.DeleteProgram(program_);
        if (vao_ != 0 && gl_.DeleteVertexArrays) gl_.DeleteVertexArrays(1, &vao_);
        SDL_GL_DestroyContext(gl_ctx_);
        gl_ctx_ = nullptr;
    }
    if (window_ != nullptr) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
#ifdef BMV_HAVE_VAAPI_DMABUF
    egl_display_             = EGL_NO_DISPLAY;
    egl_create_image_        = nullptr;
    egl_destroy_image_       = nullptr;
    gl_egl_image_target_tex_ = nullptr;
#endif
    dmabuf_supported_     = false;
    has_dmabuf_modifiers_ = false;
    logged_dmabuf_active_ = false;
    tex_bgra_ = tex_y_ = tex_uv_ = tex_dmabuf_y_ = tex_dmabuf_uv_ = 0;
    tex_cur_color_ = tex_cur_xor_ = tex_idle_text_ = 0;
    pbos_[0] = pbos_[1] = 0;
    pbo_capacity_ = 0;
    program_ = vao_ = 0;
    SDL_Quit();
}

bool Renderer::initialize(const RendererConfig &cfg) {
    auto create_window_and_ctx = [&](bool try_egl) -> bool {
#ifdef BMV_HAVE_VAAPI_DMABUF
        SDL_SetHint(SDL_HINT_VIDEO_FORCE_EGL, try_egl ? "1" : "0");
#else
        (void)try_egl;
#endif
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            return false;
        }

        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

        SDL_WindowFlags flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (cfg.fullscreen && !cfg.borderless) {
            flags |= SDL_WINDOW_FULLSCREEN;
        }

        window_ = SDL_CreateWindow(cfg.title.c_str(), cfg.initial_width, cfg.initial_height, flags);
        if (window_ == nullptr) {
            SDL_Quit();
            return false;
        }
        gl_ctx_ = SDL_GL_CreateContext(window_);
        if (gl_ctx_ == nullptr) {
            SDL_DestroyWindow(window_);
            window_ = nullptr;
            SDL_Quit();
            return false;
        }
        return true;
    };

    bool want_egl = false;
#ifdef BMV_HAVE_VAAPI_DMABUF
    want_egl = cfg.enable_dmabuf;
#endif

    if (!create_window_and_ctx(want_egl)) {
        if (want_egl) {
            std::fprintf(stderr,
                         "[bmv-host] EGL context unavailable (%s); falling back to default GL context\n",
                         SDL_GetError());
            if (!create_window_and_ctx(false)) {
                std::fprintf(stderr, "[bmv-host] SDL GL initialization failed: %s\n", SDL_GetError());
                return false;
            }
        } else {
            std::fprintf(stderr, "[bmv-host] SDL GL initialization failed: %s\n", SDL_GetError());
            return false;
        }
    }

    fullscreen_ = cfg.fullscreen && !cfg.borderless;
    if (cfg.borderless) {
        apply_borderless_mode(true);
    }

    SDL_GL_SetSwapInterval(cfg.vsync ? 1 : 0);

    if (!gl_.load() || !compile_shaders()) {
        shutdown();
        return false;
    }

    gl_.GenVertexArrays(1, &vao_);
    gl_.GenBuffers(2, pbos_);
    glGenTextures(1, &tex_bgra_);
    glGenTextures(1, &tex_y_);
    glGenTextures(1, &tex_uv_);
    glGenTextures(1, &tex_dmabuf_y_);
    glGenTextures(1, &tex_dmabuf_uv_);
    glGenTextures(1, &tex_cur_color_);
    glGenTextures(1, &tex_cur_xor_);
    glGenTextures(1, &tex_idle_text_);

    auto setup_tex = [](GLuint tex, GLint filter) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };
    setup_tex(tex_bgra_, GL_LINEAR);
    setup_tex(tex_y_, GL_LINEAR);
    setup_tex(tex_uv_, GL_LINEAR);
    setup_tex(tex_dmabuf_y_, GL_LINEAR);
    setup_tex(tex_dmabuf_uv_, GL_LINEAR);
    setup_tex(tex_cur_color_, GL_NEAREST);
    setup_tex(tex_cur_xor_, GL_NEAREST);
    setup_tex(tex_idle_text_, GL_NEAREST);

    if (cfg.enable_dmabuf) {
        init_dmabuf_interop();
    }

    build_idle_text_texture();
    start_ticks_ns_ = SDL_GetTicksNS();

    const char *driver = SDL_GetCurrentVideoDriver();
    std::printf("[bmv-host] Video driver: %s%s | GL: %s\n",
                driver ? driver : "unknown",
                dmabuf_supported_ ? " (EGL + DMA-BUF zero-copy ready)" : "",
                reinterpret_cast<const char *>(glGetString(GL_RENDERER)));
    return true;
}

bool Renderer::compile_shaders() {
    const GLuint vs = compile_stage(gl_, GL_VERTEX_SHADER, kVertexShader);
    const GLuint fs = compile_stage(gl_, GL_FRAGMENT_SHADER, kFragmentShader);
    if (vs == 0 || fs == 0) {
        if (vs != 0) gl_.DeleteShader(vs);
        if (fs != 0) gl_.DeleteShader(fs);
        return false;
    }

    program_ = gl_.CreateProgram();
    gl_.AttachShader(program_, vs);
    gl_.AttachShader(program_, fs);
    gl_.LinkProgram(program_);
    gl_.DeleteShader(vs);
    gl_.DeleteShader(fs);

    GLint ok = 0;
    gl_.GetProgramiv(program_, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024]{};
        gl_.GetProgramInfoLog(program_, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[bmv-host] GLSL link error: %s\n", log);
        gl_.DeleteProgram(program_);
        program_ = 0;
        return false;
    }

    gl_.UseProgram(program_);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_bgra"), 0);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_y"), 1);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_uv"), 2);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_cur_color"), 3);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_cur_xor"), 4);
    gl_.Uniform1i(gl_.GetUniformLocation(program_, "u_tex_idle_text"), 5);

    u_format_        = gl_.GetUniformLocation(program_, "u_format");
    u_limited_range_ = gl_.GetUniformLocation(program_, "u_limited_range");
    u_uv_scale_      = gl_.GetUniformLocation(program_, "u_uv_scale");
    u_uv_max_        = gl_.GetUniformLocation(program_, "u_uv_max");
    u_desktop_size_  = gl_.GetUniformLocation(program_, "u_desktop_size");
    u_cursor_en_     = gl_.GetUniformLocation(program_, "u_cursor_enabled");
    u_cursor_pos_    = gl_.GetUniformLocation(program_, "u_cursor_pos");
    u_cursor_size_   = gl_.GetUniformLocation(program_, "u_cursor_size");
    u_time_          = gl_.GetUniformLocation(program_, "u_time");
    u_viewport_size_ = gl_.GetUniformLocation(program_, "u_viewport_size");
    u_text_size_     = gl_.GetUniformLocation(program_, "u_text_size");
    u_text_clip_px_  = gl_.GetUniformLocation(program_, "u_text_clip_px");
    return true;
}

void Renderer::build_idle_text_texture() {
    struct Glyph {
        char        ch;
        uint8_t     width;
        const char *rows[10];
    };

    /* Minimal proportional 10px-tall sans-serif glyph table (zero external font deps) */
    static constexpr Glyph kGlyphs[] = {
        {'W', 7, {
            "#.....#",
            "#.....#",
            "#.....#",
            "#..#..#",
            "#..#..#",
            "#.#.#.#",
            "##...##",
            ".#...#.",
            ".......",
            "......."}},
        {'a', 5, {
            ".....",
            ".....",
            ".###.",
            "....#",
            ".####",
            "#...#",
            "#...#",
            ".####",
            ".....",
            "....."}},
        {'i', 1, {
            "#",
            ".",
            "#",
            "#",
            "#",
            "#",
            "#",
            "#",
            ".",
            "."}},
        {'t', 4, {
            ".#..",
            ".#..",
            "####",
            ".#..",
            ".#..",
            ".#..",
            ".#..",
            "..##",
            "....",
            "...."}},
        {'n', 5, {
            ".....",
            ".....",
            "#.##.",
            "##..#",
            "#...#",
            "#...#",
            "#...#",
            "#...#",
            ".....",
            "....."}},
        {'g', 5, {
            ".....",
            ".....",
            ".####",
            "#...#",
            "#...#",
            "#...#",
            "#...#",
            ".####",
            "....#",
            ".###."}},
        {'f', 4, {
            "..##",
            ".#..",
            "####",
            ".#..",
            ".#..",
            ".#..",
            ".#..",
            ".#..",
            "....",
            "...."}},
        {'o', 5, {
            ".....",
            ".....",
            ".###.",
            "#...#",
            "#...#",
            "#...#",
            "#...#",
            ".###.",
            ".....",
            "....."}},
        {'r', 4, {
            "....",
            "....",
            "#.##",
            "##..",
            "#...",
            "#...",
            "#...",
            "#...",
            "....",
            "...."}},
        {'u', 5, {
            ".....",
            ".....",
            "#...#",
            "#...#",
            "#...#",
            "#...#",
            "#..##",
            ".##.#",
            ".....",
            "....."}},
        {'e', 5, {
            ".....",
            ".....",
            ".###.",
            "#...#",
            "#####",
            "#....",
            "#...#",
            ".###.",
            ".....",
            "....."}},
        {'s', 5, {
            ".....",
            ".....",
            ".####",
            "#....",
            ".###.",
            "....#",
            "#...#",
            "####.",
            ".....",
            "....."}},
        {'.', 1, {
            ".",
            ".",
            ".",
            ".",
            ".",
            ".",
            ".",
            "#",
            ".",
            "."}},
        {' ', 4, {
            "....",
            "....",
            "....",
            "....",
            "....",
            "....",
            "....",
            "....",
            "....",
            "...."}}
    };

    auto find_glyph = [](char c) -> const Glyph * {
        for (const auto &g : kGlyphs) {
            if (g.ch == c) {
                return &g;
            }
        }
        return nullptr;
    };

    constexpr const char *kLabel = "Waiting for guest...";
    constexpr uint32_t    kGap   = 2u;
    constexpr uint32_t    kH     = 10u;

    uint32_t total_w = 0;
    uint32_t dot_idx = 0;
    for (const char *p = kLabel; *p != '\0'; ++p) {
        if (*p == '.' && dot_idx == 0u) {
            idle_text_dots_x_[0] = total_w;
        }
        const Glyph *g = find_glyph(*p);
        if (g != nullptr) {
            total_w += g->width;
            if (*p == '.' && dot_idx < 3u) {
                idle_text_dots_x_[dot_idx + 1u] = total_w;
                ++dot_idx;
            }
            if (*(p + 1) != '\0') {
                total_w += kGap;
            }
        }
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(total_w) * kH, 0u);
    uint32_t pen_x = 0;
    for (const char *p = kLabel; *p != '\0'; ++p) {
        const Glyph *g = find_glyph(*p);
        if (g == nullptr) {
            continue;
        }
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < g->width; ++x) {
                if (g->rows[y][x] == '#') {
                    pixels[static_cast<size_t>(y) * total_w + pen_x + x] = 255u;
                }
            }
        }
        pen_x += g->width + kGap;
    }

    idle_text_w_ = total_w;
    idle_text_h_ = kH;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, tex_idle_text_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8,
                 static_cast<GLsizei>(idle_text_w_), static_cast<GLsizei>(idle_text_h_),
                 0, GL_RED, GL_UNSIGNED_BYTE, pixels.data());
}

void Renderer::apply_borderless_mode(bool enable) {
    if (window_ == nullptr || borderless_ == enable) {
        return;
    }
    if (enable) {
        if (fullscreen_) {
            fullscreen_ = false;
            SDL_SetWindowFullscreen(window_, false);
        }
        SDL_GetWindowPosition(window_, &saved_rect_.x, &saved_rect_.y);
        SDL_GetWindowSize(window_, &saved_rect_.w, &saved_rect_.h);

        const SDL_DisplayID did = SDL_GetDisplayForWindow(window_);
        SDL_Rect bounds{};
        if (SDL_GetDisplayBounds(did, &bounds)) {
            SDL_SetWindowBordered(window_, false);
            SDL_SetWindowPosition(window_, bounds.x, bounds.y);
            SDL_SetWindowSize(window_, bounds.w, bounds.h);
            borderless_ = true;
        }
    } else {
        SDL_SetWindowBordered(window_, true);
        SDL_SetWindowPosition(window_, saved_rect_.x, saved_rect_.y);
        SDL_SetWindowSize(window_, saved_rect_.w, saved_rect_.h);
        borderless_ = false;
    }
}

double Renderer::host_refresh_hz() const noexcept {
    if (window_ == nullptr) {
        return 60.0;
    }
    const SDL_DisplayID did = SDL_GetDisplayForWindow(window_);
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(did);
    if (mode != nullptr && mode->refresh_rate > 10.0f) {
        return static_cast<double>(mode->refresh_rate);
    }
    return 60.0;
}

bool Renderer::pump_events(bool &needs_redraw) {
    needs_redraw = false;
    SDL_Event ev{};
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_QUIT) {
            return false;
        }
        if (ev.type == SDL_EVENT_WINDOW_EXPOSED ||
            ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
            ev.type == SDL_EVENT_WINDOW_RESIZED) {
            needs_redraw = true;
        }
        if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) {
            if (ev.key.scancode == SDL_SCANCODE_F11 && (ev.key.mod & SDL_KMOD_SHIFT) != 0) {
                /* Shift+F11: toggle borderless desktop-sized window (zero X11 unredirection lag) */
                apply_borderless_mode(!borderless_);
                needs_redraw = true;
            } else if (ev.key.scancode == SDL_SCANCODE_F11 ||
                       (ev.key.scancode == SDL_SCANCODE_RETURN && (ev.key.mod & SDL_KMOD_ALT) != 0)) {
                if (borderless_) {
                    apply_borderless_mode(false);
                } else {
                    fullscreen_ = !fullscreen_;
                    SDL_SetWindowFullscreen(window_, fullscreen_);
                }
                needs_redraw = true;
            } else if (ev.key.scancode == SDL_SCANCODE_Q && (ev.key.mod & SDL_KMOD_CTRL) != 0) {
                return false;
            }
        }
    }
    return true;
}

void Renderer::ensure_pbos(size_t bytes) {
    if (bytes <= pbo_capacity_ || pbos_[0] == 0) {
        return;
    }
    pbo_capacity_ = bytes;
    for (int i = 0; i < 2; ++i) {
        gl_.BindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos_[i]);
        gl_.BufferData(GL_PIXEL_UNPACK_BUFFER,
                       static_cast<GLsizeiptr>(pbo_capacity_), nullptr, GL_STREAM_DRAW);
    }
    gl_.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

void Renderer::ensure_desktop_textures(uint32_t w, uint32_t h, bmv_format_t fmt) {
    if (tex_w_ == w && tex_h_ == h && active_fmt_ == fmt) {
        return;
    }
    tex_w_      = w;
    tex_h_      = h;
    active_fmt_ = fmt;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (fmt == BMV_FMT_RAW_BGRA) {
        glBindTexture(GL_TEXTURE_2D, tex_bgra_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                     static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                     0, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
    } else if (fmt == BMV_FMT_RAW_NV12) {
        glBindTexture(GL_TEXTURE_2D, tex_y_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8,
                     static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                     0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, tex_uv_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8,
                     static_cast<GLsizei>(w / 2u), static_cast<GLsizei>(h / 2u),
                     0, GL_RG, GL_UNSIGNED_BYTE, nullptr);
    }
}

void Renderer::upload_frame(const FrameOutput &frame, bool limited_range) {
    const auto &d = frame.desc;
    const auto fmt = static_cast<bmv_format_t>(d.format);
    if (fmt != BMV_FMT_RAW_BGRA && fmt != BMV_FMT_RAW_NV12) {
        return;
    }

    if (using_dmabuf_) {
        release_all_dmabuf();
    }
    limited_range_ = limited_range;
    uv_scale_x_    = 1.0f;
    uv_scale_y_    = 1.0f;
    uv_max_x_      = 1.0f;
    uv_max_y_      = 1.0f;
    ensure_desktop_textures(d.width, d.height, fmt);
    ensure_pbos(d.payload_bytes);

    /* Async double-buffered PBO upload: orphan + map avoids stalling on prior frame DMA */
    bool used_pbo = false;
    if (pbos_[0] != 0 && d.payload_bytes <= pbo_capacity_) {
        pbo_idx_ ^= 1u;
        gl_.BindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos_[pbo_idx_]);
        gl_.BufferData(GL_PIXEL_UNPACK_BUFFER,
                       static_cast<GLsizeiptr>(pbo_capacity_), nullptr, GL_STREAM_DRAW);
        void *mapped = gl_.MapBufferRange(
            GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(d.payload_bytes),
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        if (mapped != nullptr) {
            std::memcpy(mapped, frame.pixels.data(), d.payload_bytes);
            gl_.UnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            used_pbo = true;
        } else {
            gl_.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }

    const uint8_t *base_ptr = used_pbo ? nullptr : frame.pixels.data();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    if (fmt == BMV_FMT_RAW_BGRA) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(d.stride_y / 4u));
        glBindTexture(GL_TEXTURE_2D, tex_bgra_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        static_cast<GLsizei>(d.width), static_cast<GLsizei>(d.height),
                        GL_BGRA, GL_UNSIGNED_BYTE, base_ptr);
    } else if (fmt == BMV_FMT_RAW_NV12) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(d.stride_y));
        glBindTexture(GL_TEXTURE_2D, tex_y_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        static_cast<GLsizei>(d.width), static_cast<GLsizei>(d.height),
                        GL_RED, GL_UNSIGNED_BYTE, base_ptr);

        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(d.stride_uv / 2u));
        glBindTexture(GL_TEXTURE_2D, tex_uv_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        static_cast<GLsizei>(d.width / 2u), static_cast<GLsizei>(d.height / 2u),
                        GL_RG, GL_UNSIGNED_BYTE, base_ptr + d.uv_offset);
    }

    if (used_pbo) {
        gl_.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    has_frame_ = true;
}

bool Renderer::upload_dmabuf_frame(DmabufFrame &&frame) {
#ifndef BMV_HAVE_VAAPI_DMABUF
    frame.release();
    return false;
#else
    if (!dmabuf_supported_ || !frame.valid() ||
        egl_display_ == EGL_NO_DISPLAY ||
        egl_create_image_ == nullptr ||
        gl_egl_image_target_tex_ == nullptr) {
        frame.release();
        return false;
    }

    static constexpr EGLint kPlaneFd[4] = {
        EGL_DMA_BUF_PLANE0_FD_EXT,
        EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT,
        EGL_DMA_BUF_PLANE3_FD_EXT,
    };
    static constexpr EGLint kPlaneOffset[4] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT,
        EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT,
        EGL_DMA_BUF_PLANE3_OFFSET_EXT,
    };
    static constexpr EGLint kPlanePitch[4] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT,
        EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT,
        EGL_DMA_BUF_PLANE3_PITCH_EXT,
    };
    static constexpr EGLint kPlaneModLo[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
    };
    static constexpr EGLint kPlaneModHi[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
    };

    auto create_layer_image = [&](const DmabufLayer &layer) -> EGLImageKHR {
        EGLint attribs[56];
        int n = 0;
        attribs[n++] = EGL_WIDTH;
        attribs[n++] = static_cast<EGLint>(layer.width);
        attribs[n++] = EGL_HEIGHT;
        attribs[n++] = static_cast<EGLint>(layer.height);
        attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attribs[n++] = static_cast<EGLint>(layer.drm_format);

        for (uint32_t p = 0; p < layer.num_planes && p < 4u; ++p) {
            const auto &pl = layer.planes[p];
            attribs[n++] = kPlaneFd[p];
            attribs[n++] = static_cast<EGLint>(pl.fd);
            attribs[n++] = kPlaneOffset[p];
            attribs[n++] = static_cast<EGLint>(pl.offset);
            attribs[n++] = kPlanePitch[p];
            attribs[n++] = static_cast<EGLint>(pl.pitch);
            if (has_dmabuf_modifiers_ && pl.has_mod) {
                attribs[n++] = kPlaneModLo[p];
                attribs[n++] = static_cast<EGLint>(pl.modifier & UINT64_C(0xffffffff));
                attribs[n++] = kPlaneModHi[p];
                attribs[n++] = static_cast<EGLint>((pl.modifier >> 32u) & UINT64_C(0xffffffff));
            }
        }
        attribs[n++] = EGL_NONE;
        return egl_create_image_(egl_display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
    };

    EGLImageKHR img_y  = create_layer_image(frame.layers[0]);
    EGLImageKHR img_uv = (img_y != EGL_NO_IMAGE_KHR) ? create_layer_image(frame.layers[1]) : EGL_NO_IMAGE_KHR;

    /* EGLImage holds kernel DMA-BUF references once created; close POSIX FDs immediately */
    frame.close_fds();

    if (img_y == EGL_NO_IMAGE_KHR || img_uv == EGL_NO_IMAGE_KHR) {
        const EGLint err = eglGetError();
        if (img_y != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, img_y);
        }
        if (img_uv != EGL_NO_IMAGE_KHR) {
            egl_destroy_image_(egl_display_, img_uv);
        }
        frame.release();
        std::fprintf(stderr,
                     "[bmv-host] DMA-BUF EGLImage import failed (eglErr=0x%x); falling back to PBO upload\n",
                     static_cast<unsigned>(err));
        dmabuf_supported_ = false;
        return false;
    }

    /* Bind imported EGLImages directly to our dedicated zero-copy GL_TEXTURE_2D targets */
    glBindTexture(GL_TEXTURE_2D, tex_dmabuf_y_);
    gl_egl_image_target_tex_(GL_TEXTURE_2D, static_cast<void *>(img_y));
    glBindTexture(GL_TEXTURE_2D, tex_dmabuf_uv_);
    gl_egl_image_target_tex_(GL_TEXTURE_2D, static_cast<void *>(img_uv));

    /*
     * Keep previous EGLImages + AVFrame alive until the in-flight GL frame finishes
     * (released in render() right after frame_fence_ completes, or right here if two
     * uploads occurred before a render).
     */
    if (prev_dmabuf_img_y_ != EGL_NO_IMAGE_KHR || prev_dmabuf_img_uv_ != EGL_NO_IMAGE_KHR) {
        if (frame_fence_ != nullptr && gl_.ClientWaitSync && gl_.DeleteSync) {
            gl_.ClientWaitSync(frame_fence_, GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_C(50000000));
            gl_.DeleteSync(frame_fence_);
            frame_fence_ = nullptr;
        }
        release_prev_dmabuf();
    }

    prev_dmabuf_img_y_   = dmabuf_img_y_;
    prev_dmabuf_img_uv_  = dmabuf_img_uv_;
    prev_dmabuf_frame_   = std::move(active_dmabuf_frame_);

    dmabuf_img_y_        = img_y;
    dmabuf_img_uv_       = img_uv;
    active_dmabuf_frame_ = std::move(frame);

    const uint32_t disp_w = active_dmabuf_frame_.display_width;
    const uint32_t disp_h = active_dmabuf_frame_.display_height;
    const uint32_t surf_w = std::max(active_dmabuf_frame_.surface_width, disp_w);
    const uint32_t surf_h = std::max(active_dmabuf_frame_.surface_height, disp_h);

    tex_w_         = disp_w;
    tex_h_         = disp_h;
    active_fmt_    = BMV_FMT_RAW_NV12;
    limited_range_ = active_dmabuf_frame_.limited_range;
    using_dmabuf_  = true;
    uv_scale_x_    = static_cast<float>(disp_w) / static_cast<float>(surf_w);
    uv_scale_y_    = static_cast<float>(disp_h) / static_cast<float>(surf_h);
    uv_max_x_      = (surf_w > disp_w)
        ? ((static_cast<float>(disp_w) - 0.5f) / static_cast<float>(surf_w))
        : 1.0f;
    uv_max_y_      = (surf_h > disp_h)
        ? ((static_cast<float>(disp_h) - 0.5f) / static_cast<float>(surf_h))
        : 1.0f;
    has_frame_     = true;

    if (!logged_dmabuf_active_) {
        std::printf("[bmv-host] Zero-copy VA-API -> EGLImage DMA-BUF active (%ux%u, surface %ux%u)\n",
                    disp_w, disp_h, surf_w, surf_h);
        logged_dmabuf_active_ = true;
    }
    return true;
#endif
}

void Renderer::decode_and_upload_cursor(const CursorOutput &cursor) {
    const auto &st = cursor.state;
    const auto ctype = static_cast<bmv_cursor_type_t>(st.shape_type);
    if (ctype == BMV_CURSOR_NONE || cursor.shape_raw.size() < st.shape_bytes) {
        return;
    }

    const uint32_t w = st.shape_w;
    const uint32_t h = (ctype == BMV_CURSOR_MONOCHROME) ? (st.shape_h / 2u) : st.shape_h;
    if (w == 0u || h == 0u || w > BMV_MAX_CURSOR_DIM || h > BMV_MAX_CURSOR_DIM) {
        return;
    }

    cur_rgba_buf_.assign(static_cast<size_t>(w) * h * 4u, 0u);
    cur_xor_buf_.assign(static_cast<size_t>(w) * h, 0u);

    const uint8_t *raw = cursor.shape_raw.data();

    if (ctype == BMV_CURSOR_COLOR) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *row = raw + static_cast<size_t>(y) * st.shape_pitch;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t di = (static_cast<size_t>(y) * w + x) * 4u;
                cur_rgba_buf_[di + 0] = row[x * 4u + 2]; /* R */
                cur_rgba_buf_[di + 1] = row[x * 4u + 1]; /* G */
                cur_rgba_buf_[di + 2] = row[x * 4u + 0]; /* B */
                cur_rgba_buf_[di + 3] = row[x * 4u + 3]; /* A */
            }
        }
    } else if (ctype == BMV_CURSOR_MASKED_COLOR) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *row = raw + static_cast<size_t>(y) * st.shape_pitch;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t px = static_cast<size_t>(y) * w + x;
                const size_t di = px * 4u;
                const uint8_t b = row[x * 4u + 0];
                const uint8_t g = row[x * 4u + 1];
                const uint8_t r = row[x * 4u + 2];
                const uint8_t a = row[x * 4u + 3];
                cur_rgba_buf_[di + 0] = r;
                cur_rgba_buf_[di + 1] = g;
                cur_rgba_buf_[di + 2] = b;
                if (a != 0u) {
                    /* Alpha 0xFF -> XOR RGB against underlying desktop pixel */
                    cur_rgba_buf_[di + 3] = 0u;
                    cur_xor_buf_[px]      = 255u;
                } else {
                    /* Alpha 0x00 -> Opaque RGB replace */
                    cur_rgba_buf_[di + 3] = 255u;
                    cur_xor_buf_[px]      = 0u;
                }
            }
        }
    } else if (ctype == BMV_CURSOR_MONOCHROME) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *and_row = raw + static_cast<size_t>(y) * st.shape_pitch;
            const uint8_t *xor_row = raw + static_cast<size_t>(y + h) * st.shape_pitch;
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t bit      = static_cast<uint8_t>(0x80u >> (x & 7u));
                const bool    and_bit  = (and_row[x >> 3] & bit) != 0u;
                const bool    xor_bit  = (xor_row[x >> 3] & bit) != 0u;
                const size_t  px       = static_cast<size_t>(y) * w + x;
                const size_t  di       = px * 4u;

                if (!and_bit && !xor_bit) {
                    /* Opaque black */
                    cur_rgba_buf_[di + 3] = 255u;
                } else if (!and_bit && xor_bit) {
                    /* Opaque white */
                    cur_rgba_buf_[di + 0] = 255u;
                    cur_rgba_buf_[di + 1] = 255u;
                    cur_rgba_buf_[di + 2] = 255u;
                    cur_rgba_buf_[di + 3] = 255u;
                } else if (and_bit && xor_bit) {
                    /* Invert desktop pixel via XOR 0xFF */
                    cur_rgba_buf_[di + 0] = 255u;
                    cur_rgba_buf_[di + 1] = 255u;
                    cur_rgba_buf_[di + 2] = 255u;
                    cur_rgba_buf_[di + 3] = 0u;
                    cur_xor_buf_[px]      = 255u;
                }
                /* and_bit && !xor_bit -> transparent (all zeros) */
            }
        }
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, tex_cur_color_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                 static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, cur_rgba_buf_.data());

    glBindTexture(GL_TEXTURE_2D, tex_cur_xor_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8,
                 static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                 0, GL_RED, GL_UNSIGNED_BYTE, cur_xor_buf_.data());

    cur_w_      = w;
    cur_h_      = h;
    has_cursor_ = true;
}

void Renderer::update_cursor(const CursorOutput &cursor) {
    cur_x_       = cursor.state.x;
    cur_y_       = cursor.state.y;
    cur_visible_ = cursor.state.visible != 0u;
    if (cursor.shape_updated) {
        decode_and_upload_cursor(cursor);
    }
}

void Renderer::clear_display() {
    release_all_dmabuf();
    has_frame_   = false;
    cur_visible_ = false;
    has_cursor_  = false;
}

void Renderer::render() {
    int win_w = 1;
    int win_h = 1;
    SDL_GetWindowSizeInPixels(window_, &win_w, &win_h);

    glViewport(0, 0, win_w, win_h);
    glClearColor(0.004f, 0.008f, 0.022f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (has_frame_ && tex_w_ > 0u && tex_h_ > 0u) {
        /* Aspect-ratio preserving letterbox/pillarbox viewport */
        const double src_aspect = static_cast<double>(tex_w_) / static_cast<double>(tex_h_);
        const double dst_aspect = static_cast<double>(win_w) / static_cast<double>(std::max(win_h, 1));
        int vp_x = 0, vp_y = 0, vp_w = win_w, vp_h = win_h;
        if (dst_aspect > src_aspect) {
            vp_w = static_cast<int>(static_cast<double>(win_h) * src_aspect + 0.5);
            vp_x = (win_w - vp_w) / 2;
        } else {
            vp_h = static_cast<int>(static_cast<double>(win_w) / src_aspect + 0.5);
            vp_y = (win_h - vp_h) / 2;
        }
        glViewport(vp_x, vp_y, vp_w, vp_h);

        gl_.UseProgram(program_);
        gl_.Uniform1i(u_format_, static_cast<GLint>(active_fmt_));
        gl_.Uniform1i(u_limited_range_, limited_range_ ? 1 : 0);
        gl_.Uniform2f(u_uv_scale_, uv_scale_x_, uv_scale_y_);
        gl_.Uniform2f(u_uv_max_, uv_max_x_, uv_max_y_);
        gl_.Uniform2f(u_desktop_size_, static_cast<float>(tex_w_), static_cast<float>(tex_h_));
        gl_.Uniform1i(u_cursor_en_, (cur_visible_ && has_cursor_) ? 1 : 0);
        gl_.Uniform2f(u_cursor_pos_, static_cast<float>(cur_x_), static_cast<float>(cur_y_));
        gl_.Uniform2f(u_cursor_size_, static_cast<float>(cur_w_), static_cast<float>(cur_h_));

        gl_.ActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex_bgra_);
        gl_.ActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, using_dmabuf_ ? tex_dmabuf_y_ : tex_y_);
        gl_.ActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, using_dmabuf_ ? tex_dmabuf_uv_ : tex_uv_);
        gl_.ActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_2D, tex_cur_color_);
        gl_.ActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, tex_cur_xor_);

        gl_.BindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    } else {
        /* Idle atmospheric dark-blue starfield + bottom-left "Waiting for guest..." HUD */
        const double elapsed_d =
            static_cast<double>(SDL_GetTicksNS() - start_ticks_ns_) * 1e-9;
        const float elapsed_s = static_cast<float>(elapsed_d);
        const uint32_t dot_step = static_cast<uint32_t>(elapsed_d / 0.55) % 4u;

        gl_.UseProgram(program_);
        gl_.Uniform1i(u_format_, 0);
        gl_.Uniform1f(u_time_, elapsed_s);
        gl_.Uniform2f(u_viewport_size_, static_cast<float>(win_w), static_cast<float>(win_h));
        gl_.Uniform2f(u_text_size_, static_cast<float>(idle_text_w_), static_cast<float>(idle_text_h_));
        gl_.Uniform1f(u_text_clip_px_, static_cast<float>(idle_text_dots_x_[dot_step]));

        gl_.ActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_2D, tex_idle_text_);

        gl_.BindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    /*
     * Enforce at most 1 frame in flight on the GPU so fullscreen X11/DRI3 cannot
     * queue up a multi-frame FIFO backlog during rapid cursor/frame updates.
     */
    if (frame_fence_ != nullptr && gl_.ClientWaitSync && gl_.DeleteSync) {
        gl_.ClientWaitSync(frame_fence_, GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_C(50000000));
        gl_.DeleteSync(frame_fence_);
        frame_fence_ = nullptr;
    }
    /* Previous swap is now complete on the GPU; safe to release retired DMA-BUF images & AVFrame */
    release_prev_dmabuf();

    SDL_GL_SwapWindow(window_);

    if (gl_.FenceSync) {
        frame_fence_ = gl_.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
    }
}

void Renderer::set_title(const std::string &title) {
    if (window_ != nullptr) {
        SDL_SetWindowTitle(window_, title.c_str());
    }
}

} /* namespace bmv::host */
