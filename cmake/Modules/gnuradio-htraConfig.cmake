find_package(PkgConfig)

PKG_CHECK_MODULES(PC_GR_HTRA gnuradio-htra)

FIND_PATH(
    GR_HTRA_INCLUDE_DIRS
    NAMES gnuradio/htra/api.h
    HINTS $ENV{HTRA_DIR}/include
        ${PC_HTRA_INCLUDEDIR}
    PATHS ${CMAKE_INSTALL_PREFIX}/include
          /usr/local/include
          /usr/include
)

FIND_LIBRARY(
    GR_HTRA_LIBRARIES
    NAMES gnuradio-htra
    HINTS $ENV{HTRA_DIR}/lib
        ${PC_HTRA_LIBDIR}
    PATHS ${CMAKE_INSTALL_PREFIX}/lib
          ${CMAKE_INSTALL_PREFIX}/lib64
          /usr/local/lib
          /usr/local/lib64
          /usr/lib
          /usr/lib64
          )

include("${CMAKE_CURRENT_LIST_DIR}/gnuradio-htraTarget.cmake")

INCLUDE(FindPackageHandleStandardArgs)
FIND_PACKAGE_HANDLE_STANDARD_ARGS(GR_HTRA DEFAULT_MSG GR_HTRA_LIBRARIES GR_HTRA_INCLUDE_DIRS)
MARK_AS_ADVANCED(GR_HTRA_LIBRARIES GR_HTRA_INCLUDE_DIRS)
