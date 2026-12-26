# Modular R9 core CTest registration (Wave 0 Foundation).
foreach(r9_component
        r9_foundation)
    add_executable(${r9_component}_core_test ../tests/${r9_component}_core_test.cpp)
    target_link_libraries(${r9_component}_core_test PRIVATE octool_core)
    if(MSVC)
        target_compile_options(${r9_component}_core_test PRIVATE /W4 /WX
            "/FI${CMAKE_CURRENT_SOURCE_DIR}/../tests/test_assertions.h")
    else()
        target_compile_options(${r9_component}_core_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME ${r9_component}_core COMMAND ${r9_component}_core_test)
    set_tests_properties(${r9_component}_core PROPERTIES TIMEOUT 60)
endforeach()
