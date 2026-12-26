TEMPLATE = app
TARGET = octool
include(common.pri)
exists($$PWD/r9_gui.pri): include($$PWD/r9_gui.pri)
OCTOOL_VERSION = $$cat($$PWD/../VERSION)
DEFINES += OCTOOL_VERSION=\\\"$$OCTOOL_VERSION\\\"
SOURCES += main.cpp
