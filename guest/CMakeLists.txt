enable_language(RC)

add_executable(bmv-guest
    src/main.cpp
    src/mem_ring.cpp
    src/nv12_convert.cpp
    src/hw_encoder.cpp
    src/dxgi_capture.cpp
    src/service.cpp
    src/bmv_guest.rc
)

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
