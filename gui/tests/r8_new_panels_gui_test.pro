TEMPLATE = app
TARGET = r8-new-panels-gui-test
QT += widgets testlib
CONFIG += c++11 console testcase
QTPLUGIN.platforms = qxcb qoffscreen
INCLUDEPATH += $$PWD/.. $$PWD/../core
QMAKE_CXXFLAGS += -Wall -Wextra -Werror

SOURCES += $$PWD/../core/r8_new_panels.cpp \
           $$PWD/../r8_new_panels_widget.cpp \
           $$PWD/r8_new_panels_gui_test.cpp
HEADERS += $$PWD/../core/r8_new_panels.h \
           $$PWD/../r8_new_panels_widget.h
