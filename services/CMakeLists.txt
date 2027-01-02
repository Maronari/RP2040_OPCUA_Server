include(${CMAKE_CURRENT_LIST_DIR}/cmake/config_signing_policy.cmake)

set(FIRMWARE_SERVICES_SOURCES
        src/alarm_service.c
        src/channel_manager.c
        src/config_export_service.c
        src/config_compat.c
        src/config_import_service.c
        src/config_package_format.c
        src/config_package_service.c
        ${CONFIG_SIGNING_POLICY_SOURCE}
        src/config_presets.c
        src/config_reset_service.c
        src/benchmark_profile.c
        src/benchmark_timing.c
        src/config_service.c
        src/config_store_service.c
        src/config_validate_service.c
        src/driver_catalog.c
        src/diag_service.c
        src/device_health_service.c
        src/firmware_update_service.c
        src/history_service.c
        src/login_backoff.c
        src/maintenance_service.c
        src/network_manager.c
        src/opcua_resource_service.c
        src/ota_boot_window.c
        src/security_service.c
        src/security_certificate_validity.c
        src/audit_journal_service.c
        src/security_state_service.c
        src/security_store_format.c
        src/security_trust_expiry_service.c
        src/security_trust_import_service.c
        src/sensor_manager.c
        src/supervision_service.c
        src/time_service.c
        )

if(FIRMWARE_BENCHMARK_PROFILE STREQUAL "resource-exhaustion")
    list(APPEND FIRMWARE_SERVICES_SOURCES src/resource_exhaustion_test.c)
endif()

if(FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE AND FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER)
    # board_diagnostics_service.c calls into ips2050_driver.h
    # (native_ips2050_read_fault()) directly, so it is only ever compiled in
    # when that dependency is -- never link-fails from a partial dependency
    # set.
    list(APPEND FIRMWARE_SERVICES_SOURCES src/board_diagnostics_service.c)
endif()

if(NOT W5X00_DIAGNOSTIC_NO_OPCUA)
    list(APPEND FIRMWARE_SERVICES_SOURCES
            src/security_identity_import_service.c
            src/security_certificate_group_service.c
            )
endif()

if(FIRMWARE_ENABLE_COMPUTED_CHANNELS)
    list(APPEND FIRMWARE_SERVICES_SOURCES src/computed_graph.c src/computed_runtime.c src/computed_profile.c)
endif()

add_library(FIRMWARE_SERVICES STATIC
        ${FIRMWARE_SERVICES_SOURCES}
        )

target_include_directories(FIRMWARE_SERVICES PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${PICO_SDK_PATH}/lib/lwip/src/include
        ${PICO_SDK_PATH}/lib/lwip/contrib/ports/freertos/include
        ${PICO_SDK_PATH}/src/rp2_common/pico_lwip/include
        ${PICO_SDK_PATH}/src/rp2_common/pico_rand/include
        ${PORT_DIR}/mbedtls/inc
        )

target_include_directories(FIRMWARE_SERVICES PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/bootloader
        )

ota_layout_apply_to_target(FIRMWARE_SERVICES)

if(FIRMWARE_ENABLE_COMPUTED_CHANNELS)
    target_compile_definitions(FIRMWARE_SERVICES PUBLIC FIRMWARE_ENABLE_COMPUTED_CHANNELS=1)
endif()

if(FIRMWARE_ENABLE_MODBUS_RTU OR FIRMWARE_ENABLE_MODBUS_TCP)
    target_compile_definitions(FIRMWARE_SERVICES PRIVATE CONFIG_RTU_HW_REVISION="${PROFILE_HARDWARE_ID}")
endif()
target_compile_definitions(FIRMWARE_SERVICES PUBLIC
        MBEDTLS_USER_CONFIG_FILE="ssl_config.h"
        )

if(FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT)
    target_compile_definitions(FIRMWARE_SERVICES PRIVATE CONFIG_IMPORT_ALLOW_UNSIGNED_DEVELOPMENT=1)
endif()

target_link_libraries(FIRMWARE_SERVICES PUBLIC
        FIRMWARE_DRIVERS
        PSRAM_ALLOCATOR
        OTA_SHARED
        FREERTOS_FILES
        pico_sha256
        pico_mbedtls
        pico_lwip_sntp
        pico_unique_id
        pico_stdlib
        )

if(NOT W5X00_DIAGNOSTIC_NO_OPCUA)
    target_link_libraries(FIRMWARE_SERVICES PUBLIC
            OPEN62541_FILES
            )
else()
    target_link_libraries(FIRMWARE_SERVICES PUBLIC
            UA_PORT_ALLOC
            )
endif()
