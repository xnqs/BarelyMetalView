enable_language(RC)

set(BMV_NVFBC_SDK_DIR "" CACHE PATH "Optional path to NVIDIA Capture SDK include directory containing NvFBC/nvFBC.h")

add_executable(bmv-guest
    src/main.cpp
    src/mem_ring.cpp
    src/nv12_convert.cpp
    src/nvenc_encoder.cpp
    src/amf_encoder.cpp
    src/hw_encoder.cpp
    src/wgc_backend.cpp
    src/nvfbc_backend.cpp
    src/dxgi_capture.cpp
    src/service.cpp
    src/bmv_guest.rc
)

# Vendored MIT-licensed header-only upstream NVENC 12.1 and AMD AMF headers (dynamically loaded at runtime)
target_include_directories(bmv-guest SYSTEM PRIVATE
    "${CMAKE_SOURCE_DIR}/third_party/nvenc"
    "${CMAKE_SOURCE_DIR}/third_party/amf"
)

if(BMV_NVFBC_SDK_DIR AND EXISTS "${BMV_NVFBC_SDK_DIR}/NvFBC/nvFBC.h")
    target_include_directories(bmv-guest PRIVATE "${BMV_NVFBC_SDK_DIR}")
    target_compile_definitions(bmv-guest PRIVATE BMV_HAVE_NVFBC_SDK=1)
    message(STATUS "bmv-guest: using official NVIDIA Capture SDK headers from ${BMV_NVFBC_SDK_DIR}")
endif()

target_link_libraries(bmv-guest PRIVATE
    bmv_protocol
    d3d11
    dxgi
    d3dcompiler
    mfplat
    mfuuid
    strmiids
    ole32
    bcrypt
    advapi32
    user32
)

target_compile_definitions(bmv-guest PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

bmv_apply_warnings(bmv-guest)

if(MINGW)
    # Produce a compact, standalone Windows executable with zero MinGW runtime DLL dependencies
    target_link_options(bmv-guest PRIVATE -static -static-libgcc -static-libstdc++ -s)
endif()
