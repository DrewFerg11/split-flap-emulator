# The QEMU launcher (plan phase P8.1). The pinned QEMU is built separately by
# qemu/build.sh as an unmodified shared library; the launcher loads it at run
# time, so this target needs neither QEMU's sources nor its build.

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/qemu.json" qemu_pin_json)
string(JSON qemu_pin_commit GET "${qemu_pin_json}" commit)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/qemu.json")

add_executable(sfemu-qemu-launcher launcher.c)
target_include_directories(sfemu-qemu-launcher PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(sfemu-qemu-launcher PRIVATE SFEMU_QEMU_PIN="${qemu_pin_commit}")
target_link_libraries(sfemu-qemu-launcher PRIVATE ${CMAKE_DL_LIBS})

# A stand-in library with the same entry points: proves the launcher loads a
# library, checks its exports, registers the callback table before qemu_init
# and passes arguments through.
add_library(fake-qemu SHARED tests/fake-qemu.c)
target_include_directories(fake-qemu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME launcher-version-fake
    COMMAND sfemu-qemu-launcher --version --lib $<TARGET_FILE:fake-qemu>)
set_tests_properties(launcher-version-fake PROPERTIES
    PASS_REGULAR_EXPRESSION "callback ABI 1, QEMU pin ${qemu_pin_commit}")

add_test(NAME launcher-registers-before-init
    COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> -- -M esp32 -nographic)
set_tests_properties(launcher-registers-before-init PROPERTIES
    PASS_REGULAR_EXPRESSION
        "argv0=qemu-system-xtensa registered=1 pinmap_count=0.*arg -M.*arg esp32.*arg -nographic")

# QEMU's own exit status is the launcher's: the stand-in's main loop returns 7.
add_test(NAME launcher-propagates-status
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> -- -M esp32 \
        >/dev/null; test $? -eq 7")

# A library that is not there is a clear error with its own exit status.
add_test(NAME launcher-missing-library
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --version --lib /nonexistent/libqemu.so \
        2>/dev/null; test $? -eq 3")

# The real library, when one is built and named: `launcher --version` loads it
# and finds every export the ABI record lists (the P8.1 acceptance check).
if(DEFINED ENV{SFEMU_QEMU_LIB})
    add_test(NAME launcher-version-real
        COMMAND sfemu-qemu-launcher --version --lib $ENV{SFEMU_QEMU_LIB})
    set_tests_properties(launcher-version-real PROPERTIES
        PASS_REGULAR_EXPRESSION "callback ABI 1, QEMU pin ${qemu_pin_commit}")
endif()
