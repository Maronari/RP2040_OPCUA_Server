# CMake minimum required version
cmake_minimum_required(VERSION 3.13)

if(POLICY CMP0077)
    cmake_policy(SET CMP0077 NEW)
endif()

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type")
endif()
set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)

# Pull in SDK (must be before project)
if(NOT DEFINED PICO_SDK_PATH)
    set(PICO_SDK_PATH ${CMAKE_SOURCE_DIR}/libraries/pico-sdk)
    message(STATUS "PICO_SDK_PATH = ${PICO_SDK_PATH}")
endif()

if(NOT DEFINED PICO_BOARD_HEADER_DIRS)
    set(PICO_BOARD_HEADER_DIRS ${CMAKE_SOURCE_DIR}/boards/include/boards CACHE STRING "Additional Pico board header directories")
else()
    list(APPEND PICO_BOARD_HEADER_DIRS ${CMAKE_SOURCE_DIR}/boards/include/boards)
    list(REMOVE_DUPLICATES PICO_BOARD_HEADER_DIRS)
    set(PICO_BOARD_HEADER_DIRS ${PICO_BOARD_HEADER_DIRS} CACHE STRING "Additional Pico board header directories" FORCE)
endif()

# --- Board profile ----------------------------------------------------------
# A driver pack is a board profile, not only a driver list: "industrial"
# builds exist solely for RP2350_INDUSTRIAL_MVP_V1 and "base" for the
# reference Waveshare Core2350B + W5500 module. Everything board-specific
# follows from the pack -- PICO_BOARD (PSRAM chip-select, RP2350B, Flash
# size) and the W5500 SPI pins -- so an industrial driver set can never be
# built against the reference board's wiring or the other way round.
# Contradicting values are rejected, not silently overridden. See the
# driver-pack manifest section below for what each pack compiles in.
set(FIRMWARE_DRIVER_PACK "base" CACHE STRING
    "Named driver-pack manifest and board profile: base (reference Waveshare Core2350B + W5500 module, the default) or industrial (RP2350_INDUSTRIAL_MVP_V1 only)")
set_property(CACHE FIRMWARE_DRIVER_PACK PROPERTY STRINGS base industrial)
if(FIRMWARE_DRIVER_PACK STREQUAL "industrial")
    set(_firmware_pack_board rp2350_industrial_mvp_v1)
    set(_firmware_pack_industrial_w5500_pins ON)
elseif(FIRMWARE_DRIVER_PACK STREQUAL "base")
    set(_firmware_pack_board waveshare_core2350b_16mb_psram8mb)
    set(_firmware_pack_industrial_w5500_pins OFF)
else()
    message(FATAL_ERROR "FIRMWARE_DRIVER_PACK must be 'base' or 'industrial', got '${FIRMWARE_DRIVER_PACK}'")
endif()

if(NOT DEFINED PICO_BOARD)
    set(PICO_BOARD ${_firmware_pack_board} CACHE STRING "Pico board (follows FIRMWARE_DRIVER_PACK)")
elseif(NOT PICO_BOARD STREQUAL _firmware_pack_board)
    message(FATAL_ERROR
            "PICO_BOARD='${PICO_BOARD}' does not match FIRMWARE_DRIVER_PACK='${FIRMWARE_DRIVER_PACK}', "
            "which requires PICO_BOARD='${_firmware_pack_board}'. The board follows the pack: drop "
            "-DPICO_BOARD (or reconfigure with -UPICO_BOARD) and select the pack instead.")
endif()

# FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS used to be an independent option,
# which let an industrial build keep the reference module's W5500 pins. It
# is now derived from the pack; a stale or explicit cache entry that
# disagrees is an error rather than a second source of truth.
get_property(_firmware_w5500_pins_cached CACHE FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS PROPERTY TYPE SET)
if(_firmware_w5500_pins_cached)
    if((FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS AND NOT _firmware_pack_industrial_w5500_pins) OR
       (NOT FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS AND _firmware_pack_industrial_w5500_pins))
        message(FATAL_ERROR
                "FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS=${FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS} contradicts "
                "FIRMWARE_DRIVER_PACK='${FIRMWARE_DRIVER_PACK}'. The W5500 pin mapping now follows the pack; "
                "reconfigure with -UFIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS.")
    endif()
    unset(FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS CACHE)
