cmake_minimum_required(VERSION 3.20)
project(linuxrdp VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(FREERDP3_PREFIX "${CMAKE_SOURCE_DIR}/third_party/freerdp3-install")
if(EXISTS "${FREERDP3_PREFIX}/lib/pkgconfig")
    set(ENV{PKG_CONFIG_PATH} "${FREERDP3_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

pkg_check_modules(FREERDP_SERVER REQUIRED IMPORTED_TARGET freerdp-server3)
pkg_check_modules(FREERDP REQUIRED IMPORTED_TARGET freerdp3)
pkg_check_modules(WINPR REQUIRED IMPORTED_TARGET winpr3)
pkg_check_modules(X264 REQUIRED IMPORTED_TARGET x264)
pkg_check_modules(SWSCALE REQUIRED IMPORTED_TARGET libswscale)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11 xext xdamage xfixes xtst)

add_executable(linuxrdp
    src/main.cpp
    src/auth/pam_auth.cpp
    src/auth/two_factor.cpp
    src/control/ctl_server.cpp
    src/common/audit_log.cpp
    src/common/config.cpp
    src/session/session_launcher.cpp
    src/capture/x11_capture.cpp
    src/channels/clipboard.cpp
    src/channels/audio.cpp
    src/pipeline/activity_classifier.cpp
    src/encoder/h264_encoder.cpp
    src/rdp/rdp_server.cpp
)

target_include_directories(linuxrdp PRIVATE src)

target_link_libraries(linuxrdp PRIVATE
    Threads::Threads
    OpenSSL::Crypto
    ${CMAKE_DL_LIBS}
    PkgConfig::FREERDP_SERVER
    PkgConfig::FREERDP
    PkgConfig::WINPR
    PkgConfig::X264
    PkgConfig::SWSCALE
    PkgConfig::X11
)

set_target_properties(linuxrdp PROPERTIES
    BUILD_RPATH "${FREERDP3_PREFIX}/lib;/usr/local/lib/linuxrdp"
    INSTALL_RPATH "/usr/local/lib/linuxrdp;${FREERDP3_PREFIX}/lib"
)

target_compile_options(linuxrdp PRIVATE -Wall -Wextra -Wpedantic)
