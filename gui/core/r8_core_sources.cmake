# Modular R8 core source registration (Wave Integrator owned).
# Every .cpp added via target_sources(octool_core PRIVATE ...) MUST be mirrored
# 1:1 in gui/r8_gui.pri to preserve CMake/qmake zero-drift parity.
target_sources(octool_core PRIVATE
    r8_route_actions.cpp
    r8_bus_vrm.cpp
    r8_new_panels.cpp
    r8_unported_panels.cpp
    r8_intel_gaps.cpp
    r8_amd_gaps.cpp
    r84_s01_rw_debug.cpp
    r84_s02a_board_vrm.cpp
    r84_s02b_board_eng.cpp
    r84_s03_amd_oc.cpp
    r84_s04a_intel_ctl.cpp
    r84_s04b_xoc_pm_tools.cpp
    r84_s05_octvb_vf.cpp
    r84_s06_ddr5_mem.cpp
    r84_s07_ui_util.cpp
    r84_s08_s09_db_bt.cpp
    r84_s10_i3c.cpp
)
