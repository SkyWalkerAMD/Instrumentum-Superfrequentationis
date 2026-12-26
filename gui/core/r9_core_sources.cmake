# Modular R9 core source registration (Wave 0 Foundation).
# Every .cpp added here MUST be mirrored 1:1 in gui/r9_gui.pri.
target_sources(octool_core PRIVATE
    r9_live_transport.cpp
    r9_parity_catalog.cpp
)
