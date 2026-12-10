add_library(sfemu_controller_shims STATIC arduino.cpp preferences.cpp)
target_include_directories(sfemu_controller_shims PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sfemu_controller_shims PRIVATE sfemu_core)
target_compile_definitions(sfemu_controller_shims PUBLIC CONFIG_IDF_TARGET_ESP32=1)
set_target_properties(sfemu_controller_shims PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)

add_executable(test-controller-shims tests/test-shims.cpp)
target_link_libraries(test-controller-shims PRIVATE sfemu_controller_shims)
target_include_directories(test-controller-shims PRIVATE ${PROJECT_SOURCE_DIR}/core/tests/vendor)
set_target_properties(test-controller-shims PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
add_test(NAME test-controller-shims COMMAND test-controller-shims)

set(SFEMU_CONTROLLER_FIRMWARE_DIR "${PROJECT_BINARY_DIR}/firmware/firmware"
    CACHE PATH "Firmware directory containing the cooperative controller sources")
set(controller "${SFEMU_CONTROLLER_FIRMWARE_DIR}/controller")
set(sfctl "${controller}/lib/sfctl/src")
if(EXISTS "${sfctl}/bench.h")
    add_library(sfemu_controller_bench STATIC "${sfctl}/sfctl.cpp" "${sfctl}/console.cpp")
    target_compile_definitions(sfemu_controller_bench PUBLIC SFCTL_COOPERATIVE=1)
    target_include_directories(sfemu_controller_bench PUBLIC "${sfctl}"
        "${controller}/lib/sfctl_core/src" "${SFEMU_CONTROLLER_FIRMWARE_DIR}/shared")
    target_link_libraries(sfemu_controller_bench PUBLIC sfemu_controller_shims)
    set_target_properties(sfemu_controller_bench PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)

    add_executable(test-controller-bench tests/test-bench.cpp)
    target_link_libraries(test-controller-bench PRIVATE sfemu_controller_bench)
    set_target_properties(test-controller-bench PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    add_test(NAME test-controller-bench COMMAND test-controller-bench)
else()
    message(STATUS "Controller bench build skipped: firmware has no cooperative bench entry point")
endif()
