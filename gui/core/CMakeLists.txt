cmake_minimum_required(VERSION 3.16)
project(octool_core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(Threads REQUIRED)

add_library(octool_core STATIC amd_pstates.cpp hardware.cpp helper_protocol.cpp amd_pm_native.cpp amd_granite_mapping.cpp amd_granite_core_status.cpp
    board_panel.cpp board_clock_generator.cpp board_w790.cpp board_w890.cpp board_tr5.cpp tr5_loadline.cpp
    tr5_first_apply.cpp tr5_first_enable.cpp tr5_full_refresh.cpp
    r4_w790_a.cpp r4_w790_b.cpp r4_w890_a.cpp r4_w890_b.cpp
    r4_wrx90_a.cpp r4_wrx90_b.cpp r4_trx50_a.cpp r4_trx50_b.cpp
    r4_z790_a.cpp r4_z790_b.cpp r4_x870e_a.cpp r4_x870e_b.cpp
    r5_w790_a.cpp r5_w790_b.cpp r5_w890_a.cpp r5_w890_b.cpp r5_wrx90_b.cpp
    r5_trx50_a.cpp r5_z790_a.cpp r5_z790_b.cpp r5_x870e_a.cpp
    r6_wrx90_a.cpp r6_wrx90_b.cpp r6_w790_a.cpp r6_w790_b.cpp r6_w890_a.cpp r6_w890_b.cpp
    r6_trx50_a.cpp r6_trx50_b.cpp r6_z790_a.cpp r6_z790_b.cpp r6_x870e_a.cpp r6_x870e_b.cpp
    r7_wrx90_a.cpp r7_wrx90_b.cpp r7_wrx90_c.cpp r7_wrx90_d.cpp
    r7_w790_a.cpp r7_w790_b.cpp r7_w790_c.cpp r7_w790_d.cpp
    r7_w890_a.cpp r7_w890_b.cpp r7_w890_c.cpp r7_w890_d.cpp
    r7_trx50_a.cpp r7_trx50_b.cpp r7_trx50_c.cpp r7_trx50_d.cpp
    r7_z790_a.cpp r7_z790_b.cpp r7_z790_c.cpp r7_z790_d.cpp
    r7_x870e_a.cpp r7_x870e_b.cpp r7_x870e_c.cpp r7_x870e_d.cpp
    r7_global_host.cpp r7_global_bus.cpp r7_global_route.cpp r7_global_profiles.cpp
    r7_w790_platform.cpp
    register_update.cpp intel_controls.cpp intel_oc.cpp intel_turbo.cpp intel_uncore.cpp intel_energy.cpp intel_thermal.cpp intel_limits.cpp amd_smu.cpp amd_curve.cpp amd_pbo.cpp amd_pm.cpp amd_umc.cpp umc_capture.cpp amd_topology.cpp spd.cpp intel_memory.cpp intel_mchbar.cpp intel_clock.cpp)
include("${CMAKE_CURRENT_SOURCE_DIR}/r8_core_sources.cmake" OPTIONAL)
include("${CMAKE_CURRENT_SOURCE_DIR}/r9_core_sources.cmake" OPTIONAL)
target_include_directories(octool_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(octool_core PUBLIC Threads::Threads)
if(MSVC)
    target_compile_options(octool_core PRIVATE /W4 /WX)
else()
    target_compile_options(octool_core PRIVATE -Wall -Wextra -Werror)
endif()

include(CTest)
if(BUILD_TESTING)
    foreach(component board_w790 board_w890 board_wrx90e board_trx50
            r4_w790_a r4_w790_b r4_w890_a r4_w890_b r4_wrx90_a r4_wrx90_b r4_trx50_a r4_trx50_b
            r4_z790_a r4_z790_b r4_x870e_a r4_x870e_b
            r5_w790_a r5_w790_b r5_w890_a r5_w890_b r5_wrx90_a r5_wrx90_b r5_trx50_a r5_trx50_b
            r5_z790_a r5_z790_b r5_x870e_a r5_x870e_b
            r6_wrx90_a r6_wrx90_b r6_w790_a r6_w790_b r6_w890_a r6_w890_b
            r6_trx50_a r6_trx50_b r6_z790_a r6_z790_b r6_x870e_a r6_x870e_b
            r7_wrx90_a r7_wrx90_b r7_wrx90_c r7_wrx90_d
            r7_w790_a r7_w790_b r7_w790_c r7_w790_d
            r7_w890_a r7_w890_b r7_w890_c r7_w890_d
            r7_trx50_a r7_trx50_b r7_trx50_c r7_trx50_d
            r7_z790_a r7_z790_b r7_z790_c r7_z790_d
            r7_x870e_a r7_x870e_b r7_x870e_c r7_x870e_d
            r7_global_host r7_global_bus r7_global_route r7_global_profiles
            r7_wrx90_platform r7_w790_platform r7_w890_platform r7_trx50_platform r7_z790_platform r7_x870e_platform
            pstates hardware helper_protocol platform memory amd_apob intel_oc intel_turbo intel_uncore intel_energy intel_thermal intel_limits intel_avx intel_bclk_voltage intel_iccmax intel_pl4 intel_vf intel_tvb intel_tvb_table intel_tvb_table_edit amd_curve amd_curve_all amd_pbo amd_pbo_query amd_power_adjustment amd_pbo_fmax amd_granite_fmax amd_granite_scalar amd_granite_mapping amd_granite_core_status amd_granite_controls amd_granite_curve amd_granite_shaper amd_pbo_limits amd_oc amd_oc_cores amd_pm amd_pm_native amd_granite_pm umc_capture spd intel_memory intel_clock)
        add_executable(${component}_core_test ../tests/${component}_core_test.cpp)
        target_link_libraries(${component}_core_test PRIVATE octool_core)
        # These regressions use assertions. Release builds must test too.
        if(MSVC)
            target_compile_options(${component}_core_test PRIVATE /W4 /WX
                "/FI${CMAKE_CURRENT_SOURCE_DIR}/../tests/test_assertions.h")
        else()
            target_compile_options(${component}_core_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        endif()
        add_test(NAME ${component}_core COMMAND ${component}_core_test)
        set_tests_properties(${component}_core PROPERTIES TIMEOUT 30)
    endforeach()
    # Exhaustive fault positions preserve the original 4 ms UMC index delay.
    # Windows timer granularity can make this synthetic test take longer.
    set_tests_properties(memory_core PROPERTIES TIMEOUT 120)
    set_tests_properties(amd_curve_core PROPERTIES TIMEOUT 90)
    # PBO faults/cancellations traverse all six mailbox arguments. Preserve the
    # real transport delays; Windows/macOS timer granularity makes this much
    # slower than Linux. This changes only the whole test executable deadline.
    set_tests_properties(amd_pbo_core PROPERTIES TIMEOUT 240)
    set_tests_properties(amd_pbo_fmax_core PROPERTIES TIMEOUT 240)
    set_tests_properties(amd_granite_fmax_core PROPERTIES TIMEOUT 360)
    set_tests_properties(amd_granite_scalar_core amd_granite_controls_core amd_granite_curve_core PROPERTIES TIMEOUT 240)
    # Whole-table write/fault cases retain every real 2 ms transport delay.
    # Windows/macOS timer granularity can exceed the old read-only budget.
    # This is only CTest's process deadline, not a product transaction timeout.
    set_tests_properties(amd_granite_shaper_core PROPERTIES TIMEOUT 600)
    set_tests_properties(amd_pbo_limits_core PROPERTIES TIMEOUT 240)
    set_tests_properties(amd_curve_all_core PROPERTIES TIMEOUT 240)
    set_tests_properties(amd_pbo_query_core PROPERTIES TIMEOUT 240)
    set_tests_properties(amd_power_adjustment_core PROPERTIES TIMEOUT 360)
    set_tests_properties(amd_oc_core PROPERTIES TIMEOUT 360)
    set_tests_properties(amd_oc_cores_core PROPERTIES TIMEOUT 360)
    # Optional CCD mapping issues 32 presence queries per capture. Tests retain
    # transport sleeps; coarse Windows/macOS timers need a larger suite budget.
    set_tests_properties(amd_pm_native_core PROPERTIES TIMEOUT 900)
    set_tests_properties(amd_granite_pm_core PROPERTIES TIMEOUT 300)
    # Keep every-byte JSON truncation coverage as the monitor fields grow.
    # Address/undefined-behavior sanitizers make this parser exercise slower.
    set_tests_properties(amd_pm_core PROPERTIES TIMEOUT 240)
    include("${CMAKE_CURRENT_SOURCE_DIR}/r8_core_tests.cmake" OPTIONAL)
    include("${CMAKE_CURRENT_SOURCE_DIR}/r9_core_tests.cmake" OPTIONAL)
endif()
