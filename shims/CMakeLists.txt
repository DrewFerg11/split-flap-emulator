# Native hardware shims (plan phase P5). The module build compiles the
# firmware's own node.cpp against the module hardware seam
# (firmware/module/include/hw.h), which exists only in firmware trees that
# have merged it. The seam is therefore detected, not assumed: with it the
# module process and its tests build; without it configuration still
# succeeds, the module targets are skipped with a status message, and ctest
# reports one explicit "skipped" test (not a failure).
#
# SFEMU_MODULE_FIRMWARE_DIR names the firmware tree to build the module from:
# the directory holding module/ and shared/ (the repository's "firmware"
# directory). It defaults to the pinned tree core/ fetches at configure time.
# To build against a checkout that has the seam before the pin is bumped:
#
#     python tools/fetch_firmware.py --local <checkout>     # prints its path
#     cmake --preset asan-ubsan -DSFEMU_MODULE_FIRMWARE_DIR=<checkout>/firmware
#
# The tree is only read.

add_subdirectory(controller)

set(SFEMU_MODULE_FIRMWARE_DIR "${PROJECT_BINARY_DIR}/firmware/firmware" CACHE PATH
    "Firmware tree (the directory holding module/ and shared/) the module process builds from")

set(sfemu_module_seam_header "${SFEMU_MODULE_FIRMWARE_DIR}/module/include/hw.h")
if(EXISTS "${sfemu_module_seam_header}"
   AND EXISTS "${SFEMU_MODULE_FIRMWARE_DIR}/module/src/node.cpp"
   AND EXISTS "${SFEMU_MODULE_FIRMWARE_DIR}/shared/sfbus.h")
    message(STATUS "Module native build: firmware seam found in ${SFEMU_MODULE_FIRMWARE_DIR}")
    add_subdirectory(module)
else()
    message(STATUS "Module native build: SKIPPED - no module/include/hw.h in "
                   "${SFEMU_MODULE_FIRMWARE_DIR} (the pinned firmware predates the hardware seam; "
                   "set SFEMU_MODULE_FIRMWARE_DIR to a tree that has it, or bump firmware.json)")
    add_test(NAME module-native-skipped
        COMMAND sh -c "echo 'module native build skipped: firmware tree has no hardware seam'; exit 77")
    set_tests_properties(module-native-skipped PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(TARGET sfemu_controller_bench AND TARGET sfemu-module)
    add_subdirectory(native)
endif()
