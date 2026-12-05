if(TRANSPORT_BENCH)
    set(INSOLE_SOURCE "transport_bench.c")
elseif(BMI160_TEST)
    set(INSOLE_SOURCE "bmi160_test.c")
elseif(SENSOR_UDP_TEST)
    set(INSOLE_SOURCE "sensor_udp_test.c")
elseif(I2C_SCANNER_TEST)
    set(INSOLE_SOURCE "i2c_scanner.c")
elseif(FDC2214_TEST)
    set(INSOLE_SOURCE "fdc2214_test.c")
else()
    set(INSOLE_SOURCE "smart_insole_rtos.c")
endif()
idf_component_register(SRCS "${INSOLE_SOURCE}"
                    INCLUDE_DIRS "."
                    REQUIRES protocomm bt driver esp_adc esp_event esp_netif esp_timer esp_wifi json nvs_flash vfs)

if(FDC2214_TEST AND FDC_IDLE_TUNING)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FDC_IDLE_TUNING=1)
endif()

option(FDC_DEFAULT_DRIVE "Use factory reset drive code zero for diagnostic testing" OFF)
if(FDC2214_TEST AND FDC_DEFAULT_DRIVE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FDC_DEFAULT_DRIVE=1)
endif()

if(FDC2214_TEST AND FDC_ISOLATED_SCAN)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FDC_ISOLATED_SCAN=1)
endif()

set(FDC_FAST_UART OFF CACHE BOOL "Switch console UART to 921600 for high-rate diagnostics")
if(FDC2214_TEST AND FDC_FAST_UART)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FDC_FAST_UART=1 FDC_FAST_UART_BAUD=921600)
endif()

set(FDC_I2C_HZ "100000" CACHE STRING "FDC2214 I2C clock in Hz (100000..1000000)")
if(FDC_I2C_HZ LESS 100000 OR FDC_I2C_HZ GREATER 1000000)
    message(FATAL_ERROR "FDC_I2C_HZ must be 100000..1000000")
endif()
set(FDC_LOG_EVERY_N "1" CACHE STRING "Print every Nth acquired frame for high-rate diagnostics")
if(FDC_LOG_EVERY_N LESS 1)
    message(FATAL_ERROR "FDC_LOG_EVERY_N must be positive")
endif()
set(FDC_READ_POLL_MS "10" CACHE STRING "Polling interval while waiting for an FDC conversion (ms)")
if(FDC_READ_POLL_MS LESS 1)
    message(FATAL_ERROR "FDC_READ_POLL_MS must be positive")
endif()
if(FDC2214_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        FDC_I2C_HZ=${FDC_I2C_HZ}
        FDC_LOG_EVERY_N=${FDC_LOG_EVERY_N}
        FDC_READ_POLL_MS=${FDC_READ_POLL_MS})
endif()

set(FDC_RCOUNT "65535" CACHE STRING "FDC2214 conversion count (0x0100..0xffff)")
set(FDC_SETTLECOUNT "4096" CACHE STRING "FDC2214 settle count (1..0xffff)")
set(FDC_LOOP_PERIOD_MS "100" CACHE STRING "Minimum diagnostic loop period in milliseconds")
set(FDC_TARGET_HZ "0" CACHE STRING "Diagnostic frame rate; 0 uses FDC_LOOP_PERIOD_MS")
if(FDC_TARGET_HZ LESS 0 OR FDC_TARGET_HZ GREATER 100)
    message(FATAL_ERROR "FDC_TARGET_HZ must be 0..100")
endif()
if(FDC_RCOUNT LESS 256 OR FDC_RCOUNT GREATER 65535)
    message(FATAL_ERROR "FDC_RCOUNT must be 256..65535")
endif()
if(FDC_SETTLECOUNT LESS 1 OR FDC_SETTLECOUNT GREATER 65535)
    message(FATAL_ERROR "FDC_SETTLECOUNT must be 1..65535")
endif()
if(FDC_LOOP_PERIOD_MS LESS 1)
    message(FATAL_ERROR "FDC_LOOP_PERIOD_MS must be positive")
endif()
if(FDC2214_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        FDC_RCOUNT=${FDC_RCOUNT}
        FDC_SETTLECOUNT=${FDC_SETTLECOUNT}
        FDC_TARGET_HZ=${FDC_TARGET_HZ}
        FDC_LOOP_PERIOD_MS=${FDC_LOOP_PERIOD_MS})
endif()

if(INSOLE_SIDE STREQUAL "LEFT")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE INSOLE_SIDE_LEFT=1)
elseif(NOT INSOLE_SIDE STREQUAL "RIGHT")
    message(FATAL_ERROR "INSOLE_SIDE must be RIGHT or LEFT")
endif()

if(NOT INSOLE_PROFILE STREQUAL "PRODUCTION8" AND NOT INSOLE_PROFILE STREQUAL "TRIAL4")
    message(FATAL_ERROR "INSOLE_PROFILE must be PRODUCTION8 or TRIAL4")
endif()
