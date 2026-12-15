# The QEMU launcher and its bus attachment (plan phases P8.1 and P8.3). The
# pinned QEMU is built separately by qemu/build.sh as an unmodified shared
# library; the launcher loads it at run time, so these targets need neither
# QEMU's sources nor its build.

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/qemu.json" qemu_pin_json)
string(JSON qemu_pin_commit GET "${qemu_pin_json}" commit)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/qemu.json")

# The pinned firmware's protocol header (fetched at configure time by core/).
set(sfemu_firmware_shared "${PROJECT_BINARY_DIR}/firmware/firmware/shared")

# The attachment: guest UART and pins onto the bus model, plus the stand-in
# modules that answer the controller. Nothing here depends on QEMU.
add_library(sfemu_attach STATIC attach.c stub-modules.cpp)
target_include_directories(sfemu_attach PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(sfemu_attach PRIVATE "${sfemu_firmware_shared}")
target_link_libraries(sfemu_attach PUBLIC sfemu_core)
set_target_properties(sfemu_attach PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)

find_package(Threads REQUIRED)
add_executable(sfemu-qemu-launcher launcher.c glue.c s3.c)
target_include_directories(sfemu-qemu-launcher PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(sfemu-qemu-launcher PRIVATE SFEMU_QEMU_PIN="${qemu_pin_commit}")
target_link_libraries(sfemu-qemu-launcher PRIVATE sfemu_attach Threads::Threads ${CMAKE_DL_LIBS})

# Attachment suite, driven by a simulated guest on a fake clock.
add_executable(test-attach tests/test-attach.cpp)
target_include_directories(test-attach PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/core/tests/vendor
    "${sfemu_firmware_shared}"
)
target_link_libraries(test-attach PRIVATE sfemu_attach)
set_target_properties(test-attach PROPERTIES
    CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
)
add_test(NAME test-attach COMMAND test-attach)

# A stand-in library with the same entry points: proves the launcher loads a
# library, checks its exports, registers the callback table before qemu_init,
# passes arguments through and, with --modules, wires a guest to the bus.
add_library(fake-qemu SHARED tests/fake-qemu.c)
target_include_directories(fake-qemu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME launcher-version-fake
    COMMAND sfemu-qemu-launcher --version --lib $<TARGET_FILE:fake-qemu>)
set_tests_properties(launcher-version-fake PROPERTIES
    PASS_REGULAR_EXPRESSION "callback ABI 2, QEMU pin ${qemu_pin_commit}")

add_test(NAME launcher-registers-before-init
    COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> -- -M esp32 -nographic)
set_tests_properties(launcher-registers-before-init PROPERTIES
    PASS_REGULAR_EXPRESSION
        "argv0=qemu-system-xtensa registered=1 pinmap_count=0.*arg -M.*arg esp32.*arg -nographic")

# --modules adds -icount shift=3,sleep=off and installs the attachment's pin
# map; the fake guest's discover frame comes back as a Ping reply from the one
# module: 0xA5 sync, address 0, command 0x8e (discover | reply).
add_test(NAME launcher-bus-attachment
    COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> --modules 1 -- -M esp32)
set_tests_properties(launcher-bus-attachment PROPERTIES
    PASS_REGULAR_EXPRESSION
        "pinmap_count=2.*arg -icount.*arg shift=3,sleep=off.*rx uart2 t=[0-9]+ a5.*rx uart2 t=[0-9]+ 00.*rx uart2 t=[0-9]+ 8e")

# The stock ESP32-S3 machine has no callbacks, so the launcher binds the bus UART
# as the second -serial and connects to the GPIO device's output lines
# (qemu/s3.c). The fake plays the same guest through those: the discover frame
# comes back through the chardev as the module's reply.
add_test(NAME launcher-s3-bus-attachment
    COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> --modules 1 --
        -M esp32s3 -serial null)
set_tests_properties(launcher-s3-bus-attachment PROPERTIES
    PASS_REGULAR_EXPRESSION
        "arg -icount.*arg shift=3,sleep=off.*arg -chardev.*arg socket,id=sfemu-bus,fd=[0-9]+.*arg -serial.*arg chardev:sfemu-bus.*s3 tx 7 bytes.*rx s3 t=[0-9]+ a5.*rx s3 t=[0-9]+ 00.*rx s3 t=[0-9]+ 8e"
    # The ESP32 guest must not run on the S3 machine: its bytes would reach the
    # bus model before the S3 wiring exists. Its marker is "fake-qemu: tx N bytes";
    # the S3 guest prints "s3 tx".
    FAIL_REGULAR_EXPRESSION "fake-qemu: tx [0-9]+ bytes")

# Every spelling of the machine option QEMU accepts selects the S3 backend; one
# that was missed would leave the bus wired to nothing.
foreach(spelling "-machine|esp32s3" "-Mesp32s3|" "-machine|type=esp32s3,accel=tcg"
        "-M|type=esp32s3")
    string(REPLACE "|" ";" spelling_args "${spelling}")
    string(MAKE_C_IDENTIFIER "${spelling}" spelling_id)
    add_test(NAME launcher-s3-machine-${spelling_id}
        COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> --modules 1 --
            ${spelling_args} -serial null)
    set_tests_properties(launcher-s3-machine-${spelling_id} PROPERTIES
        PASS_REGULAR_EXPRESSION
            "arg -chardev.*arg socket,id=sfemu-bus,fd=[0-9]+.*arg chardev:sfemu-bus.*rx s3 t=[0-9]+ 8e"
        FAIL_REGULAR_EXPRESSION "fake-qemu: tx [0-9]+ bytes")
endforeach()

# A name that only starts with esp32s3 is not that machine: the ESP32 path runs.
add_test(NAME launcher-s3-prefix-is-not-the-s3-machine
    COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu> --modules 1 --
        -M esp32s3x -serial null)
set_tests_properties(launcher-s3-prefix-is-not-the-s3-machine PROPERTIES
    PASS_REGULAR_EXPRESSION "rx uart2 t=[0-9]+ a5"
    FAIL_REGULAR_EXPRESSION "sfemu-bus")

# The first -serial of the S3 machine is the console, so a bus needs exactly one
# of the caller's own: with none the bus would be taken for the console.
add_test(NAME launcher-s3-rejects-no-console-serial
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> --modules 1         -- -M esp32s3 2>/dev/null; test $? -eq 2")
add_test(NAME launcher-s3-rejects-two-serials
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> --modules 1         -- -M esp32s3 -serial null -serial null 2>/dev/null; test $? -eq 2")

# Native modules: the same fake guest, answered by a real sfemu-module process
# lockstepped to the fake virtual clock. The discover frame comes back as the
# row head's Ping reply, 40 ms later at most, and the module is reaped when the
# launcher exits. Present only with the module firmware seam (shims/).
if(TARGET sfemu-module)
    add_test(NAME launcher-native-modules
        COMMAND sfemu-qemu-launcher --lib $<TARGET_FILE:fake-qemu>
            --native-modules ${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware-3.json
            --module-bin $<TARGET_FILE:sfemu-module> -- -M esp32)
    set_tests_properties(launcher-native-modules PROPERTIES
        PASS_REGULAR_EXPRESSION
            "arg -icount.*arg shift=3,sleep=off.*rx uart2 t=[0-9]+ a5.*rx uart2 t=[0-9]+ 00.*rx uart2 t=[0-9]+ 8e")
    set_tests_properties(launcher-native-modules PROPERTIES TIMEOUT 120)
endif()

# A missing module program is a usage error, not a hang.
add_test(NAME launcher-native-missing-program
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> \
        --native-modules ${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware-3.json \
        --module-bin /nonexistent/sfemu-module -- -M esp32 >/dev/null 2>&1; test $? -ne 0")

# --modules and --native-modules are alternatives, and the native options mean
# nothing without --native-modules.
add_test(NAME launcher-rejects-both-module-sources
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> --modules 1 \
        --native-modules ${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware-3.json -- -M esp32 \
        2>/dev/null; test $? -eq 2")
add_test(NAME launcher-rejects-native-options-alone
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> \
        --module-seed 5 -- -M esp32 2>/dev/null; test $? -eq 2")

# QEMU's own exit status is the launcher's: the stand-in's main loop returns 7.
add_test(NAME launcher-propagates-status
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> -- -M esp32 \
        >/dev/null; test $? -eq 7")

# A library that is not there is a clear error with its own exit status.
add_test(NAME launcher-missing-library
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --version --lib /nonexistent/libqemu.so \
        2>/dev/null; test $? -eq 3")

# A bad module count is a usage error.
add_test(NAME launcher-rejects-bad-module-count
    COMMAND sh -c "$<TARGET_FILE:sfemu-qemu-launcher> --lib $<TARGET_FILE:fake-qemu> --modules 0 \
        -- -M esp32 2>/dev/null; test $? -eq 2")

# The real library, when one is built and named: `launcher --version` loads it
# and finds every export the ABI record lists (the P8.1 acceptance check).
if(DEFINED ENV{SFEMU_QEMU_LIB})
    add_test(NAME launcher-version-real
        COMMAND sfemu-qemu-launcher --version --lib $ENV{SFEMU_QEMU_LIB})
    set_tests_properties(launcher-version-real PROPERTIES
        PASS_REGULAR_EXPRESSION "callback ABI 2, QEMU pin ${qemu_pin_commit}")
endif()
