set(BOOTLOADER_TARGET ota_bootloader)

add_executable(${BOOTLOADER_TARGET}
        main.c
        ota_verifier_platform_bootloader.c
        )
ota_link_boot_policy(${BOOTLOADER_TARGET})

target_include_directories(${BOOTLOADER_TARGET} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/ota/src"
        )

ota_layout_apply_to_target(${BOOTLOADER_TARGET})
ota_layout_set_bootloader_linker_script(${BOOTLOADER_TARGET})

target_link_libraries(${BOOTLOADER_TARGET} PRIVATE
        OTA_SHARED
        OTA_VERIFIER_BOOT
        pico_stdlib
        pico_flash
        pico_multicore
        hardware_flash
        hardware_watchdog
        )

pico_enable_stdio_usb(${BOOTLOADER_TARGET} 1)
pico_enable_stdio_uart(${BOOTLOADER_TARGET} 1)
pico_add_extra_outputs(${BOOTLOADER_TARGET})

pico_set_program_name(${BOOTLOADER_TARGET} "ota_bootloader")
pico_set_program_version(${BOOTLOADER_TARGET} "${RP2_FIRMWARE_VERSION}")

target_compile_definitions(${BOOTLOADER_TARGET} PRIVATE
        PICO_CORE1_STACK_SIZE=0
        PICO_STACK_SIZE=8192
        PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1
        PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0
        PICO_STDIO_USB_POST_CONNECT_WAIT_DELAY_MS=0
        PICO_STDIO_USB_STDOUT_TIMEOUT_US=0
        PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=$<BOOL:${OTA_BOOT_POLICY_TEST_PROVIDER}>
        PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=$<BOOL:${OTA_BOOT_POLICY_TEST_PROVIDER}>
        )
