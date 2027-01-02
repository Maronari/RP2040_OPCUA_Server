option(FIRMWARE_ENABLE_NATIVE_INTERNAL_TEMP_DRIVER "Build the native internal-temperature channel driver" ON)
option(FIRMWARE_ENABLE_NATIVE_ADC_VOLTAGE_DRIVER "Build the native ADC-voltage channel driver" ON)
option(FIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER "Build the native GPIO-input channel driver" ON)
option(FIRMWARE_ENABLE_NATIVE_GPIO_OUTPUT_DRIVER "Build the native GPIO-output (writable) channel driver" ON)
option(FIRMWARE_ENABLE_NATIVE_SYNTHETIC_DRIVER "Build the native synthetic benchmark/loopback channel driver (no hardware dependency)" ON)
option(FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER "Build the native ADS8688 industrial SPI ADC channel driver (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER "Build the native AD5422 industrial analog-output channel driver (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER "Build the native MAX22190 industrial digital-input channel driver (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER "Build the native IPS2050 protected high-side digital-output channel driver (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_UIC_DRIVER "Build the native UIC universal-input channel driver (digital input/pulse count/frequency/period; pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT "Build the real RP2350 UART-backed half-duplex RS-485 transport binding for ISOW1432 (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER "Build the TPS3851 external supervisor/watchdog GPIO driver (pre-hardware: compile/mock validated only)" ON)
option(FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE "Build the board-level diagnostics collection service (requires FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER; pre-hardware: compile/mock validated only)" ON)

set(FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES)
if(FIRMWARE_ENABLE_COMPUTED_CHANNELS)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/computed_channel.c src/computed_driver.c)
    set_source_files_properties(src/computed_channel.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
endif()
if(FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/board_fault_inputs.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_INTERNAL_TEMP_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/internal_temperature_channel_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_ADC_VOLTAGE_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/adc_voltage_channel_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/gpio_input_channel_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_GPIO_OUTPUT_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/gpio_output_channel_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_SYNTHETIC_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/synthetic_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/ads8688_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/ad5422_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/max22190_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/ips2050_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_UIC_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/uic_driver.c src/rp2350_pio_edge_counter.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT)
    # uart_transport.c (the generic, dependency-free bus contract,
    # mirroring spi_transport.c/i2c_transport.c) is always built below
    # regardless of this option; only the real hardware_uart-backed
    # binding is conditional.
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/rp2350_rs485_uart.c)
endif()
if(FIRMWARE_ENABLE_MODBUS_RTU OR FIRMWARE_ENABLE_MODBUS_TCP)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/modbus_registers.c)
endif()
if(FIRMWARE_ENABLE_MODBUS_TCP)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/modbus_tcp.c src/modbus_tcp_client.c src/modbus_tcp_channel_driver.c
         ${PORT_DIR}/lwip/modbus_tcp_transport.c)
endif()
if(FIRMWARE_ENABLE_MODBUS_RTU)
    if(NOT FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT)
        message(FATAL_ERROR "Modbus RTU requires native RS-485")
    endif()
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/modbus_rtu.c src/modbus_rtu_channel_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER)
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/tps3851_watchdog_driver.c)
endif()
if(FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER OR FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER OR FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER)
    # Shared RP2350 SPI board-binding, reused by every SPI-based industrial
    # driver; excluded from the ELF only when none of them are enabled.
    list(APPEND FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES src/rp2350_spi_bus.c)
endif()

add_library(FIRMWARE_DRIVERS STATIC
        src/maintenance_journal_backend.c
        src/history_flash_backend.c
        src/config_transaction_backend.c
        src/audit_journal_backend.c
        src/diag_journal.c
        ../services/src/maintenance_journal_codec.c
        src/led_driver.c
        src/platform_clock.c
        src/rtc_driver.c
        # I2C SDK surface with no consumer on RP2350_INDUSTRIAL_MVP_V1 since
        # the 2026-09-10 hardware change removed every I2C device from the
        # board (HARDWARE_MVP.md). Both are board-agnostic and stay
        # unconditionally compiled so they cannot rot before the next I2C
        # device driver needs them. This costs nothing in the image: with
        # nothing referencing them, --gc-sections drops both entirely
        # (verified -- no i2c_bus/i2c_transport symbol survives into the
        # linked ELF, including rp2350_i2c_bus.c's 2-byte init latch).
        src/i2c_transport.c
        src/rp2350_i2c_bus.c
        src/spi_transport.c
        src/uart_transport.c
        src/temp_sensor_driver.c
        src/w5x00_ethernet_driver.c
        src/watchdog_driver.c
        ${FIRMWARE_NATIVE_CHANNEL_DRIVER_SOURCES}
        )

