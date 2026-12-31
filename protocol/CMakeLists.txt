add_library(bmv_protocol INTERFACE)
target_include_directories(bmv_protocol INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

if(BMV_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_protocol tests/test_protocol.cpp)
    target_link_libraries(test_protocol PRIVATE bmv_protocol)
    bmv_apply_warnings(test_protocol)
    bmv_apply_sanitizers(test_protocol)
    add_test(NAME bmv_protocol_tests COMMAND test_protocol)
endif()
