cmake_minimum_required(VERSION 3.18)
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    message(FATAL_ERROR "Fault fixtures must be configured as a standalone host project")
endif()
project(rp2_fault_campaign LANGUAGES C)
if(CMAKE_CROSSCOMPILING OR NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "Use a native GCC build for the host campaign")
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(t6_controller controller.c)
target_compile_options(t6_controller PRIVATE -Wall -Wextra -Werror -UNDEBUG)
set_target_properties(t6_controller PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
add_custom_target(fault_campaign
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${CMAKE_BINARY_DIR}/campaign.json"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/run_fault_campaign.py"
            --controller "$<TARGET_FILE:t6_controller>"
            --output "${CMAKE_BINARY_DIR}/campaign.json"
    DEPENDS t6_controller
    VERBATIM USES_TERMINAL)
