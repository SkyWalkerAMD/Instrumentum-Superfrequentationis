# SPDX-License-Identifier: GPL-2.0-only
# Top-level qmake SUBDIRS project for all 13 standalone R9 GUI QtTest suites
# (r9_d01_gui_test .. r9_d13_gui_test). Compiles the shared R8/R9/core/platform
# static support archive once, then compiles and links all 13 test binaries
# in parallel under -Wall -Wextra -Werror.
#
# Recommended shadow-build invocation (run via port/ci/run-r9-gui-tests.sh):
#   mkdir -p build/r9-gui-tests && cd build/r9-gui-tests
#   qmake -r ../../gui/tests/r9_gui_tests.pro CONFIG+=release CONFIG-=debug
#   make -j$(nproc)
TEMPLATE = subdirs

SUBDIRS = \
    r9_test_support \
    r9_d01_gui_test \
    r9_d02_gui_test \
    r9_d03_gui_test \
    r9_d04_gui_test \
    r9_d05_gui_test \
    r9_d06_gui_test \
    r9_d07_gui_test \
    r9_d08_gui_test \
    r9_d09_gui_test \
    r9_d10_gui_test \
    r9_d11_gui_test \
    r9_d12_gui_test \
    r9_d13_gui_test

r9_test_support.subdir = r9/support

r9_d01_gui_test.subdir = r9/d01
r9_d01_gui_test.depends = r9_test_support

r9_d02_gui_test.subdir = r9/d02
r9_d02_gui_test.depends = r9_test_support

r9_d03_gui_test.subdir = r9/d03
r9_d03_gui_test.depends = r9_test_support

r9_d04_gui_test.subdir = r9/d04
r9_d04_gui_test.depends = r9_test_support

r9_d05_gui_test.subdir = r9/d05
r9_d05_gui_test.depends = r9_test_support

r9_d06_gui_test.subdir = r9/d06
r9_d06_gui_test.depends = r9_test_support

r9_d07_gui_test.subdir = r9/d07
r9_d07_gui_test.depends = r9_test_support

r9_d08_gui_test.subdir = r9/d08
r9_d08_gui_test.depends = r9_test_support

r9_d09_gui_test.subdir = r9/d09
r9_d09_gui_test.depends = r9_test_support

r9_d10_gui_test.subdir = r9/d10
r9_d10_gui_test.depends = r9_test_support

r9_d11_gui_test.subdir = r9/d11
r9_d11_gui_test.depends = r9_test_support

r9_d12_gui_test.subdir = r9/d12
r9_d12_gui_test.depends = r9_test_support

r9_d13_gui_test.subdir = r9/d13
r9_d13_gui_test.depends = r9_test_support
