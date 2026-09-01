# Copyright 2026 HAROGIC.
# SPDX-License-Identifier: GPL-3.0-or-later

include(GNUInstallDirs)
find_package(Threads REQUIRED)
find_package(H2API REQUIRED)

add_executable(htra_tx_worker htra_tx_worker.cc)

target_include_directories(
    htra_tx_worker
    PRIVATE
        ${H2API_INCLUDE_DIR}
)

target_link_libraries(
    htra_tx_worker
    PRIVATE
        ${H2API_LIBRARY}
        Threads::Threads
)

# The proprietary SDK and its bundled dependencies are loaded only by this
# helper process.  Do not load libh2api into the GNU Radio/Qt process.
set_target_properties(
    htra_tx_worker
    PROPERTIES
        BUILD_RPATH "${H2API_LIBRARY_DIR}"
        INSTALL_RPATH "${H2API_LIBRARY_DIR}"
)

install(
    TARGETS htra_tx_worker
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
