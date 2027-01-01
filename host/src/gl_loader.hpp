#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>

#include <cstdio>

namespace bmv::host {

/* Minimal OpenGL 3.3 Core function table loaded via SDL_GL_GetProcAddress (no GLEW/GLAD needed). */
struct GlFuncs {
    PFNGLCREATESHADERPROC            CreateShader            = nullptr;
    PFNGLSHADERSOURCEPROC            ShaderSource            = nullptr;
    PFNGLCOMPILESHADERPROC           CompileShader           = nullptr;
    PFNGLGETSHADERIVPROC             GetShaderiv             = nullptr;
    PFNGLGETSHADERINFOLOGPROC        GetShaderInfoLog        = nullptr;
    PFNGLDELETESHADERPROC            DeleteShader            = nullptr;
    PFNGLCREATEPROGRAMPROC           CreateProgram           = nullptr;
    PFNGLATTACHSHADERPROC            AttachShader            = nullptr;
    PFNGLLINKPROGRAMPROC             LinkProgram             = nullptr;
    PFNGLGETPROGRAMIVPROC            GetProgramiv            = nullptr;
    PFNGLGETPROGRAMINFOLOGPROC       GetProgramInfoLog       = nullptr;
    PFNGLUSEPROGRAMPROC              UseProgram              = nullptr;
    PFNGLDELETEPROGRAMPROC           DeleteProgram           = nullptr;
    PFNGLGETUNIFORMLOCATIONPROC      GetUniformLocation      = nullptr;
    PFNGLUNIFORM1IPROC               Uniform1i               = nullptr;
    PFNGLUNIFORM1FPROC               Uniform1f               = nullptr;
    PFNGLUNIFORM2FPROC               Uniform2f               = nullptr;
    PFNGLGENVERTEXARRAYSPROC         GenVertexArrays         = nullptr;
    PFNGLBINDVERTEXARRAYPROC         BindVertexArray         = nullptr;
    PFNGLDELETEVERTEXARRAYSPROC      DeleteVertexArrays      = nullptr;
    PFNGLACTIVETEXTUREPROC           ActiveTexture           = nullptr;
    PFNGLGENBUFFERSPROC              GenBuffers              = nullptr;
    PFNGLBINDBUFFERPROC              BindBuffer              = nullptr;
    PFNGLBUFFERDATAPROC              BufferData              = nullptr;
    PFNGLMAPBUFFERRANGEPROC          MapBufferRange          = nullptr;
    PFNGLUNMAPBUFFERPROC             UnmapBuffer             = nullptr;
    PFNGLDELETEBUFFERSPROC           DeleteBuffers           = nullptr;
    PFNGLFENCESYNCPROC               FenceSync               = nullptr;
    PFNGLCLIENTWAITSYNCPROC          ClientWaitSync          = nullptr;
    PFNGLDELETESYNCPROC              DeleteSync              = nullptr;
    PFNGLGETSTRINGIPROC              GetStringi              = nullptr;

    template <typename Fn>
    static bool load_one(Fn &dst, const char *name) {
        dst = reinterpret_cast<Fn>(SDL_GL_GetProcAddress(name));
        if (dst == nullptr) {
            std::fprintf(stderr, "[bmv-host] Missing GL symbol: %s\n", name);
            return false;
        }
        return true;
    }

    bool load() {
        return load_one(CreateShader, "glCreateShader") &&
               load_one(ShaderSource, "glShaderSource") &&
               load_one(CompileShader, "glCompileShader") &&
               load_one(GetShaderiv, "glGetShaderiv") &&
               load_one(GetShaderInfoLog, "glGetShaderInfoLog") &&
               load_one(DeleteShader, "glDeleteShader") &&
               load_one(CreateProgram, "glCreateProgram") &&
               load_one(AttachShader, "glAttachShader") &&
               load_one(LinkProgram, "glLinkProgram") &&
               load_one(GetProgramiv, "glGetProgramiv") &&
               load_one(GetProgramInfoLog, "glGetProgramInfoLog") &&
               load_one(UseProgram, "glUseProgram") &&
               load_one(DeleteProgram, "glDeleteProgram") &&
               load_one(GetUniformLocation, "glGetUniformLocation") &&
               load_one(Uniform1i, "glUniform1i") &&
               load_one(Uniform1f, "glUniform1f") &&
               load_one(Uniform2f, "glUniform2f") &&
               load_one(GenVertexArrays, "glGenVertexArrays") &&
               load_one(BindVertexArray, "glBindVertexArray") &&
               load_one(DeleteVertexArrays, "glDeleteVertexArrays") &&
               load_one(ActiveTexture, "glActiveTexture") &&
               load_one(GenBuffers, "glGenBuffers") &&
               load_one(BindBuffer, "glBindBuffer") &&
               load_one(BufferData, "glBufferData") &&
               load_one(MapBufferRange, "glMapBufferRange") &&
               load_one(UnmapBuffer, "glUnmapBuffer") &&
               load_one(DeleteBuffers, "glDeleteBuffers") &&
               load_one(FenceSync, "glFenceSync") &&
               load_one(ClientWaitSync, "glClientWaitSync") &&
               load_one(DeleteSync, "glDeleteSync") &&
               load_one(GetStringi, "glGetStringi");
    }
};

} /* namespace bmv::host */
