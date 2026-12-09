# Only public trust material belongs in this provider. The release key is
# never available while configuring or building firmware.
set(OTA_RELEASE_POLICY "" CACHE FILEPATH "Public provisioned reference-board OTA release policy JSON")
if(OTA_RELEASE_POLICY)
    if(OTA_BOOT_POLICY_TEST_PROVIDER OR NOT OTA_BUILD_BOOTLOADER OR
       NOT PICO_BOARD STREQUAL "waveshare_core2350b_16mb_psram8mb" OR
       NOT FIRMWARE_DRIVER_PACK STREQUAL "base" OR
       NOT FIRMWARE_BENCHMARK_PROFILE STREQUAL "off" OR W5X00_DIAGNOSTIC_NO_OPCUA)
        message(FATAL_ERROR "Release OTA policy requires the reference base build with bootloader and no test profile")
    endif()
    file(READ "${OTA_RELEASE_POLICY}" _ota_policy LIMIT 4097)
    string(LENGTH "${_ota_policy}" _ota_policy_length)
    string(JSON _ota_key_count LENGTH "${_ota_policy}")
    if(_ota_policy_length GREATER 4096 OR NOT _ota_key_count EQUAL 7)
        message(FATAL_ERROR "Release OTA policy must contain exactly seven public fields")
    endif()
    foreach(_field IN ITEMS board_revision key_id public_key_sec1 hardware_profile_id
                            firmware_profile_id driver_pack_id driver_pack_contract_version)
        string(JSON OTA_POLICY_${_field} GET "${_ota_policy}" "${_field}")
    endforeach()
    foreach(_field IN ITEMS board_revision key_id)
        string(JSON _type TYPE "${_ota_policy}" "${_field}")
        if(NOT _type STREQUAL "NUMBER" OR NOT OTA_POLICY_${_field} MATCHES "^[1-9][0-9]*$"
           OR OTA_POLICY_${_field} GREATER 4294967295)
            message(FATAL_ERROR "Invalid release OTA policy field ${_field}")
        endif()
    endforeach()
    string(LENGTH "${OTA_POLICY_public_key_sec1}" _ota_public_key_length)
    if(NOT _ota_public_key_length EQUAL 130 OR NOT OTA_POLICY_public_key_sec1 MATCHES "^04[0-9A-Fa-f]+$" OR
       NOT OTA_POLICY_hardware_profile_id STREQUAL "waveshare_core2350b_16m8m" OR
       NOT OTA_POLICY_firmware_profile_id STREQUAL "device_profile_basic" OR
       NOT OTA_POLICY_driver_pack_id STREQUAL "base" OR
       NOT OTA_POLICY_driver_pack_contract_version STREQUAL "1")
        message(FATAL_ERROR "Invalid public key or reference profile in release OTA policy")
    endif()
    string(REGEX REPLACE "([0-9A-Fa-f][0-9A-Fa-f])" "0x\\1," OTA_POLICY_PUBLIC_C_BYTES
        "${OTA_POLICY_public_key_sec1}")
    configure_file("${CMAKE_CURRENT_LIST_DIR}/ota_release_policy.c.in"
                   "${OTA_LAYOUT_GENERATED_DIR}/ota_release_policy.c" @ONLY)
    configure_file("${OTA_RELEASE_POLICY}" "${OTA_LAYOUT_GENERATED_DIR}/ota_policy.json" COPYONLY)
endif()
