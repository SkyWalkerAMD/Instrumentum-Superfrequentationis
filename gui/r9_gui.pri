# Modular R9 GUI, core, and Linux OS-device qmake registration (Wave 0 + Wave 3).
# Idempotent include guard prevents duplicate source entries across common.pri,
# octool.pro, and tests/regression.pro.
isEmpty(OCTOOL_R9_GUI_PRI_INCLUDED) {
    OCTOOL_R9_GUI_PRI_INCLUDED = 1

    SOURCES += \
        $$PWD/core/r9_live_transport.cpp \
        $$PWD/core/r9_parity_catalog.cpp

    HEADERS += \
        $$PWD/core/r9_live_transport.h \
        $$PWD/core/r9_parity_catalog.h \
        $$PWD/r9_common_ui.h

    linux {
        SOURCES += $$PWD/platform/linux_r9_devices.cpp
        HEADERS += $$PWD/platform/linux_r9_devices.h
        LIBS += -ldl
    }

    # Wave 3: All 13 R9 domain GUI widgets (D01..D13, 27 parity panels) + QMenuBar router.
    SOURCES += \
        $$PWD/r9_d01_live_panels_widget.cpp \
        $$PWD/r9_d02_os_panels_widget.cpp \
        $$PWD/r9_d03_rw_debug_widget.cpp \
        $$PWD/r9_d04_board_vrm_widget.cpp \
        $$PWD/r9_d05_board_eng_widget.cpp \
        $$PWD/r9_d06_amd_oc_widget.cpp \
        $$PWD/r9_d07_intel_ctl_widget.cpp \
        $$PWD/r9_d08_xoc_pm_widget.cpp \
        $$PWD/r9_d09_octvb_vf_widget.cpp \
        $$PWD/r9_d10_ddr5_mem_widget.cpp \
        $$PWD/r9_d11_ui_util_widget.cpp \
        $$PWD/r9_d12_db_bt_widget.cpp \
        $$PWD/r9_d13_i3c_widget.cpp \
        $$PWD/r9_mainwindow_menus.cpp

    HEADERS += \
        $$PWD/r9_d01_live_panels_widget.h \
        $$PWD/r9_d02_os_panels_widget.h \
        $$PWD/r9_d03_rw_debug_widget.h \
        $$PWD/r9_d04_board_vrm_widget.h \
        $$PWD/r9_d05_board_eng_widget.h \
        $$PWD/r9_d06_amd_oc_widget.h \
        $$PWD/r9_d07_intel_ctl_widget.h \
        $$PWD/r9_d08_xoc_pm_widget.h \
        $$PWD/r9_d09_octvb_vf_widget.h \
        $$PWD/r9_d10_ddr5_mem_widget.h \
        $$PWD/r9_d11_ui_util_widget.h \
        $$PWD/r9_d12_db_bt_widget.h \
        $$PWD/r9_d13_i3c_widget.h \
        $$PWD/r9_mainwindow_menus.h
}
