# Modular R9 CLI and Linux OS-device CMake registration (Wave 0 + Wave 3).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(octool_linux PRIVATE
        ../gui/platform/linux_r9_devices.cpp
    )
    target_link_libraries(octool_linux PUBLIC ${CMAKE_DL_LIBS})
endif()

target_include_directories(octool_commands PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_sources(octool_commands PRIVATE
    r9_cli_common.cpp
    r9_d01_cmd.cpp
    r9_d02_cmd.cpp
    r9_d03_cmd.cpp
    r9_d04_cmd.cpp
    r9_d05_cmd.cpp
    r9_d06_cmd.cpp
    r9_d07_cmd.cpp
    r9_d08_cmd.cpp
    r9_d09_cmd.cpp
    r9_d10_cmd.cpp
    r9_d11_cmd.cpp
    r9_d12_cmd.cpp
    r9_d13_cmd.cpp
)
