# The module process: the firmware's node.cpp, unchanged and compiled from the
# firmware tree, over the hardware seam in seam.cpp (plan phase P5.3).
# Reached only when shims/CMakeLists.txt found the seam in the firmware tree.

set(fw "${SFEMU_MODULE_FIRMWARE_DIR}")

# The seam: hw.h and usart.h implemented against the model. A library of its
# own so the unit tests can drive it without the firmware.
add_library(sfemu_module_seam STATIC seam.cpp)
target_include_directories(sfemu_module_seam
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        "${fw}/module/include"
        "${fw}/module/src"
        # motion.h (the 16-bit encoder extension the seam shares with the chip) needs sfbus.h.
        "${fw}/shared"
)
target_link_libraries(sfemu_module_seam PUBLIC sfemu_core)
set_target_properties(sfemu_module_seam PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)

# The process: main(), the hub socket, and the firmware's loop.
add_executable(sfemu-module process.cpp "${fw}/module/src/node.cpp")
target_include_directories(sfemu-module PRIVATE "${fw}/shared")
target_link_libraries(sfemu-module PRIVATE sfemu_module_seam)
set_target_properties(sfemu-module PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${fw}/module/include/hw.h" "${fw}/module/src/usart.h")

# Seam unit tests: in-memory link, no firmware, no hub.
add_executable(test-module-seam tests/test-seam.cpp)
target_include_directories(test-module-seam PRIVATE ${PROJECT_SOURCE_DIR}/core/tests/vendor)
target_link_libraries(test-module-seam PRIVATE sfemu_module_seam)
set_target_properties(test-module-seam PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
add_test(NAME test-module-seam COMMAND test-module-seam)

# End to end: a real module process under a hub, with a bus model and the
# firmware's sfbus frames.
add_executable(test-module-process tests/test-module.cpp)
target_include_directories(test-module-process PRIVATE
    ${PROJECT_SOURCE_DIR}/core/tests/vendor "${fw}/shared")
target_link_libraries(test-module-process PRIVATE sfemu_core)
target_compile_definitions(test-module-process PRIVATE
    SFEMU_TEST_MODULE_PATH="$<TARGET_FILE:sfemu-module>")
add_dependencies(test-module-process sfemu-module)
set_target_properties(test-module-process PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
add_test(NAME test-module-process COMMAND test-module-process)
set_tests_properties(test-module-process PROPERTIES TIMEOUT 300)

# The world library with real module processes: three modules in one ENUM row
# under the lockstep rounds a launcher drives (plan phase P8.4).
add_executable(test-world tests/test-world.cpp)
target_include_directories(test-world PRIVATE
    ${PROJECT_SOURCE_DIR}/core/tests/vendor "${fw}/shared")
target_link_libraries(test-world PRIVATE sfemu_core)
target_compile_definitions(test-world PRIVATE
    SFEMU_TEST_MODULE_PATH="$<TARGET_FILE:sfemu-module>")
add_dependencies(test-world sfemu-module)
set_target_properties(test-world PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
add_test(NAME test-world COMMAND test-world)
set_tests_properties(test-world PROPERTIES TIMEOUT 600)

# Performance and stability of a 21-row wall (plan P10.4). Run by hand with
# the thresholds in docs/performance.md, or through the perf test below.
add_executable(bench-wall tests/bench-wall.cpp)
target_include_directories(bench-wall PRIVATE "${fw}/shared")
target_link_libraries(bench-wall PRIVATE sfemu_core)
target_compile_definitions(bench-wall PRIVATE
    SFEMU_TEST_MODULE_PATH="$<TARGET_FILE:sfemu-module>")
add_dependencies(bench-wall sfemu-module)
set_target_properties(bench-wall PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
