# Modular R8 core CTest registration (Wave Integrator owned).
# Registers all 17 R8 slice tests plus the cross-registry integration test (18 total).
foreach(r8_component
        r8_route_actions
        r8_bus_vrm
        r8_new_panels
        r8_unported_panels
        r8_intel_gaps
        r8_amd_gaps
        r84_s01
        r84_s02a
        r84_s02b
        r84_s03
        r84_s04a
        r84_s04b
        r84_s05
        r84_s06
        r84_s07
        r84_s08_s09
        r84_s10
        r8_registry_integration)
    add_executable(${r8_component}_core_test ../tests/${r8_component}_core_test.cpp)
    target_link_libraries(${r8_component}_core_test PRIVATE octool_core)
    if(MSVC)
        target_compile_options(${r8_component}_core_test PRIVATE /W4 /WX
            "/FI${CMAKE_CURRENT_SOURCE_DIR}/../tests/test_assertions.h")
    else()
        target_compile_options(${r8_component}_core_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME ${r8_component}_core COMMAND ${r8_component}_core_test)
    set_tests_properties(${r8_component}_core PROPERTIES TIMEOUT 60)
endforeach()
