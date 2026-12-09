include(${CMAKE_CURRENT_LIST_DIR}/cmake/verifier.cmake)

add_library(OTA_SHARED STATIC
        src/ota_flash.c
        src/ota_state.c
        src/ota_state_v2.c
        )

add_library(OTA_FLASH_BACKEND_APPLICATION STATIC
        src/ota_flash_backend_application.c
        )

target_include_directories(OTA_SHARED PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        )
target_include_directories(OTA_FLASH_BACKEND_APPLICATION PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        )

ota_layout_apply_to_target(OTA_SHARED)
ota_layout_apply_to_target(OTA_FLASH_BACKEND_APPLICATION)

target_compile_definitions(OTA_SHARED PUBLIC
        PICO_FLASH_ASSERT_ON_UNSAFE=0
        PICO_FLASH_ASSUME_CORE1_SAFE=1
        )

target_link_libraries(OTA_SHARED PUBLIC
        pico_stdlib
        )

target_link_libraries(OTA_FLASH_BACKEND_APPLICATION PRIVATE
        FLASH_OPERATION_COORDINATOR
        )
set(OTA_BOOT_POLICY_TEST_PROVIDER "" CACHE FILEPATH "Debug-only OTA boot policy fixture source")
if(OTA_BOOT_POLICY_TEST_PROVIDER)
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        message(FATAL_ERROR "OTA_BOOT_POLICY_TEST_PROVIDER requires a Debug build")
    endif()
    if(NOT IS_ABSOLUTE "${OTA_BOOT_POLICY_TEST_PROVIDER}" OR
       NOT EXISTS "${OTA_BOOT_POLICY_TEST_PROVIDER}" OR
       IS_DIRECTORY "${OTA_BOOT_POLICY_TEST_PROVIDER}")
        message(FATAL_ERROR "OTA_BOOT_POLICY_TEST_PROVIDER must name an existing absolute source path")
    endif()
endif()

include(${CMAKE_CURRENT_LIST_DIR}/cmake/ota_release_policy.cmake)

function(ota_link_boot_policy target)
    target_sources(${target} PRIVATE "${CMAKE_SOURCE_DIR}/bootloader/ota_boot_policy.c")
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/bootloader")
    if(OTA_BOOT_POLICY_TEST_PROVIDER)
        target_sources(${target} PRIVATE "${OTA_BOOT_POLICY_TEST_PROVIDER}")
        target_compile_definitions(${target} PRIVATE OTA_BOOT_POLICY_TEST_ONLY=1)
    elseif(OTA_RELEASE_POLICY)
        target_sources(${target} PRIVATE "${OTA_LAYOUT_GENERATED_DIR}/ota_release_policy.c")
    endif()
endfunction()
