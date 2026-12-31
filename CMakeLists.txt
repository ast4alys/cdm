cmake_minimum_required(VERSION 3.20)
project(cdm LANGUAGES C)

include(GNUInstallDirs)

# Global settings.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DOWNLOADMGR_ENABLE_WARNINGS "Enable warnings for project targets" ON)
option(DOWNLOADMGR_REPRODUCIBLE_BUILD
       "Use path-stable compiler flags for reproducible binaries" OFF)
set(DOWNLOADMGR_SANITIZER "" CACHE STRING
    "Sanitizer to enable: address, undefined, or thread")
set_property(CACHE DOWNLOADMGR_SANITIZER PROPERTY STRINGS "" address undefined thread)

# Release builds map the checkout and build paths out of the objects. Combined
# with SOURCE_DATE_EPOCH this makes the compiled binaries byte-reproducible;
# package archives still depend on their packager's deterministic mode.
if(DOWNLOADMGR_REPRODUCIBLE_BUILD)
    if(MSVC AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
        add_compile_options(
            "/clang:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=."
            "/clang:-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=."
            "/clang:-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=.")
        add_link_options("/Brepro")
    elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        add_compile_options(
            "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=."
            "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=."
            "-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=.")
    endif()
    if(NOT DEFINED ENV{SOURCE_DATE_EPOCH})
        message(WARNING
            "DOWNLOADMGR_REPRODUCIBLE_BUILD is enabled without SOURCE_DATE_EPOCH; "
            "the generated build date will not be stable")
    endif()
endif()

function(downloadmgr_enable_warnings target)
    if(NOT DOWNLOADMGR_ENABLE_WARNINGS)
        return()
    endif()

    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

function(downloadmgr_enable_sanitizer target)
    if(DOWNLOADMGR_SANITIZER STREQUAL "")
        return()
    endif()

    if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        message(FATAL_ERROR
            "DOWNLOADMGR_SANITIZER requires GCC or Clang-compatible compilers")
    endif()

    if(DOWNLOADMGR_SANITIZER STREQUAL "address")
        set(flags -fsanitize=address -fno-omit-frame-pointer)
    elseif(DOWNLOADMGR_SANITIZER STREQUAL "undefined")
        set(flags -fsanitize=undefined -fno-omit-frame-pointer)
    elseif(DOWNLOADMGR_SANITIZER STREQUAL "thread")
        set(flags -fsanitize=thread -fno-omit-frame-pointer)
    else()
        message(FATAL_ERROR
            "Unknown DOWNLOADMGR_SANITIZER='${DOWNLOADMGR_SANITIZER}'")
    endif()

    target_compile_options(${target} PRIVATE ${flags})
    target_link_options(${target} PRIVATE ${flags})
endfunction()

include(CTest)

# Keep FetchContent output visible during configuration.
set(FETCHCONTENT_QUIET OFF)

include(FetchContent)

option(DOWNLOADMGR_FOUNDATION_ONLY "Build portable components and their tests" ${WIN32})
set(DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX "" CACHE STRING
    "Ed25519 public key (64 hex chars) used to verify update signatures")
find_package(Python3 COMPONENTS Interpreter REQUIRED)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT DOWNLOADMGR_FOUNDATION_ONLY)
    # Run before any install rule, including the Rust GUI install.
    install(CODE "
        if(NOT EXISTS \"$<TARGET_FILE:cdm>\")
            message(FATAL_ERROR \"Build cdm before installing it.\")
        endif()
    ")
    set(CDM_STOP_DAEMON_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/stop-installed-daemon.py")
    configure_file(cmake/StopInstalledDaemon.cmake.in
                   StopInstalledDaemon.cmake @ONLY)
    install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/StopInstalledDaemon.cmake")
endif()

# Vendor (third‑party) static library
add_library(cdm_vendor STATIC
    src/vendor/cJSON.c
    src/vendor/tomlc17.c
)
target_include_directories(cdm_vendor PUBLIC src/vendor)

include(cmake/ClientAssets.cmake)
if(WIN32 OR NOT DOWNLOADMGR_FOUNDATION_ONLY)
    include(cmake/MediaMuxer.cmake)
endif()

# Windows shares the foundation dependencies and fixtures with its lifecycle build.
if(WIN32 OR DOWNLOADMGR_FOUNDATION_ONLY)
    include(cmake/Foundation.cmake)
    return()
endif()

# System dependencies (pkg-config)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBNOTIFY REQUIRED IMPORTED_TARGET libnotify)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pkg_check_modules(LOGIND_GIO REQUIRED IMPORTED_TARGET gio-2.0)
    pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
endif()
pkg_check_modules(LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0>=2.9)
option(DOWNLOADMGR_ENABLE_TRAY "Build the Linux tray backend when available" ON)
if(DOWNLOADMGR_ENABLE_TRAY AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pkg_check_modules(TRAY_GIO QUIET IMPORTED_TARGET gio-2.0)
    pkg_check_modules(TRAY_MENU QUIET IMPORTED_TARGET dbusmenu-glib-0.4)
endif()

if(BUILD_TESTING)
    pkg_check_modules(CRITERION REQUIRED IMPORTED_TARGET criterion)
endif()

# Prefer the system libcurl; use the pinned source fallback when disabled.
option(DOWNLOADMGR_USE_SYSTEM_CURL
       "Use the system libcurl instead of fetching and building curl" ON)

if(DOWNLOADMGR_USE_SYSTEM_CURL)
    find_package(CURL 7.60 REQUIRED)
    message(STATUS "Using system curl: ${CURL_VERSION_STRING}")
    message(STATUS "  include: ${CURL_INCLUDE_DIRS}")
    message(STATUS "  library: ${CURL_LIBRARIES}")

    add_library(cdm_curl INTERFACE)
    target_include_directories(cdm_curl INTERFACE ${CURL_INCLUDE_DIRS})
    target_link_libraries(cdm_curl INTERFACE ${CURL_LIBRARIES})
    # System curl is shared on Linux.
    target_compile_definitions(cdm_curl INTERFACE CURL_STATICLIB=0)
else()
    message(STATUS "Fetching curl from source (DOWNLOADMGR_USE_SYSTEM_CURL=OFF)")

    set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
    set(CURL_DISABLE_RTMP ON CACHE BOOL "" FORCE)
    set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        curl
        GIT_REPOSITORY https://github.com/curl/curl.git
        GIT_TAG curl-8_21_0
    )
    # Keep curl's install rules out of the package.
    FetchContent_GetProperties(curl)
    if(NOT curl_POPULATED)
        FetchContent_Populate(curl)
        add_subdirectory(${curl_SOURCE_DIR} ${curl_BINARY_DIR} EXCLUDE_FROM_ALL)
    endif()

    add_library(cdm_curl INTERFACE)
    target_link_libraries(cdm_curl INTERFACE libcurl)
    target_compile_definitions(cdm_curl INTERFACE CURL_STATICLIB=1)
endif()

# SQLite3 – system library (required)
find_package(SQLite3 3.24 REQUIRED)
message(STATUS "Using system sqlite3: ${SQLite3_VERSION}")
message(STATUS "  include: ${SQLite3_INCLUDE_DIRS}")
message(STATUS "  library: ${SQLite3_LIBRARIES}")

add_library(cdm_sqlite INTERFACE)
target_include_directories(cdm_sqlite INTERFACE ${SQLite3_INCLUDE_DIRS})
target_link_libraries(cdm_sqlite INTERFACE ${SQLite3_LIBRARIES})

# Project source groups
set(PLATFORM_SOURCES
    src/platform/sleep_inhibitor.c
    src/platform/bandwidth.c
    src/platform/curl_client.c
    src/platform/curl_stream.c
    src/platform/daemon_autostart.c
    src/platform/diskspace.c
    src/platform/file_io.c
    src/platform/install_source.c
    src/platform/ipc_framing.c
    src/platform/ipc_socket.c
    src/platform/log_sink.c
    src/platform/open_path.c
    src/platform/paths.c
    src/platform/secrets.c
    src/platform/sha256.c
    src/platform/spawn.c
    src/platform/thread.c
    src/platform/tray.c
)

# The update primitives have one implementation per OS. POSIX hosts share the
# versioned-directory + symlink adapter; macOS adds app-bundle swapping and
# Windows uses Win32 rename/symlink primitives.
if(WIN32)
    list(APPEND PLATFORM_SOURCES src/platform/ipc_transport_windows.c
         src/platform/update_windows.c)
else()
    list(APPEND PLATFORM_SOURCES src/platform/ipc_transport_unix.c
         src/platform/update_posix.c)
    if(APPLE)
        list(APPEND PLATFORM_SOURCES src/platform/update_macos.c)
    endif()
endif()

set(UTILS_SOURCES
    src/utils/config.c
    src/utils/config_toml.c
    src/utils/format.c
    src/utils/i18n.c
    src/utils/log.c
    src/utils/notify.c
    src/utils/path.c
    src/utils/redact.c
    src/utils/url.c
)

set(ENGINE_SOURCES
    src/engine/dash.c
    src/engine/engine_runner.c
    src/engine/http_download.c
    src/engine/http_fairness.c
    src/engine/hls.c
    src/engine/youtube_sabr.c
    src/engine/youtube_download.c
    src/engine/youtube_transfer.c
    src/engine/segmenter.c
    src/engine/worker_pool.c
    src/engine/finalize.c
)

set(CORE_SOURCES
    src/core/queue_manager.c
    src/core/scheduler.c
)

set(PERSISTENCE_SOURCES
    src/persistence/db.c
    src/persistence/export.c
)

set(UPDATE_SOURCES
    src/update/version.c
    src/update/manifest.c
    src/update/checker.c
    src/update/policy.c
    src/update/state.c
    src/update/apply.c
    src/update/signature.c
    src/update/service.c
    src/update/helper.c
)

# Core library – shared code (no main)
add_library(downloadmgr_core STATIC
    ${PLATFORM_SOURCES}
    ${UTILS_SOURCES}
    ${ENGINE_SOURCES}
    ${CORE_SOURCES}
    ${PERSISTENCE_SOURCES}
    ${UPDATE_SOURCES}
)
target_sources(downloadmgr_core PRIVATE src/engine/media_remux.c)
target_link_libraries(downloadmgr_core PRIVATE cdm_native_muxer)
downloadmgr_enable_warnings(downloadmgr_core)
downloadmgr_enable_sanitizer(downloadmgr_core)

# Optional Ed25519 public key (64 hex characters) for signed update manifests.
# Release builds set this so `cdm update download` can verify asset signatures.
if(DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX)
    target_compile_definitions(downloadmgr_core PRIVATE
        CDM_UPDATE_PUBLIC_KEY_HEX="${DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX}")
endif()
if(BUILD_TESTING)
    # Deterministic failure points for the apply/rollback crash tests.
    target_compile_definitions(downloadmgr_core PRIVATE
        CDM_ENABLE_TEST_FAILPOINTS=1)
endif()

target_include_directories(downloadmgr_core PRIVATE src)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
target_link_libraries(downloadmgr_core PUBLIC PkgConfig::LIBXML2)
if(UNIX)
    target_link_libraries(downloadmgr_core PUBLIC m)
endif()
target_link_libraries(downloadmgr_core PUBLIC
    OpenSSL::Crypto
    cdm_vendor
    cdm_curl
    cdm_sqlite
    PkgConfig::LIBNOTIFY
)
if(DOWNLOADMGR_ENABLE_TRAY AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND TRAY_GIO_FOUND AND TRAY_MENU_FOUND)
    target_compile_definitions(downloadmgr_core PRIVATE CDM_HAVE_TRAY=1)
    target_link_libraries(downloadmgr_core PUBLIC
        PkgConfig::TRAY_GIO PkgConfig::TRAY_MENU)
endif()

if(TARGET PkgConfig::LOGIND_GIO)
    target_link_libraries(downloadmgr_core PUBLIC PkgConfig::LOGIND_GIO)
endif()

if(LIBSECRET_FOUND)
    target_compile_definitions(downloadmgr_core PRIVATE CDM_HAVE_LIBSECRET=1)
    target_link_libraries(downloadmgr_core PUBLIC PkgConfig::LIBSECRET)
endif()

if(APPLE)
    find_library(SECURITY_FRAMEWORK Security REQUIRED)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(downloadmgr_core PUBLIC
        "${SECURITY_FRAMEWORK}" "${COREFOUNDATION_FRAMEWORK}")
endif()

if(WIN32)
    target_link_libraries(downloadmgr_core PUBLIC
        ws2_32 comdlg32 ole32 uuid shell32 advapi32 bcrypt)
elseif(UNIX)
    target_link_libraries(downloadmgr_core PUBLIC pthread)
endif()

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
# The update service reads the generated product version, so the core library
# needs the generated include directory in addition to the cdm executable.
target_include_directories(downloadmgr_core PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
# Main executable for the CLI, daemon, and desktop launcher.
add_executable(cdm
    src/main.c
    src/cli/cli.c
    src/native_host/browser_install.c
    src/daemon/daemon.c
)
downloadmgr_enable_warnings(cdm)
downloadmgr_enable_sanitizer(cdm)

target_include_directories(cdm PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    src
    src/vendor
)

target_link_libraries(cdm PRIVATE downloadmgr_core)

# Browser native host executable
add_executable(cdm_native_host
    src/native_host/main_host.c
)
downloadmgr_enable_warnings(cdm_native_host)
downloadmgr_enable_sanitizer(cdm_native_host)
target_include_directories(cdm_native_host PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated")

target_link_libraries(cdm_native_host PRIVATE downloadmgr_core)

if(BUILD_TESTING)
    add_subdirectory(tests)
    cdm_add_muxer_test()
    add_executable(test_hls tests/test_hls.c)
    add_executable(test_dash tests/test_dash.c)
    # Reproducible builds remap __FILE__, so fixture paths need a separate source.
    foreach(target IN ITEMS test_dash test_hls)
        target_compile_definitions(${target} PRIVATE
            CDM_TEST_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/fixtures")
    endforeach()
    downloadmgr_enable_warnings(test_dash)
    downloadmgr_enable_sanitizer(test_dash)
    target_link_libraries(test_dash PRIVATE downloadmgr_core PkgConfig::CRITERION)
    add_test(NAME test_dash COMMAND test_dash)
    downloadmgr_enable_warnings(test_hls)
    downloadmgr_enable_sanitizer(test_hls)
    target_link_libraries(test_hls PRIVATE downloadmgr_core PkgConfig::CRITERION)
    add_test(NAME test_hls COMMAND test_hls)
    find_package(Python3 COMPONENTS Interpreter)
    if(UNIX AND NOT WIN32 AND Python3_Interpreter_FOUND)
        add_executable(stream_fetch_driver tests/stream_fetch_driver.c
                       src/platform/curl_stream.c)
        target_compile_definitions(stream_fetch_driver PRIVATE CDM_STREAM_FETCH_FIXTURE=1)
        downloadmgr_enable_warnings(stream_fetch_driver)
        downloadmgr_enable_sanitizer(stream_fetch_driver)
        target_link_libraries(stream_fetch_driver PRIVATE downloadmgr_core)
        add_test(NAME test_stream_fetch COMMAND ${Python3_EXECUTABLE} -B
                 ${CMAKE_SOURCE_DIR}/tests/test_stream_fetch.py
                 $<TARGET_FILE:stream_fetch_driver>)
        set_tests_properties(test_stream_fetch PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(hls_download_driver tests/hls_download_driver.c tests/worker_pool_fixture.c)
        downloadmgr_enable_warnings(hls_download_driver)
        downloadmgr_enable_sanitizer(hls_download_driver)
        target_link_libraries(hls_download_driver PRIVATE downloadmgr_core)
        add_test(NAME test_dash_download COMMAND ${Python3_EXECUTABLE} -B
                 ${CMAKE_SOURCE_DIR}/tests/test_dash_download.py
                 $<TARGET_FILE:hls_download_driver>)
        add_test(NAME test_hls_download COMMAND ${Python3_EXECUTABLE} -B
                 ${CMAKE_SOURCE_DIR}/tests/test_hls_download.py
                 $<TARGET_FILE:hls_download_driver>)
        add_test(NAME test_hls_transport_retry COMMAND ${Python3_EXECUTABLE} -B
                 ${CMAKE_SOURCE_DIR}/tests/test_hls_download.py
                 $<TARGET_FILE:hls_download_driver> retry)
    endif()
endif()

install(TARGETS cdm cdm_native_host
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES ${_browser_bundles}
        DESTINATION "${CMAKE_INSTALL_DATADIR}/cdm/browser")
install(DIRECTORY resources/native-messaging/
        DESTINATION "${CMAKE_INSTALL_DATADIR}/cdm/browser/manifests")
install(FILES docs/browser-integration.md
        DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/cdm")
install(FILES docs/daemon-autostart.md
        DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/cdm")
install(FILES resources/cdm.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
)
install(FILES resources/cdm.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
    RENAME cdm.svg
)
set(CDM_INSTALL_EXECUTABLE "${CMAKE_INSTALL_FULL_BINDIR}/cdm")
configure_file(resources/autostart/cdm-daemon.desktop.in
    "${CMAKE_CURRENT_BINARY_DIR}/cdm-daemon.desktop" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/cdm-daemon.desktop"
    DESTINATION /etc/xdg/autostart)

# CPack – DEB + RPM
set(CPACK_PACKAGE_NAME "cdm")
set(CPACK_PACKAGE_VENDOR "Core Download Manager")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Core Download Manager")
set(CPACK_PACKAGE_DESCRIPTION
    "Core Download Manager (cdm) is a segmented download manager with a Rust/GPUI desktop client, a CLI, a resident daemon, and optional Chromium/Firefox browser integration.")
set(CPACK_PACKAGE_CONTACT "Core Download Manager maintainers")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/ast4alys/cdm")

# Version service: scripts/version.py is the only reader of .release.toml.
# It generates the C header used by `cdm --version` and `cdm doctor`.
set(CDM_VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/.release.toml"
    "${CDM_VERSION_SCRIPT}")

execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CDM_VERSION_SCRIPT}" show
    OUTPUT_VARIABLE _release_output
    RESULT_VARIABLE _release_status
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT _release_status EQUAL 0)
    message(FATAL_ERROR "scripts/version.py failed to resolve .release.toml")
endif()

string(REPLACE "\n" ";" _release_lines "${_release_output}")
foreach(_line IN LISTS _release_lines)
    if(_line MATCHES "^([a-z_]+)=(.*)$")
        set(_release_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()

if(NOT DEFINED _release_product OR NOT DEFINED _release_package)
    message(FATAL_ERROR "scripts/version.py returned incomplete version data")
endif()

set(DOWNLOADMGR_VERSION "${_release_product}")

set(CDM_VERSION_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/cdm_version.h")
add_custom_command(
    OUTPUT "${CDM_VERSION_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CDM_VERSION_SCRIPT}"
            emit-c "${CDM_VERSION_HEADER}"
    DEPENDS "${CDM_VERSION_SCRIPT}" "${CMAKE_CURRENT_SOURCE_DIR}/.release.toml"
    VERBATIM
)
target_sources(cdm PRIVATE "${CDM_VERSION_HEADER}")
# The update service and IPC status handlers are part of downloadmgr_core.
target_sources(downloadmgr_core PRIVATE "${CDM_VERSION_HEADER}")

# Split base version into MAJOR/MINOR/PATCH for CPack (some generators need them).
string(REPLACE "." ";" _ver_parts "${_release_version}")
list(LENGTH _ver_parts _ver_count)
if(_ver_count EQUAL 3)
    list(GET _ver_parts 0 CPACK_PACKAGE_VERSION_MAJOR)
    list(GET _ver_parts 1 CPACK_PACKAGE_VERSION_MINOR)
    list(GET _ver_parts 2 CPACK_PACKAGE_VERSION_PATCH)
else()
    set(CPACK_PACKAGE_VERSION_MAJOR "${_release_version}")
endif()

set(CPACK_PACKAGE_VERSION "${_release_package}")

# Product versions already use "-"; keep the CPack file name shell-friendly.
set(CPACK_PACKAGE_FILE_NAME
    "${CPACK_PACKAGE_NAME}-${_release_product}-Linux")

message(STATUS "Release channel: ${_release_channel}")
message(STATUS "Release version: ${DOWNLOADMGR_VERSION}")
message(STATUS "Package version: ${CPACK_PACKAGE_VERSION}")
message(STATUS "Extension version: ${_release_extension}")
message(STATUS "Package file name: ${CPACK_PACKAGE_FILE_NAME}")

# Generators are selectable via -DCPACK_GENERATOR=DEB / RPM
set(CPACK_GENERATOR "DEB;RPM")
set(CPACK_SET_DESTDIR ON)
set(CPACK_PACKAGE_RELOCATABLE OFF)

# Debian.
# libcurl4t64 on Ubuntu 24.04+; libcurl4 on older. SHLIBDEPS picks the right
# one automatically.
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libnotify4, libglib2.0-0 | libglib2.0-0t64")
if(DOWNLOADMGR_BUILD_RUST_GUI)
    string(APPEND CPACK_DEBIAN_PACKAGE_DEPENDS ", libglib2.0-bin")
endif()
set(CPACK_DEBIAN_PACKAGE_SECTION "net")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)

# Map CMake's processor name onto Debian's architecture names instead of
# hard-coding amd64, so arm64 and 32-bit package builds are labelled correctly.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "arm64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(armv7l|armv6l|armhf)$")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "armhf")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i[3-6]86|x86)$")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "i386")
else()
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "${CMAKE_SYSTEM_PROCESSOR}")
endif()
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/ast4alys/cdm")
set(CPACK_DEBIAN_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/deb/conffiles"
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/deb/postinst")

# RPM.
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_GROUP "Applications/Internet")
set(CPACK_RPM_PACKAGE_REQUIRES "libnotify, glib2")
set(CPACK_RPM_PACKAGE_RELEASE 1)
set(CPACK_RPM_PACKAGE_AUTOREQ ON)
set(CPACK_RPM_PACKAGE_SUMMARY "Core Download Manager")
set(CPACK_RPM_POST_INSTALL_SCRIPT_FILE
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/rpm/postinstall.sh")
set(CPACK_RPM_USER_FILELIST
    "%config(noreplace) /etc/xdg/autostart/cdm-daemon.desktop")

include(CPack)
