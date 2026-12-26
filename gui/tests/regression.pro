TEMPLATE = app
TARGET = gui-regression
include(../common.pri)
exists($$PWD/../r9_gui.pri): include($$PWD/../r9_gui.pri)
QT += testlib
CONFIG += console testcase
SOURCES += regression.cpp
