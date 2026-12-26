cmake_minimum_required(VERSION 3.16)
project(octool_cli LANGUAGES C CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    message(FATAL_ERROR "octool-cli requires the Linux x86_64 hardware backend")
endif()
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
include(CTest)
add_subdirectory(../gui/core core)
file(STRINGS ../VERSION OCTOOL_VERSION LIMIT_COUNT 1)
add_library(octool_linux STATIC ../gui/platform/linux_cpu.cpp ../gui/platform/linux_hwio.cpp
    ../gui/platform/linux_inventory_native.cpp ../gui/platform/linux_amd_pm.cpp ../port/hal/octool_hwio.c)
target_include_directories(octool_linux PUBLIC ../gui)
target_link_libraries(octool_linux PUBLIC octool_core)
add_library(octool_commands STATIC commands.cpp json.cpp r8_commands.cpp)
include("${CMAKE_CURRENT_SOURCE_DIR}/r9_cli.cmake" OPTIONAL)
target_link_libraries(octool_commands PUBLIC octool_linux)
target_compile_definitions(octool_commands PRIVATE OCTOOL_VERSION="${OCTOOL_VERSION}")
add_executable(octool-cli main.cpp)
target_link_libraries(octool-cli PRIVATE octool_commands)
foreach(target octool_linux octool_commands octool-cli)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
endforeach()
if(BUILD_TESTING)
    add_executable(cli_test tests.cpp)
    target_link_libraries(cli_test PRIVATE octool_commands)
    target_compile_options(cli_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME cli_commands COMMAND cli_test)
    set_tests_properties(cli_commands PROPERTIES TIMEOUT 60)
    find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)
    add_test(NAME cli_process COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_process.py" "$<TARGET_FILE:octool-cli>" "$<TARGET_FILE:cli_test>")
    set_tests_properties(cli_process PROPERTIES TIMEOUT 60)
    add_test(NAME cli_six_platforms COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_six_platforms.py" "$<TARGET_FILE:octool-cli>")
    add_test(NAME cli_r4_platforms COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_r4_platforms.py"
        "$<TARGET_FILE:octool-cli>" --scratch "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME cli_r5_platforms COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_r5_platforms.py"
        "$<TARGET_FILE:octool-cli>" --scratch "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME cli_r6_platforms COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_r6_platforms.py"
        "$<TARGET_FILE:octool-cli>" --scratch "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME cli_r7_platforms COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_r7_platforms.py"
        "$<TARGET_FILE:octool-cli>" --scratch "${CMAKE_CURRENT_BINARY_DIR}")
    foreach(r9_cli_domain
            r9_d01_cli
            r9_d02_cli
            r9_d03_cli
            r9_d04_cli
            r9_d05_cli
            r9_d06_cli
            r9_d07_cli
            r9_d08_cli
            r9_d09_cli
            r9_d10_cli
            r9_d11_cli
            r9_d12_cli
            r9_d13_cli
            r9_parity_gate)
        add_executable(${r9_cli_domain}_test tests/${r9_cli_domain}_test.cpp)
        target_link_libraries(${r9_cli_domain}_test PRIVATE octool_commands)
        target_compile_options(${r9_cli_domain}_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        add_test(NAME cli_${r9_cli_domain} COMMAND ${r9_cli_domain}_test)
        set_tests_properties(cli_${r9_cli_domain} PROPERTIES TIMEOUT 60)
    endforeach()
endif()
install(TARGETS octool-cli RUNTIME DESTINATION bin)
install(FILES ../docs/headless-cli.md ../docs/umc-offline.md ../docs/intel-uncore-recovery.md ../docs/ddr5-xmp-recovery.md ../docs/ddr5-expo-recovery.md ../docs/ddr4-xmp-recovery.md ../docs/spd-cas-recovery.md ../docs/spd-base-timings.md ../docs/spd-profile-geometry.md ../docs/spd-user-enhanced.md ../docs/amd-pm-recovery.md ../docs/amd-granite-pm.md DESTINATION share/doc/octool-cli)
install(FILES ../gui/LICENSE DESTINATION share/licenses/octool-cli)
install(FILES ../docs/original-board-panels.md DESTINATION share/doc/octool-cli)
install(DIRECTORY ../analysis/fixtures/ DESTINATION share/doc/octool-cli/examples
    FILES_MATCHING PATTERN "board-*.json" PATTERN "w790-rails-refresh.json" PATTERN "r6-*.json"
    PATTERN "r7-*.json" PATTERN "r7-*-oracle.json" EXCLUDE
    PATTERN "r7-x870e-b-policy-late-rise.bin" PATTERN "r7-x870e-d-*.hoblist"
    PATTERN "z790-adl-timings-simulated.json" PATTERN "z790-tppd-sources-simulated.json" PATTERN "z790-kmod-tppd-simulated.json"
    PATTERN "z790-adl-mmio-rows-simulated.json" PATTERN "z790-adl-primary-simulated.json"
    PATTERN "z790-adl-reset-rows*-simulated.json" PATTERN "z790-tvb-*.json"
    PATTERN "x870e-pm-producers-r5.json" PATTERN "granite-shaper-mp5-partial-r5.bin"
    PATTERN "granite-hob-pm-*.hob" PATTERN "granite-hob-pm-*.pm" PATTERN "granite-hob-pm-*.hoblist"
    PATTERN "granite-apob-pair-r4.hoblist" PATTERN "granite-apob-pair-r4.apob"
    PATTERN "granite-apob-prefix-pointer-short-r5.hoblist"
    PATTERN "granite-shaper-feature-mask-*.qz" PATTERN "granite-shaper-upload-*.qz")
install(FILES ../docs/intel-clock.md ../docs/intel-memory.md ../docs/intel-memory-extended.md ../docs/intel-memory-refresh.md ../docs/intel-memory-temperature.md DESTINATION share/doc/octool-cli)
install(FILES ../docs/intel-tvb.md ../docs/intel-energy.md ../docs/intel-avx-offset.md ../docs/intel-thermal.md ../docs/intel-limits.md DESTINATION share/doc/octool-cli)
install(FILES ../docs/intel-iccmax.md ../docs/intel-bclk-voltage.md ../docs/intel-energy-counters.md ../docs/intel-pl4.md DESTINATION share/doc/octool-cli)
install(FILES ../docs/amd-pstates-legacy.md ../docs/amd-pstates-electrical.md DESTINATION share/doc/octool-cli)
install(FILES ../docs/amd-manual-oc.md ../docs/amd-pbo-limits.md DESTINATION share/doc/octool-cli)
install(FILES ../docs/amd-granite-controls.md ../docs/amd-granite-pbo-scalar.md
    ../docs/amd-granite-pbo-limits.md ../docs/amd-granite-oc-mode.md ../docs/amd-granite-curve-all.md
    ../docs/amd-granite-mapping-diagnostic.md ../docs/amd-granite-host-routing.md
    ../docs/amd-granite-local-config.md ../docs/amd-granite-map-acquisition.md DESTINATION share/doc/octool-cli)

install(FILES ../docs/amd-granite-curve-shaper.md ../docs/amd-granite-shaper-write.md
    ../docs/amd-granite-map-binding.md ../docs/amd-granite-rail-policy.md DESTINATION share/doc/octool-cli)