endif()
set(FIRMWARE_ENABLE_INDUSTRIAL_W5500_PINS ${_firmware_pack_industrial_w5500_pins})

if(NOT DEFINED WIZNET_CHIP)
    set(WIZNET_CHIP W5500 CACHE STRING "WIZnet Ethernet chip")
endif()
set_property(CACHE WIZNET_CHIP PROPERTY STRINGS W5100S W5500)

if(NOT DEFINED PICO_DEOPTIMIZED_DEBUG AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    # Fully de-optimized Debug is too slow for OPC UA Basic256Sha256
    # handshakes on RP2350: UaExpert times out during OpenSecureChannel.
    set(PICO_DEOPTIMIZED_DEBUG OFF)
endif()

option(BUILD_LEGACY_EXAMPLES "Build legacy example targets" OFF)
option(OTA_BUILD_BOOTLOADER "Build the OTA bootloader target" OFF)
option(OTA_BOOT_HANDOFF_PROBE "Build the Debug-only T2 watchdog-handoff candidate fixture" OFF)
option(W5X00_DIAGNOSTIC_NO_OPCUA "Build network diagnostics firmware without open62541/opcua model" OFF)

include(${CMAKE_SOURCE_DIR}/cmake/benchmark_profile.cmake)

if(W5X00_DIAGNOSTIC_NO_OPCUA AND OTA_BUILD_BOOTLOADER)
    message(FATAL_ERROR
            "W5X00_DIAGNOSTIC_NO_OPCUA cannot be combined with OTA_BUILD_BOOTLOADER; "
            "the network-only diagnostic image is not a release/factory artifact")
endif()

include(${CMAKE_SOURCE_DIR}/patches/apply_submodule_patches.cmake)
rp2_apply_submodule_patch(
    libraries/pico-sdk
    patches/submodules/pico-sdk-lwip-freertos-init.patch)
rp2_apply_submodule_patch(
    libraries/FreeRTOS-Kernel
    patches/submodules/freertos-malloc-diagnostics.patch)

include(pico_sdk_import.cmake)
include(rp2040_hat_lwip_c_sdk_version.cmake)
include(rp2040_hat_freertos_c_sdk_version.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/firmware_version.cmake)

# Set project name
set(PROJECT_NAME RP2-HAT-LWIP-C)

# Set project informations
project(${PROJECT_NAME} VERSION ${RP2_FIRMWARE_VERSION} LANGUAGES C CXX ASM)

# The default -O3 image overflows OTA Bank A. Normalize only Release
# optimization, retaining SDK debug info, NDEBUG and other toolchain flags.
# The loader verifier still applies its target-local -O2 for its time budget.
foreach(_lang IN ITEMS C CXX ASM)
    set(_flags CMAKE_${_lang}_FLAGS_RELEASE)
    string(REGEX REPLACE "(^|[ \t])-O[^ \t]*" "" _release_flags "${${_flags}}")
    string(STRIP "${_release_flags} -Os" _release_flags)
    set(${_flags} "${_release_flags}" CACHE STRING
        "Flags used by the ${_lang} compiler during Release builds." FORCE)
endforeach()
unset(_flags)
unset(_release_flags)

include(${CMAKE_SOURCE_DIR}/cmake/ota_measurement.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Initialize the SDK
pico_sdk_init()

include(${CMAKE_SOURCE_DIR}/ota/cmake/ota_layout.cmake)

set(_device_identity_cert_default "")
set(_device_identity_key_default "")
if(EXISTS "${CMAKE_SOURCE_DIR}/static/certs/server.crt.der" AND
   EXISTS "${CMAKE_SOURCE_DIR}/static/certs/server.key.pem")
    set(_device_identity_cert_default "${CMAKE_SOURCE_DIR}/static/certs/server.crt.der")
    set(_device_identity_key_default "${CMAKE_SOURCE_DIR}/static/certs/server.key.pem")
endif()

set(DEVICE_IDENTITY_CERT_DER_FILE
    "${_device_identity_cert_default}"
    CACHE FILEPATH "DER-encoded OPC UA device certificate to provision into flash")
set(DEVICE_IDENTITY_PRIVATE_KEY_FILE
    "${_device_identity_key_default}"
    CACHE FILEPATH "PEM or DER OPC UA private key to provision into flash")

if(${WIZNET_CHIP} STREQUAL W5100S)
    add_definitions(-D_WIZCHIP_=W5100S)
elseif(${WIZNET_CHIP} STREQUAL W5500)
    add_definitions(-D_WIZCHIP_=W5500)
else()
    message(FATAL_ERROR "WIZNET_CHIP is wrong = ${WIZNET_CHIP}")
endif()

# Set the project root directory if it's not already defined, as may happen if
# the tests folder is included directly by a parent project, without including
# the top level CMakeLists.txt.
if(NOT DEFINED FREERTOS_DIR)
    set(FREERTOS_DIR ${CMAKE_SOURCE_DIR}/libraries/FreeRTOS-Kernel)
    message(STATUS "FREERTOS_DIR = ${FREERTOS_DIR}")
endif()

if(NOT DEFINED WIZNET_DIR)
    set(WIZNET_DIR ${CMAKE_SOURCE_DIR}/libraries/ioLibrary_Driver)
    message(STATUS "WIZNET_DIR = ${WIZNET_DIR}")
endif()

if(NOT DEFINED PORT_DIR)
    set(PORT_DIR ${CMAKE_SOURCE_DIR}/port)
    message(STATUS "PORT_DIR = ${PORT_DIR}")
endif()

if(NOT DEFINED OPEN62541_DIR)
    set(OPEN62541_DIR ${PORT_DIR}/open62541)
    message(STATUS "OPEN62541_DIR = ${OPEN62541_DIR}")
endif()

add_definitions(-DUA_ARCHITECTURE_FREERTOSLWIP)
add_definitions(-DSET_TRUSTED_CERT_IN_SAMPLES)

# --- Driver-pack manifest (ROADMAP.md 5.1 "driver-pack manifests") --------
# Named, buildable sets of native drivers. Only "base" (the generic
# reference drivers that predate v0.5.1 and apply to any board) and
# "industrial" (RP2350_INDUSTRIAL_MVP_V1's full v0.5.1 T3-T13 driver set)
# are defined today -- "environmental"/"motion"/"development" remain open
# (docs/releases/v0.5.1.md ROADMAP.md:552 tracking) since their actual
# driver composition is not specified by any project document and needs a
# product-scope decision, not a guess.
#
# Selecting "base" -- the default since 2026-09-12 -- forces every v0.5.1
# industrial-only FIRMWARE_ENABLE_NATIVE_* option OFF unless a caller has
# already set it explicitly (via -D or a prior cache entry, checked with
# DEFINED before this ever touches the cache), so the reference
# RP2350 + W5500 board neither carries nor initializes drivers for hardware
# it does not have. Together with app/basic_profile's industrial board
# bindings -- which exist only when those drivers are compiled in -- that
# makes ROADMAP.md:551's "keep the reference-board profile and
# RP2350_INDUSTRIAL_MVP_V1 board profile separate" true at runtime, not
# just at link time. The default was "industrial" until 2026-09-12, which
# is why reference images built before then carried the full industrial
# driver set.
#
# Selecting "industrial" leaves every one of those options at its own
# existing default (ON) and builds the complete RP2350_INDUSTRIAL_MVP_V1
# profile: all industrial drivers, their board bus/counter bindings, and a
# seed configuration populating every AI/AO/DI/DO/UIC channel -- on the
# industrial board header and W5500 pins only.
#
# FIRMWARE_DRIVER_PACK itself, and the board it implies, are declared in
# the "Board profile" section near the top of this file, before the SDK
# reads PICO_BOARD.
if(FIRMWARE_DRIVER_PACK STREQUAL "base")
    set(FIRMWARE_INDUSTRIAL_ONLY_OPTIONS
        FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER
        FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER
        FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER
        FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER
        FIRMWARE_ENABLE_NATIVE_UIC_DRIVER
        FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT
        FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER
        FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE
        )
    foreach(_firmware_industrial_option ${FIRMWARE_INDUSTRIAL_ONLY_OPTIONS})
        if(NOT DEFINED ${_firmware_industrial_option})
            set(${_firmware_industrial_option} OFF CACHE BOOL "Defaulted OFF by FIRMWARE_DRIVER_PACK=base")
        endif()
    endforeach()
endif()

set(_modbus_default OFF)
if(FIRMWARE_DRIVER_PACK STREQUAL "industrial")
    set(_modbus_default ON)
endif()
option(FIRMWARE_ENABLE_COMPUTED_CHANNELS "Read-only computed channel graphs and signed schema 4" OFF)
option(FIRMWARE_ENABLE_MODBUS_RTU "Read-only industrial Modbus RTU master" ${_modbus_default})
option(FIRMWARE_ENABLE_MODBUS_TCP "Read-only industrial Modbus TCP client" ${_modbus_default})
option(MODBUS_TCP_REFERENCE_TEST "Build only the unsigned reference TCP lab application" OFF)
set(PROFILE_HARDWARE_ID "${PICO_BOARD}/${WIZNET_CHIP}")
if(MODBUS_TCP_REFERENCE_TEST)
    if(NOT FIRMWARE_DRIVER_PACK STREQUAL "base" OR NOT WIZNET_CHIP STREQUAL "W5500"
       OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug" OR OTA_BUILD_BOOTLOADER OR FIRMWARE_ENABLE_MODBUS_RTU
       OR NOT FIRMWARE_BENCHMARK_PROFILE STREQUAL "off" OR W5X00_DIAGNOSTIC_NO_OPCUA
       OR FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT OR BUILD_LEGACY_EXAMPLES)
        message(FATAL_ERROR "TCP lab firmware requires reference base Debug/W5500 without RS485 or bootloader")
    endif()
    set(PROFILE_HARDWARE_ID "rp2350_tcp_lab/W5500")
elseif(FIRMWARE_ENABLE_MODBUS_TCP AND NOT FIRMWARE_DRIVER_PACK STREQUAL "industrial")
    message(FATAL_ERROR "Modbus TCP requires the industrial driver pack")
endif()
if(FIRMWARE_ENABLE_MODBUS_RTU AND NOT FIRMWARE_DRIVER_PACK STREQUAL "industrial")
    message(FATAL_ERROR "Modbus RTU requires the industrial driver pack")
endif()

# Add libraries in subdirectories
if(FIRMWARE_ENABLE_MODBUS_TCP)
    # All SDK lwIP translation units must see identical pool and netif options.
    add_compile_definitions(FIRMWARE_ENABLE_MODBUS_TCP=1)
endif()
add_subdirectory(${CMAKE_SOURCE_DIR}/libraries)
add_subdirectory(${PORT_DIR})
add_subdirectory(drivers)
add_subdirectory(ota)
add_subdirectory(services)
if(NOT W5X00_DIAGNOSTIC_NO_OPCUA)
    add_subdirectory(opcua_model)
endif()
add_subdirectory(app)

if(OTA_VERIFIER_RAM_PROBE)
    target_compile_definitions(OTA_VERIFIER PRIVATE OTA_VERIFIER_MEASUREMENT=1)
    include(${CMAKE_SOURCE_DIR}/static/tests/ota_verifier_ram_probe/CMakeLists.txt)
endif()

if(OTA_BUILD_BOOTLOADER AND EXISTS ${CMAKE_SOURCE_DIR}/bootloader/CMakeLists.txt)
    add_subdirectory(bootloader)
    include(${CMAKE_SOURCE_DIR}/ota/cmake/ota_artifacts.cmake)
endif()

if(OTA_BOOT_HANDOFF_PROBE)
    include(${CMAKE_SOURCE_DIR}/static/tests/ota_boot_handoff_probe/CMakeLists.txt)
endif()

if(BUILD_LEGACY_EXAMPLES)
    add_subdirectory(examples)
endif()

# Set compile options
add_compile_options(
        -Wall
        -Wno-format          # int != int32_t as far as the compiler is concerned because gcc has int32_t as long int
        -Wno-unused-function # we have some for the docs that aren't called
        -Wno-maybe-uninitialized
)
