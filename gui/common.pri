QT += widgets concurrent
CONFIG += c++11
# Override the platform group: adding QTPLUGIN alone still auto-imports
# Wayland plugins built against EL8's newer Wayland protocol library.
# Desktop Wayland sessions use Xwayland; offscreen is for Qt regressions.
QTPLUGIN.platforms = qxcb qoffscreen
QMAKE_CFLAGS += -std=gnu11
SOURCES += $$PWD/access.cpp $$PWD/registerpanel.cpp
SOURCES += $$PWD/authorizationpanel.cpp $$PWD/core/helper_protocol.cpp
HEADERS += $$PWD/authorizationpanel.h $$PWD/core/helper_protocol.h
SOURCES += $$PWD/pstates.cpp
HEADERS += $$PWD/pstates.h
SOURCES += $$PWD/core/amd_pstates.cpp $$PWD/core/hardware.cpp
HEADERS += $$PWD/core/amd_pstates.h $$PWD/core/hardware.h $$PWD/core/r8_hw_transport.h
SOURCES += $$PWD/core/register_update.cpp $$PWD/core/intel_controls.cpp $$PWD/core/amd_smu.cpp $$PWD/core/spd.cpp
HEADERS += $$PWD/core/register_update.h $$PWD/core/intel_controls.h $$PWD/core/amd_smu.h $$PWD/core/spd.h
SOURCES += $$PWD/platformpanels.cpp
HEADERS += $$PWD/platformpanels.h
SOURCES += $$PWD/core/board_panel.cpp $$PWD/core/board_clock_generator.cpp $$PWD/core/board_w790.cpp \
           $$PWD/core/board_w890.cpp $$PWD/core/board_tr5.cpp $$PWD/core/tr5_loadline.cpp \
           $$PWD/core/tr5_first_apply.cpp $$PWD/core/tr5_first_enable.cpp $$PWD/core/tr5_full_refresh.cpp
HEADERS += $$PWD/core/board_panel.h $$PWD/core/board_panel_registry.h $$PWD/core/board_ec.h $$PWD/core/board_qt_number.h $$PWD/core/board_clock_generator.h \
           $$PWD/core/board_tr5.h $$PWD/core/tr5_loadline.h $$PWD/core/tr5_first_apply.h $$PWD/core/tr5_first_enable.h $$PWD/core/tr5_full_refresh.h
SOURCES += $$PWD/core/r4_w790_a.cpp $$PWD/core/r4_w790_b.cpp $$PWD/core/r4_w890_a.cpp $$PWD/core/r4_w890_b.cpp \
           $$PWD/core/r4_wrx90_a.cpp $$PWD/core/r4_wrx90_b.cpp $$PWD/core/r4_trx50_a.cpp $$PWD/core/r4_trx50_b.cpp
HEADERS += $$PWD/core/board_qt_integer.h $$PWD/core/r4_w790_a.h $$PWD/core/r4_w790_b.h $$PWD/core/r4_w890_a.h $$PWD/core/r4_w890_b.h \
           $$PWD/core/r4_wrx90_a.h $$PWD/core/r4_wrx90_b.h $$PWD/core/r4_trx50_a.h $$PWD/core/r4_trx50_b.h
SOURCES += $$PWD/core/r4_z790_a.cpp $$PWD/core/r4_z790_b.cpp $$PWD/core/r4_x870e_a.cpp $$PWD/core/r4_x870e_b.cpp
HEADERS += $$PWD/core/r4_z790_a.h $$PWD/core/r4_z790_b.h $$PWD/core/r4_x870e_a.h $$PWD/core/r4_x870e_b.h \
           $$PWD/core/amd_granite_guid_hob.h
SOURCES += $$PWD/core/r5_w790_a.cpp $$PWD/core/r5_w790_b.cpp $$PWD/core/r5_w890_a.cpp $$PWD/core/r5_w890_b.cpp \
           $$PWD/core/r5_wrx90_b.cpp $$PWD/core/r5_trx50_a.cpp $$PWD/core/r5_z790_a.cpp $$PWD/core/r5_z790_b.cpp \
           $$PWD/core/r5_x870e_a.cpp
HEADERS += $$PWD/core/r5_w790_a.h $$PWD/core/r5_w790_b.h $$PWD/core/r5_w890_a.h $$PWD/core/r5_w890_b.h \
           $$PWD/core/r5_wrx90_b.h $$PWD/core/r5_trx50_a.h $$PWD/core/r5_z790_a.h $$PWD/core/r5_z790_b.h \
           $$PWD/core/r5_x870e_a.h $$PWD/core/w790_vrm1528.h $$PWD/core/w790_vrm152c.h
