TEMPLATE = lib
CONFIG += plugin c++11
QT += widgets testlib
TARGET = sixqa
SOURCES += driver.cpp
isEmpty(DESTDIR): DESTDIR = $$OUT_PWD/plugins/styles
