# v0.6.1 signed configuration import (owner decisions D4, D8).
#
# CONFIG_SIGNING_POLICY names a public-only JSON file:
#   {"hardware_profile_id": "...", "firmware_profile_id": "...",
#    "keys": [{"key_id": 1, "public_key_sec1": "04<128 hex>"}, ...]}   (1 or 2 keys)
# Private keys never enter the build. Without a policy no configuration key is
# trusted and signed imports answer NO_CONFIG_KEYS.
#
# FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT is the explicit development override
# that keeps legacy unsigned (CRC-only) imports working outside the
# commissioning window. Benchmark and resource-exhaustion test firmware get
# the same behaviour from their own TEST-ONLY definitions.
set(CONFIG_SIGNING_POLICY "" CACHE FILEPATH "Public configuration-signing policy JSON")
option(FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT
       "TEST-ONLY: accept unsigned configuration imports outside the commissioning window" OFF)

if(FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT)
    if(OTA_RELEASE_POLICY)
        message(FATAL_ERROR "FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT is not allowed in a release OTA build")
    endif()
    message(STATUS "TEST-ONLY: unsigned configuration import accepted outside commissioning")
endif()

set(CONFIG_SIGNING_POLICY_SOURCE "${CMAKE_CURRENT_LIST_DIR}/../src/config_signing_policy_none.c")
if(CONFIG_SIGNING_POLICY)
    file(READ "${CONFIG_SIGNING_POLICY}" _config_policy LIMIT 4097)
    string(LENGTH "${_config_policy}" _config_policy_length)
    if(_config_policy_length GREATER 4096)
        message(FATAL_ERROR "Configuration signing policy is larger than 4096 bytes")
    endif()
    string(JSON _config_policy_fields LENGTH "${_config_policy}")
    if(NOT _config_policy_fields EQUAL 3)
        message(FATAL_ERROR "Configuration signing policy must contain exactly three fields")
    endif()
    foreach(_field IN ITEMS hardware_profile_id firmware_profile_id)
        string(JSON CONFIG_POLICY_${_field} GET "${_config_policy}" "${_field}")
        if(NOT CONFIG_POLICY_${_field} MATCHES "^[A-Za-z0-9_.-]+$")
            message(FATAL_ERROR "Invalid configuration signing policy field ${_field}")
        endif()
        string(LENGTH "${CONFIG_POLICY_${_field}}" _id_length)
        if(_id_length GREATER 31)
            message(FATAL_ERROR "Configuration signing policy field ${_field} exceeds 31 characters")
        endif()
    endforeach()
    string(JSON CONFIG_POLICY_KEY_COUNT LENGTH "${_config_policy}" keys)
    if(CONFIG_POLICY_KEY_COUNT LESS 1 OR CONFIG_POLICY_KEY_COUNT GREATER 2)
        message(FATAL_ERROR "Configuration signing policy needs one or two keys")
    endif()
    set(CONFIG_POLICY_KEY1_ID 0)
    set(CONFIG_POLICY_KEY1_BYTES 0)
    math(EXPR _last_key "${CONFIG_POLICY_KEY_COUNT} - 1")
    foreach(_index RANGE ${_last_key})
        string(JSON _key_fields LENGTH "${_config_policy}" keys ${_index})
        string(JSON _key_id GET "${_config_policy}" keys ${_index} key_id)
        string(JSON _key_type TYPE "${_config_policy}" keys ${_index} key_id)
        string(JSON _key_hex GET "${_config_policy}" keys ${_index} public_key_sec1)
        string(LENGTH "${_key_hex}" _key_hex_length)
        if(NOT _key_fields EQUAL 2 OR NOT _key_type STREQUAL "NUMBER" OR
           NOT _key_id MATCHES "^[1-9][0-9]*$" OR _key_id GREATER 4294967295 OR
           NOT _key_hex_length EQUAL 130 OR NOT _key_hex MATCHES "^04[0-9A-Fa-f]+$")
            message(FATAL_ERROR "Invalid configuration signing key entry ${_index}")
        endif()
        string(REGEX REPLACE "([0-9A-Fa-f][0-9A-Fa-f])" "0x\\1," _key_bytes "${_key_hex}")
        set(CONFIG_POLICY_KEY${_index}_ID ${_key_id})
        set(CONFIG_POLICY_KEY${_index}_BYTES "${_key_bytes}")
    endforeach()
    if(CONFIG_POLICY_KEY_COUNT EQUAL 2 AND CONFIG_POLICY_KEY0_ID EQUAL CONFIG_POLICY_KEY1_ID)
        message(FATAL_ERROR "Configuration signing key ids must be distinct")
    endif()
    set(_config_policy_dir "${CMAKE_BINARY_DIR}/generated/config_signing")
    configure_file("${CMAKE_CURRENT_LIST_DIR}/config_signing_policy.c.in"
                   "${_config_policy_dir}/config_signing_policy.c" @ONLY)
    configure_file("${CONFIG_SIGNING_POLICY}" "${_config_policy_dir}/config_signing_policy.json" COPYONLY)
    set(CONFIG_SIGNING_POLICY_SOURCE "${_config_policy_dir}/config_signing_policy.c")
    message(STATUS "Configuration signing policy: ${CONFIG_POLICY_KEY_COUNT} key(s)")
endif()
