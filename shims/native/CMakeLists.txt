add_executable(sfemu-native-wall wall.cpp)
target_link_libraries(sfemu-native-wall PRIVATE sfemu_controller_bench sfemu_core)
set_target_properties(sfemu-native-wall PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME native-wall-console
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_wall.py
        $<TARGET_FILE:sfemu-native-wall> $<TARGET_FILE:sfemu-module>
        ${PROJECT_SOURCE_DIR}/qemu/tests/hardware-3.json)
set_tests_properties(native-wall-console PROPERTIES TIMEOUT 60)
