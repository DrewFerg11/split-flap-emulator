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
