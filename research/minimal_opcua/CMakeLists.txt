cmake_minimum_required(VERSION 3.13)

# This is deliberately a standalone research image.  It shares the checked-in
# Pico SDK, FreeRTOS, W5500/lwIP port and open62541 amalgamation with the
# production firmware, but does not add the production application's targets.
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${REPO_ROOT}/patches/apply_submodule_patches.cmake")
file(RELATIVE_PATH REPO_FROM_PROJECT "${CMAKE_SOURCE_DIR}" "${REPO_ROOT}")
rp2_apply_submodule_patch("${REPO_FROM_PROJECT}/libraries/pico-sdk"
    "${REPO_FROM_PROJECT}/patches/submodules/pico-sdk-lwip-freertos-init.patch")
rp2_apply_submodule_patch("${REPO_FROM_PROJECT}/libraries/FreeRTOS-Kernel"
    "${REPO_FROM_PROJECT}/patches/submodules/freertos-malloc-diagnostics.patch")

if(NOT DEFINED PICO_SDK_PATH)
    set(PICO_SDK_PATH "${REPO_ROOT}/libraries/pico-sdk")
endif()
set(PICO_BOARD_HEADER_DIRS "${REPO_ROOT}/boards/include/boards" CACHE STRING
    "Additional Pico board header directories" FORCE)
set(PICO_BOARD "waveshare_core2350b_16mb_psram8mb" CACHE STRING
    "Reference benchmark board" FORCE)

include("${REPO_ROOT}/pico_sdk_import.cmake")
project(rp2350b_minimal_opcua_rtt C CXX ASM)
include("${REPO_ROOT}/cmake/firmware_version.cmake")
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(FREERTOS_DIR "${REPO_ROOT}/libraries/FreeRTOS-Kernel")
set(WIZNET_DIR "${REPO_ROOT}/libraries/ioLibrary_Driver")
set(PORT_DIR "${REPO_ROOT}/port")

pico_sdk_init()

add_compile_definitions(
    _WIZCHIP_=W5500
    UA_ARCHITECTURE_FREERTOSLWIP
    MBEDTLS_USER_CONFIG_FILE="ssl_config.h"
    UA_LOGLEVEL=300
    RP2_OPEN62541_SKIP_DIAGNOSTICS_NODES=1)
add_compile_options(-Wall -Wextra -Werror=implicit-function-declaration
    -Wno-format -Wno-maybe-uninitialized)

add_library(minimal_freertos STATIC
    "${FREERTOS_DIR}/croutine.c"
    "${FREERTOS_DIR}/event_groups.c"
    "${FREERTOS_DIR}/list.c"
    "${FREERTOS_DIR}/queue.c"
    "${FREERTOS_DIR}/stream_buffer.c"
    "${FREERTOS_DIR}/tasks.c"
    "${FREERTOS_DIR}/timers.c"
    "${FREERTOS_DIR}/portable/ThirdParty/GCC/RP2350_ARM_NTZ/non_secure/port.c"
    "${FREERTOS_DIR}/portable/ThirdParty/GCC/RP2350_ARM_NTZ/non_secure/portasm.c"
    "${FREERTOS_DIR}/portable/MemMang/heap_4.c")
target_include_directories(minimal_freertos PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${PORT_DIR}/FreeRTOS-Kernel/inc"
    "${FREERTOS_DIR}/include"
    "${FREERTOS_DIR}/portable/ThirdParty/GCC/RP2350_ARM_NTZ/non_secure")
target_compile_definitions(minimal_freertos PUBLIC
    PICO_CONFIG_RTOS_ADAPTER_HEADER=${FREERTOS_DIR}/portable/ThirdParty/GCC/RP2350_ARM_NTZ/non_secure/freertos_sdk_config.h
    LIB_FREERTOS_KERNEL=1 FREE_RTOS_KERNEL_SMP=1)
target_link_libraries(minimal_freertos PUBLIC pico_base_headers hardware_clocks
    hardware_exception pico_multicore)

add_library(minimal_wiznet STATIC
    "${WIZNET_DIR}/Ethernet/socket.c"
    "${WIZNET_DIR}/Ethernet/wizchip_conf.c"
    "${WIZNET_DIR}/Ethernet/W5500/w5500.c")
target_include_directories(minimal_wiznet PUBLIC
    "${WIZNET_DIR}/Ethernet" "${WIZNET_DIR}/Ethernet/W5500")

add_library(minimal_iolibrary STATIC
    "${PORT_DIR}/ioLibrary_Driver/src/w5x00_spi.c"
    "${PORT_DIR}/ioLibrary_Driver/src/w5x00_gpio_irq.c")
target_include_directories(minimal_iolibrary PUBLIC
    "${WIZNET_DIR}/Ethernet" "${PORT_DIR}/ioLibrary_Driver/inc" "${PORT_DIR}")
target_link_libraries(minimal_iolibrary PRIVATE pico_stdlib hardware_spi hardware_dma
    hardware_clocks minimal_freertos)

