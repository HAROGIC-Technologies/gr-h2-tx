# Find the HAROGIC H2 SDK installed under /opt/h2api.
#
# Result variables:
#   H2API_FOUND
#   H2API_INCLUDE_DIR
#   H2API_LIBRARY
#   H2API_LIBRARY_DIR
#   H2API_ARCH

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    set(H2API_ARCH "x86_64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(H2API_ARCH "aarch64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(armv7|armv7l)$")
    set(H2API_ARCH "armv7")
else()
    set(H2API_ARCH "")
endif()

find_path(
    H2API_INCLUDE_DIR
    NAMES h2_api.h
    PATHS /opt/h2api/inc
    NO_DEFAULT_PATH
)

if(H2API_ARCH)
    set(H2API_LIBRARY_DIR "/opt/h2api/lib/${H2API_ARCH}")
    find_library(
        H2API_LIBRARY
        NAMES h2api
        PATHS "${H2API_LIBRARY_DIR}"
        NO_DEFAULT_PATH
    )
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(
    H2API
    REQUIRED_VARS H2API_INCLUDE_DIR H2API_LIBRARY H2API_LIBRARY_DIR H2API_ARCH
)

mark_as_advanced(H2API_INCLUDE_DIR H2API_LIBRARY H2API_LIBRARY_DIR H2API_ARCH)
