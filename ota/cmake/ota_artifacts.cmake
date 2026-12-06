if(TARGET ota_bootloader AND TARGET device_profile_basic_bank_a)
    # Export only the A-linked payload. Factory provisioning and staging
    # metadata require an authenticated manifest and are handled by signing.
    set(OTA_ARTIFACTS_DIR "${CMAKE_BINARY_DIR}/ota_artifacts")
    set(OTA_PAYLOAD_BIN "${OTA_ARTIFACTS_DIR}/ota_payload.bin")
    add_custom_command(
        OUTPUT "${OTA_PAYLOAD_BIN}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${OTA_ARTIFACTS_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE_DIR:device_profile_basic_bank_a>/device_profile_basic_bank_a.bin"
                "${OTA_PAYLOAD_BIN}"
        DEPENDS device_profile_basic_bank_a
        VERBATIM)
    add_custom_target(ota_artifacts DEPENDS "${OTA_PAYLOAD_BIN}")
endif()
