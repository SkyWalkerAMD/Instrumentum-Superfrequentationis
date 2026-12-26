# Modular R8 GUI and core qmake registration (Wave Integrator owned).
# Mirrors every core .cpp in gui/core/r8_core_sources.cmake 1:1,
# plus standalone R8 Qt5 widgets and mount helper.
SOURCES += \
    $$PWD/core/r8_route_actions.cpp \
    $$PWD/core/r8_bus_vrm.cpp \
    $$PWD/core/r8_new_panels.cpp \
    $$PWD/core/r8_unported_panels.cpp \
    $$PWD/core/r8_intel_gaps.cpp \
    $$PWD/core/r8_amd_gaps.cpp \
    $$PWD/core/r84_s01_rw_debug.cpp \
    $$PWD/core/r84_s02a_board_vrm.cpp \
    $$PWD/core/r84_s02b_board_eng.cpp \
    $$PWD/core/r84_s03_amd_oc.cpp \
    $$PWD/core/r84_s04a_intel_ctl.cpp \
    $$PWD/core/r84_s04b_xoc_pm_tools.cpp \
    $$PWD/core/r84_s05_octvb_vf.cpp \
    $$PWD/core/r84_s06_ddr5_mem.cpp \
    $$PWD/core/r84_s07_ui_util.cpp \
    $$PWD/core/r84_s08_s09_db_bt.cpp \
    $$PWD/core/r84_s10_i3c.cpp

HEADERS += \
    $$PWD/core/r8_route_actions.h \
    $$PWD/core/r8_bus_vrm.h \
    $$PWD/core/r8_new_panels.h \
    $$PWD/core/r8_unported_panels.h \
    $$PWD/core/r8_intel_gaps.h \
    $$PWD/core/r8_amd_gaps.h \
    $$PWD/core/r84_s01_rw_debug.h \
    $$PWD/core/r84_s02a_board_vrm.h \
    $$PWD/core/r84_s02b_board_eng.h \
    $$PWD/core/r84_s03_amd_oc.h \
    $$PWD/core/r84_s04a_intel_ctl.h \
    $$PWD/core/r84_s04b_xoc_pm_tools.h \
    $$PWD/core/r84_s05_octvb_vf.h \
    $$PWD/core/r84_s06_ddr5_mem.h \
    $$PWD/core/r84_s07_ui_util.h \
    $$PWD/core/r84_s08_s09_db_bt.h \
    $$PWD/core/r84_s10_i3c.h

SOURCES += \
    $$PWD/r8_new_panels_widget.cpp \
    $$PWD/r8_unported_panels_widget.cpp \
    $$PWD/r8_panels_mount.cpp

HEADERS += \
    $$PWD/r8_new_panels_widget.h \
    $$PWD/r8_unported_panels_widget.h \
    $$PWD/r8_panels_mount.h
