# SPDX-License-Identifier: GPL-2.0-only
# Shared qmake fragment for each standalone R9 GUI QtTest binary (D01..D13).
TEMPLATE = app
QT += widgets concurrent testlib
CONFIG += c++11 console testcase
QTPLUGIN.platforms = qxcb qoffscreen

QMAKE_CXXFLAGS += -Wall -Wextra -Werror

GUI_ROOT = $$clean_path($$PWD/../..)
INCLUDEPATH += $$GUI_ROOT $$GUI_ROOT/core

R9_BUILD_ROOT = $$clean_path($$OUT_PWD/../..)
R9_SUPPORT_LIB = $$R9_BUILD_ROOT/r9/support/libr9_test_support.a
DESTDIR = $$R9_BUILD_ROOT/bin
PRE_TARGETDEPS += $$R9_SUPPORT_LIB
LIBS += $$R9_SUPPORT_LIB
linux {
    LIBS += -ldl
}
