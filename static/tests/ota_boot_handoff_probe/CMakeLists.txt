# T2 fixture only: a candidate image that observes a watchdog inherited from
# the loader.  It deliberately has no production-target dependency.
if(NOT OTA_BUILD_BOOTLOADER)
    message(FATAL_ERROR "OTA_BOOT_HANDOFF_PROBE requires OTA_BUILD_BOOTLOADER=ON")
endif()
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(FATAL_ERROR "OTA_BOOT_HANDOFF_PROBE is Debug-only")
endif()
if(NOT OTA_BOOT_POLICY_TEST_PROVIDER)
    message(FATAL_ERROR "OTA_BOOT_HANDOFF_PROBE requires an explicit OTA_BOOT_POLICY_TEST_PROVIDER")
endif()

add_executable(v060_ota_boot_handoff_probe
    "${CMAKE_CURRENT_LIST_DIR}/probe.c")
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/probe.c"
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")

ota_layout_apply_to_target(v060_ota_boot_handoff_probe)
ota_layout_set_app_bank_a_linker_script(v060_ota_boot_handoff_probe)
target_link_libraries(v060_ota_boot_handoff_probe PRIVATE
    pico_stdlib
    pico_bootrom
    pico_flash
    hardware_flash
    hardware_watchdog)
target_compile_definitions(v060_ota_boot_handoff_probe PRIVATE
    PICO_CORE1_STACK_SIZE=0
    PICO_STACK_SIZE=4096
    PICO_HEAP_SIZE=0x200
    PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1
    PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0
    PICO_STDIO_USB_POST_CONNECT_WAIT_DELAY_MS=0
    PICO_STDIO_USB_STDOUT_TIMEOUT_US=500000
    PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=1
    PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=1)
pico_enable_stdio_usb(v060_ota_boot_handoff_probe 1)
pico_enable_stdio_uart(v060_ota_boot_handoff_probe 0)
pico_set_program_name(v060_ota_boot_handoff_probe "v060_ota_boot_handoff_probe")
pico_add_extra_outputs(v060_ota_boot_handoff_probe)