SOURCES += $$PWD/core/r6_wrx90_a.cpp $$PWD/core/r6_wrx90_b.cpp $$PWD/core/r6_w790_a.cpp $$PWD/core/r6_w790_b.cpp \
           $$PWD/core/r6_w890_a.cpp $$PWD/core/r6_w890_b.cpp $$PWD/core/r6_trx50_a.cpp $$PWD/core/r6_trx50_b.cpp \
           $$PWD/core/r6_z790_a.cpp $$PWD/core/r6_z790_b.cpp $$PWD/core/r6_x870e_a.cpp $$PWD/core/r6_x870e_b.cpp
HEADERS += $$PWD/core/r6_wrx90_a.h $$PWD/core/r6_wrx90_b.h $$PWD/core/r6_w790_a.h $$PWD/core/r6_w790_b.h \
           $$PWD/core/r6_w890_a.h $$PWD/core/r6_w890_b.h $$PWD/core/r6_trx50_a.h $$PWD/core/r6_trx50_b.h \
           $$PWD/core/r6_z790_a.h $$PWD/core/r6_z790_b.h $$PWD/core/r6_x870e_a.h $$PWD/core/r6_x870e_b.h
SOURCES += $$PWD/core/r7_wrx90_a.cpp $$PWD/core/r7_wrx90_b.cpp $$PWD/core/r7_wrx90_c.cpp $$PWD/core/r7_wrx90_d.cpp \
           $$PWD/core/r7_w790_a.cpp $$PWD/core/r7_w790_b.cpp $$PWD/core/r7_w790_c.cpp $$PWD/core/r7_w790_d.cpp \
           $$PWD/core/r7_w890_a.cpp $$PWD/core/r7_w890_b.cpp $$PWD/core/r7_w890_c.cpp $$PWD/core/r7_w890_d.cpp \
           $$PWD/core/r7_trx50_a.cpp $$PWD/core/r7_trx50_b.cpp $$PWD/core/r7_trx50_c.cpp $$PWD/core/r7_trx50_d.cpp \
           $$PWD/core/r7_z790_a.cpp $$PWD/core/r7_z790_b.cpp $$PWD/core/r7_z790_c.cpp $$PWD/core/r7_z790_d.cpp \
           $$PWD/core/r7_x870e_a.cpp $$PWD/core/r7_x870e_b.cpp $$PWD/core/r7_x870e_c.cpp $$PWD/core/r7_x870e_d.cpp \
           $$PWD/core/r7_global_host.cpp $$PWD/core/r7_global_bus.cpp $$PWD/core/r7_global_route.cpp $$PWD/core/r7_global_profiles.cpp \
           $$PWD/core/r7_w790_platform.cpp
HEADERS += $$PWD/core/r7_wrx90_a.h $$PWD/core/r7_wrx90_b.h $$PWD/core/r7_wrx90_c.h $$PWD/core/r7_wrx90_d.h \
           $$PWD/core/r7_w790_a.h $$PWD/core/r7_w790_b.h $$PWD/core/r7_w790_c.h $$PWD/core/r7_w790_d.h \
           $$PWD/core/r7_w890_a.h $$PWD/core/r7_w890_b.h $$PWD/core/r7_w890_c.h $$PWD/core/r7_w890_d.h \
           $$PWD/core/r7_trx50_a.h $$PWD/core/r7_trx50_b.h $$PWD/core/r7_trx50_c.h $$PWD/core/r7_trx50_d.h \
           $$PWD/core/r7_z790_a.h $$PWD/core/r7_z790_b.h $$PWD/core/r7_z790_c.h $$PWD/core/r7_z790_d.h \
           $$PWD/core/r7_x870e_a.h $$PWD/core/r7_x870e_b.h $$PWD/core/r7_x870e_c.h $$PWD/core/r7_x870e_d.h \
           $$PWD/core/r7_global_host.h $$PWD/core/r7_global_bus.h $$PWD/core/r7_global_route.h $$PWD/core/r7_global_profiles.h \
           $$PWD/core/r7_w790_platform.h
