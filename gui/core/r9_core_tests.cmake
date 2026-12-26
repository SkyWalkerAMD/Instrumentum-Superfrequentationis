# Modular R9/R10 core CTest registration (Wave 0 Foundation + R10 Parser Fuzzers).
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

foreach(r10_fuzz_suite
        r10_parser_fuzz_a
        r10_parser_fuzz_b)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tests/${r10_fuzz_suite}_test.cpp")
        add_executable(${r10_fuzz_suite}_test ../tests/${r10_fuzz_suite}_test.cpp)
        target_link_libraries(${r10_fuzz_suite}_test PRIVATE octool_core)
        if(MSVC)
            target_compile_options(${r10_fuzz_suite}_test PRIVATE /W4 /WX
                "/FI${CMAKE_CURRENT_SOURCE_DIR}/../tests/test_assertions.h")
        else()
            target_compile_options(${r10_fuzz_suite}_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        endif()
        add_test(NAME ${r10_fuzz_suite}_test COMMAND ${r10_fuzz_suite}_test)
        set_tests_properties(${r10_fuzz_suite}_test PROPERTIES TIMEOUT 120)
    endif()
endforeach()
