cmake_minimum_required(VERSION 3.20)
project(BarelyMetalView VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(WIN32)
    set(_bmv_default_host OFF)
    set(_bmv_default_guest ON)
else()
    set(_bmv_default_host ON)
    set(_bmv_default_guest OFF)
endif()

option(BMV_BUILD_HOST "Build Linux host viewer" ${_bmv_default_host})
option(BMV_BUILD_GUEST "Build Windows guest capture producer" ${_bmv_default_guest})
option(BMV_BUILD_TESTS "Build protocol and ring-buffer unit tests" ON)
option(BMV_ENABLE_SANITIZERS "Enable ASan + UBSan for host and test targets" OFF)

function(bmv_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror
        )
    endif()
endfunction()

function(bmv_apply_sanitizers target_name)
    if(BMV_ENABLE_SANITIZERS AND NOT WIN32 AND NOT MSVC)
        target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

if(BMV_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(protocol)

if(BMV_BUILD_HOST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/host/CMakeLists.txt")
    add_subdirectory(host)
endif()

if(BMV_BUILD_GUEST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/guest/CMakeLists.txt")
    add_subdirectory(guest)
endif()