add_library(FLASH_OPERATION_COORDINATOR STATIC
        src/flash_operation_coordinator.c
        )
target_include_directories(FLASH_OPERATION_COORDINATOR PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        )
target_link_libraries(FLASH_OPERATION_COORDINATOR PUBLIC
        FREERTOS_FILES
        pico_flash
        hardware_flash
        )

target_include_directories(FIRMWARE_DRIVERS PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/services/include
        ${PICO_SDK_PATH}/lib/lwip/src/include
        ${PICO_SDK_PATH}/lib/lwip/contrib/ports/freertos/include
        ${PICO_SDK_PATH}/src/rp2_common/pico_lwip/include
        ${PICO_SDK_PATH}/src/rp2_common/pico_rand/include
        )

if(FIRMWARE_ENABLE_NATIVE_UIC_DRIVER)
    # Generates uic_pulse_counter.pio.h (pio_program_t + default-config
    # helper) into the build tree and adds it as a public include dir of
    # FIRMWARE_DRIVERS -- see src/uic_pulse_counter.pio and
    # src/rp2350_pio_edge_counter.c.
    pico_generate_pio_header(FIRMWARE_DRIVERS ${CMAKE_CURRENT_SOURCE_DIR}/src/uic_pulse_counter.pio)
endif()

ota_layout_apply_to_target(FIRMWARE_DRIVERS)

# Driver switches alone must never activate the industrial wiring on base.
if(FIRMWARE_DRIVER_PACK STREQUAL "industrial")
    if(NOT FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER OR
       NOT FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE OR
       NOT FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER OR
       NOT FIRMWARE_ENABLE_NATIVE_ADC_VOLTAGE_DRIVER)
        message(FATAL_ERROR "Industrial supervision requires TPS3851, board diagnostics, IPS2050 and ADC voltage")
    endif()
    target_compile_definitions(FIRMWARE_DRIVERS PUBLIC FIRMWARE_INDUSTRIAL_SUPERVISION=1)
endif()

target_compile_definitions(FIRMWARE_DRIVERS PUBLIC
        $<$<BOOL:${FIRMWARE_ENABLE_MODBUS_RTU}>:FIRMWARE_ENABLE_MODBUS_RTU=1>
        PICO_FLASH_ASSERT_ON_UNSAFE=0
        PICO_FLASH_ASSUME_CORE1_SAFE=1
        FIRMWARE_ENABLE_NATIVE_INTERNAL_TEMP_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_INTERNAL_TEMP_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_ADC_VOLTAGE_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_ADC_VOLTAGE_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_GPIO_OUTPUT_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_GPIO_OUTPUT_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_SYNTHETIC_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_SYNTHETIC_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_ADS8688_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_AD5422_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_MAX22190_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_IPS2050_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_UIC_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_UIC_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT=$<BOOL:${FIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT}>
        FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER=$<BOOL:${FIRMWARE_ENABLE_NATIVE_TPS3851_WATCHDOG_DRIVER}>
        FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE=$<BOOL:${FIRMWARE_ENABLE_NATIVE_BOARD_DIAGNOSTICS_SERVICE}>
        )

target_link_libraries(FIRMWARE_DRIVERS PUBLIC
        FLASH_OPERATION_COORDINATOR
        pico_stdlib
        pico_aon_timer
        pico_flash
        hardware_adc
        hardware_clocks
        hardware_dma
        hardware_i2c
        hardware_pio
        hardware_spi
        hardware_uart
        hardware_watchdog
        hardware_flash
        pico_async_context_freertos
        pico_lwip_freertos
        ETHERNET_FILES
        FREERTOS_FILES
        IOLIBRARY_FILES
        LWIP_FILES
        TIMER_FILES
        )
