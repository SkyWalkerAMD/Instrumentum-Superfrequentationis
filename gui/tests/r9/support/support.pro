# SPDX-License-Identifier: GPL-2.0-only
# Shared static archive compiled once for all 13 standalone R9 GUI test suites.
# Reuses gui/common.pri (which includes r8_gui.pri and idempotent r9_gui.pri)
# so core, Linux platform/HAL, R8 widgets, and all 13 R9 widgets stay 1:1 in
# sync with gui/octool.pro and gui/tests/regression.pro without source duplication.
TEMPLATE = lib
TARGET = r9_test_support
CONFIG += staticlib c++11

GUI_ROOT = $$clean_path($$PWD/../../..)
include($$GUI_ROOT/common.pri)
exists($$GUI_ROOT/r9_gui.pri): include($$GUI_ROOT/r9_gui.pri)

# Exclude the 20 legacy pre-R8 UI panel widgets (already covered by regression.pro)
# so R9 suites build cleanly under strict -Wall -Wextra -Werror and run faster.
SOURCES -= \
    $$GUI_ROOT/registerpanel.cpp \
    $$GUI_ROOT/authorizationpanel.cpp \
    $$GUI_ROOT/pstates.cpp \
    $$GUI_ROOT/platformpanels.cpp \
    $$GUI_ROOT/umcpanel.cpp \
    $$GUI_ROOT/amdpmpanel.cpp \
    $$GUI_ROOT/intelocpanel.cpp \
    $$GUI_ROOT/intelvfpanel.cpp \
    $$GUI_ROOT/intelturbopanel.cpp \
    $$GUI_ROOT/inteluncorepanel.cpp \
    $$GUI_ROOT/intelenergypanel.cpp \
    $$GUI_ROOT/intelthermalpanel.cpp \
    $$GUI_ROOT/intellimitspanel.cpp \
    $$GUI_ROOT/intelavxpanel.cpp \
    $$GUI_ROOT/inteltvbpanel.cpp \
    $$GUI_ROOT/inteltvbtablepanel.cpp \
    $$GUI_ROOT/intelmemorypanel.cpp \
    $$GUI_ROOT/intelclockpanel.cpp \
    $$GUI_ROOT/intelbclkvoltagepanel.cpp \
    $$GUI_ROOT/inteliccmaxpanel.cpp

HEADERS -= \
    $$GUI_ROOT/registerpanel.h \
    $$GUI_ROOT/authorizationpanel.h \
    $$GUI_ROOT/pstates.h \
    $$GUI_ROOT/platformpanels.h \
    $$GUI_ROOT/umcpanel.h \
    $$GUI_ROOT/amdpmpanel.h \
    $$GUI_ROOT/intelocpanel.h \
    $$GUI_ROOT/intelvfpanel.h \
    $$GUI_ROOT/intelturbopanel.h \
    $$GUI_ROOT/inteluncorepanel.h \
    $$GUI_ROOT/intelenergypanel.h \
    $$GUI_ROOT/intelthermalpanel.h \
    $$GUI_ROOT/intellimitspanel.h \
    $$GUI_ROOT/intelavxpanel.h \
    $$GUI_ROOT/inteltvbpanel.h \
    $$GUI_ROOT/inteltvbtablepanel.h \
    $$GUI_ROOT/intelmemorypanel.h \
    $$GUI_ROOT/intelclockpanel.h \
    $$GUI_ROOT/intelbclkvoltagepanel.h \
    $$GUI_ROOT/inteliccmaxpanel.h

QMAKE_CFLAGS += -Wall -Wextra -Werror
QMAKE_CXXFLAGS += -Wall -Wextra -Werror