SOURCES += $$PWD/core/amd_umc.cpp $$PWD/umcpanel.cpp
HEADERS += $$PWD/core/amd_umc.h $$PWD/umcpanel.h
SOURCES += $$PWD/core/umc_capture.cpp
HEADERS += $$PWD/core/umc_capture.h
SOURCES += $$PWD/core/amd_topology.cpp
HEADERS += $$PWD/core/amd_topology.h
SOURCES += $$PWD/core/amd_curve.cpp
HEADERS += $$PWD/core/amd_curve.h
SOURCES += $$PWD/core/amd_pbo.cpp
HEADERS += $$PWD/core/amd_pbo.h $$PWD/core/amd_rsmu.h
SOURCES += $$PWD/core/amd_pm.cpp $$PWD/amdpmpanel.cpp
SOURCES += $$PWD/core/amd_pm_native.cpp
SOURCES += $$PWD/core/amd_granite_mapping.cpp
HEADERS += $$PWD/core/amd_granite_mapping.h
SOURCES += $$PWD/core/amd_granite_core_status.cpp
HEADERS += $$PWD/core/amd_granite_core_status.h
HEADERS += $$PWD/core/amd_pm_native.h
HEADERS += $$PWD/core/amd_pm.h $$PWD/core/bounded_json.h $$PWD/amdpmpanel.h
SOURCES += $$PWD/core/intel_oc.cpp $$PWD/intelocpanel.cpp
HEADERS += $$PWD/core/intel_oc.h $$PWD/intelocpanel.h
SOURCES += $$PWD/intelvfpanel.cpp
HEADERS += $$PWD/intelvfpanel.h
SOURCES += $$PWD/core/intel_turbo.cpp $$PWD/intelturbopanel.cpp
HEADERS += $$PWD/core/intel_turbo.h $$PWD/intelturbopanel.h
SOURCES += $$PWD/core/intel_uncore.cpp $$PWD/inteluncorepanel.cpp
HEADERS += $$PWD/core/intel_uncore.h $$PWD/inteluncorepanel.h
SOURCES += $$PWD/core/intel_energy.cpp $$PWD/intelenergypanel.cpp
HEADERS += $$PWD/core/intel_energy.h $$PWD/intelenergypanel.h
SOURCES += $$PWD/intelthermalpanel.cpp $$PWD/core/intel_thermal.cpp
HEADERS += $$PWD/intelthermalpanel.h $$PWD/core/intel_thermal.h
SOURCES += $$PWD/intellimitspanel.cpp $$PWD/core/intel_limits.cpp
HEADERS += $$PWD/intellimitspanel.h $$PWD/core/intel_limits.h
SOURCES += $$PWD/intelavxpanel.cpp
HEADERS += $$PWD/intelavxpanel.h $$PWD/core/intel_avx.h
SOURCES += $$PWD/inteltvbpanel.cpp
HEADERS += $$PWD/core/intel_tvb.h $$PWD/inteltvbpanel.h
SOURCES += $$PWD/inteltvbtablepanel.cpp
HEADERS += $$PWD/inteltvbtablepanel.h
HEADERS += $$PWD/access.h $$PWD/registerpanel.h $$PWD/platform/hardware_factory.h
linux {
    SOURCES += $$PWD/platform/linux_hwio.cpp $$PWD/platform/linux_helper.cpp $$PWD/../port/hal/octool_hwio.c
    HEADERS += $$PWD/platform/linux_helper.h
    SOURCES += $$PWD/platform/linux_cpu.cpp
    SOURCES += $$PWD/platform/linux_inventory.cpp
    HEADERS += $$PWD/platform/linux_inventory.h
    SOURCES += $$PWD/platform/linux_inventory_native.cpp
    HEADERS += $$PWD/platform/linux_inventory_native.h
    SOURCES += $$PWD/platform/linux_amd_pm.cpp
    HEADERS += $$PWD/platform/linux_amd_pm.h
    HEADERS += $$PWD/platform/system_info.h $$PWD/platform/linux_cpu.h
    HEADERS += $$PWD/platform/linux_hwio.h $$PWD/../port/hal/octool_hwio.h
} else {
    error("The GUI requires an implemented OS backend. The portable core builds independently with CMake.")
}
SOURCES += $$PWD/core/intel_memory.cpp $$PWD/intelmemorypanel.cpp
HEADERS += $$PWD/core/intel_memory.h $$PWD/intelmemorypanel.h
SOURCES += $$PWD/core/intel_mchbar.cpp $$PWD/core/intel_clock.cpp $$PWD/intelclockpanel.cpp
HEADERS += $$PWD/core/intel_mchbar.h $$PWD/core/intel_clock.h $$PWD/intelclockpanel.h
INCLUDEPATH += $$PWD

SOURCES += $$PWD/intelbclkvoltagepanel.cpp
HEADERS += $$PWD/intelbclkvoltagepanel.h $$PWD/core/intel_bclk_voltage.h
SOURCES += $$PWD/inteliccmaxpanel.cpp
HEADERS += $$PWD/inteliccmaxpanel.h $$PWD/core/intel_iccmax.h
exists($$PWD/r8_gui.pri): include($$PWD/r8_gui.pri)
exists($$PWD/r9_gui.pri): include($$PWD/r9_gui.pri)
