TEMPLATE = app
TARGET = r8-unported-panels-gui-test
QT += core gui widgets testlib
CONFIG += c++11 console testcase
QTPLUGIN.platforms = qxcb qoffscreen
QMAKE_CXXFLAGS += -Wall -Wextra -Werror
INCLUDEPATH += $$PWD/.. $$PWD/../core
HEADERS += \
    $$PWD/../core/board_panel.h \
    $$PWD/../core/board_panel_registry.h \
    $$PWD/../core/bounded_json.h \
    $$PWD/../core/hardware.h \
    $$PWD/../core/r8_hw_transport.h \
    $$PWD/../core/r8_unported_panels.h \
    $$PWD/../r8_unported_panels_widget.h
SOURCES += \
    $$PWD/../core/r8_unported_panels.cpp \
    $$PWD/../r8_unported_panels_widget.cpp \
    $$PWD/r8_unported_panels_gui_test.cpp
