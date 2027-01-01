find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(OPENGL REQUIRED IMPORTED_TARGET gl)
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)

add_executable(bmv-host
    src/main.cpp
    src/ram_scanner.cpp
    src/frame_reader.cpp
    src/video_decoder.cpp
    src/renderer.cpp
)

target_link_libraries(bmv-host PRIVATE
    bmv_protocol
    PkgConfig::SDL3
    PkgConfig::OPENGL
    PkgConfig::AVCODEC
    PkgConfig::AVUTIL
    pthread
)

bmv_apply_warnings(bmv-host)
bmv_apply_sanitizers(bmv-host)

if(BMV_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_host_pipeline tests/test_host_pipeline.cpp
        src/ram_scanner.cpp
        src/frame_reader.cpp
    )
    target_link_libraries(test_host_pipeline PRIVATE bmv_protocol pthread)
    target_include_directories(test_host_pipeline PRIVATE src)
    bmv_apply_warnings(test_host_pipeline)
    bmv_apply_sanitizers(test_host_pipeline)
    add_test(NAME bmv_host_pipeline_tests COMMAND test_host_pipeline)
endif()