add_library(minimal_psram STATIC "${PORT_DIR}/psram/psram_allocator.c")
target_include_directories(minimal_psram PUBLIC "${PORT_DIR}/psram")
target_link_libraries(minimal_psram PRIVATE minimal_freertos pico_stdlib hardware_clocks
    hardware_gpio hardware_sync)

add_library(minimal_ua_alloc STATIC
    "${PORT_DIR}/FreeRTOS-Kernel/inc/ua_port_alloc/ua_port_alloc.c")
target_include_directories(minimal_ua_alloc PUBLIC
    "${PORT_DIR}/FreeRTOS-Kernel/inc/ua_port_alloc")
target_link_libraries(minimal_ua_alloc PRIVATE minimal_freertos minimal_psram pico_stdlib)

add_library(minimal_lwip STATIC
    "${PORT_DIR}/lwip/w5x00_lwip.c"
    "${PORT_DIR}/lwip/lwip_psram_heap.c")
target_include_directories(minimal_lwip PUBLIC
    "${WIZNET_DIR}/Ethernet" "${PORT_DIR}" "${PORT_DIR}/lwip"
    "${PICO_SDK_PATH}/lib/lwip/src/include"
    "${PICO_SDK_PATH}/lib/lwip/contrib/ports/freertos/include"
    "${PICO_SDK_PATH}/src/rp2_common/pico_lwip/include"
    "${PICO_SDK_PATH}/src/rp2_common/pico_rand/include")
target_link_libraries(minimal_lwip PUBLIC minimal_freertos minimal_wiznet minimal_psram
    pico_lwip pico_lwip_nosys pico_lwip_contrib_freertos_headers pico_lwip_freertos)

# The committed amalgamation has MQTT PubSub compiled in.  This is its pinned
# header-only build dependency; no MQTT client/service is created by this image.
include(FetchContent)
cmake_policy(PUSH)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(minimal_mqtt_c
    URL https://github.com/LiamBindle/MQTT-C/archive/0f4c34c8cc00b16cfee094745d68b8cdbaecd8e0.tar.gz
    URL_HASH SHA256=985898405912dbddf50d8b446226763696e6390fbd6f38b66cede6f38e703086)
FetchContent_GetProperties(minimal_mqtt_c)
if(NOT minimal_mqtt_c_POPULATED)
    FetchContent_Populate(minimal_mqtt_c)
endif()
cmake_policy(POP)

add_library(minimal_open62541 STATIC
    "${PORT_DIR}/open62541/open62541.c"
    "${PORT_DIR}/mbedtls/mbedtls_alt_alloc.c"
    "${PORT_DIR}/mbedtls/mbedtls_alt_time.c"
    minimal_datetime.c)
target_include_directories(minimal_open62541 PUBLIC
    "${PORT_DIR}/open62541" "${PORT_DIR}/open62541/include" "${PORT_DIR}"
    "${PORT_DIR}/lwip" "${PORT_DIR}/mbedtls/inc" "${WIZNET_DIR}/Ethernet"
    "${minimal_mqtt_c_SOURCE_DIR}/include" "${minimal_mqtt_c_SOURCE_DIR}/src"
    "${PICO_SDK_PATH}/lib/lwip/src/include"
    "${PICO_SDK_PATH}/lib/lwip/contrib/ports/freertos/include"
    "${PICO_SDK_PATH}/src/rp2_common/pico_lwip/include"
    "${PICO_SDK_PATH}/src/rp2_common/pico_rand/include")
target_link_libraries(minimal_open62541 PUBLIC minimal_ua_alloc PRIVATE pico_lwip
    pico_lwip_nosys pico_lwip_contrib_freertos_headers pico_lwip_contrib_freertos
    minimal_freertos pico_stdlib pico_mbedtls)

add_executable(rp2350b_minimal_opcua
    minimal_opcua.c
    "${REPO_ROOT}/drivers/src/w5x00_ethernet_driver.c")
target_compile_definitions(rp2350b_minimal_opcua PRIVATE
    MINIMAL_FIRMWARE_VERSION="${RP2_FIRMWARE_VERSION}")
pico_set_program_version(rp2350b_minimal_opcua "${RP2_FIRMWARE_VERSION}")
target_include_directories(rp2350b_minimal_opcua PRIVATE
    "${REPO_ROOT}/drivers/include" "${PORT_DIR}/psram" "${PORT_DIR}/lwip")
target_link_libraries(rp2350b_minimal_opcua PRIVATE minimal_open62541 minimal_lwip
    minimal_iolibrary minimal_wiznet minimal_freertos minimal_psram pico_stdlib
    hardware_clocks hardware_spi pico_async_context_freertos)
pico_enable_stdio_usb(rp2350b_minimal_opcua 1)
pico_enable_stdio_uart(rp2350b_minimal_opcua 0)
pico_add_extra_outputs(rp2350b_minimal_opcua)
pico_set_linker_script(rp2350b_minimal_opcua
    "${PICO_SDK_PATH}/src/rp2_common/pico_crt0/rp2350/memmap_default.ld")

