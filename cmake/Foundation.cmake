# These targets also build on Linux for local testing of the foundation lane.
find_package(CURL 7.60 REQUIRED)
find_package(SQLite3 3.24 REQUIRED)
find_package(LibXml2 2.9 REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

if(TARGET SQLite3::SQLite3)
    set(sqlite_target SQLite3::SQLite3)
else()
    set(sqlite_target SQLite::SQLite3)
endif()

if(WIN32)
    target_compile_definitions(cdm_vendor PUBLIC CJSON_HIDE_SYMBOLS)
endif()
add_library(cdm_segmenter STATIC src/engine/segmenter.c)
target_include_directories(cdm_segmenter PUBLIC src/engine)
downloadmgr_enable_warnings(cdm_segmenter)

if(WIN32)
    set(_foundation_version_header "${CMAKE_CURRENT_BINARY_DIR}/generated/cdm_version.h")
    add_custom_command(
        OUTPUT "${_foundation_version_header}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/version.py"
                emit-c "${_foundation_version_header}"
        DEPENDS scripts/version.py .release.toml
        VERBATIM)
    # Link the dispatcher and its runtime services into both the daemon and
    # the isolated IPC test. The test never launches the production daemon.
    add_library(cdm_windows_runtime STATIC
        src/core/queue_manager.c
        src/core/scheduler.c
        src/engine/engine_runner.c
        src/engine/finalize.c
        src/engine/worker_pool.c
        src/persistence/db.c
        src/persistence/export.c
        src/platform/bandwidth.c
        src/platform/curl_client.c
        src/platform/diskspace.c
        src/platform/download_file_windows.c
        src/platform/file_io.c
        src/platform/install_source.c
        src/platform/ipc_framing.c
        src/platform/ipc_socket.c
        src/platform/ipc_transport_windows.c
        src/platform/log_sink.c
        src/platform/paths.c
        src/platform/secrets.c
        src/platform/sha256.c
        src/platform/spawn.c
        src/platform/thread.c
        src/platform/tray.c
        src/update/version.c
        src/utils/config.c
        src/utils/config_toml.c
        src/utils/format.c
        src/utils/i18n.c
        src/utils/log.c
        src/utils/notify.c
        src/utils/path.c
        src/utils/redact.c
        src/utils/url.c
        "${_foundation_version_header}")
    target_include_directories(cdm_windows_runtime PUBLIC src/platform
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_link_libraries(cdm_windows_runtime PRIVATE cdm_vendor cdm_segmenter CURL::libcurl
        ${sqlite_target} LibXml2::LibXml2 OpenSSL::Crypto advapi32 bcrypt ntdll shell32)
    downloadmgr_enable_warnings(cdm_windows_runtime)
    downloadmgr_enable_sanitizer(cdm_windows_runtime)
    target_compile_definitions(cdm_windows_runtime PRIVATE
        CDM_WINDOWS_LIFECYCLE _CRT_SECURE_NO_WARNINGS)
    if(BUILD_TESTING)
        target_compile_definitions(cdm_windows_runtime PRIVATE CDM_ENABLE_TEST_FAILPOINTS=1)
    endif()

    add_library(cdm_windows_lifecycle_compile OBJECT
        src/main.c
        src/cli/cli.c
        src/daemon/daemon.c
        "${_foundation_version_header}")
    target_include_directories(cdm_windows_lifecycle_compile PRIVATE
        src "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_link_libraries(cdm_windows_lifecycle_compile PRIVATE CURL::libcurl)
    target_compile_definitions(cdm_windows_lifecycle_compile PRIVATE _CRT_SECURE_NO_WARNINGS)
    downloadmgr_enable_warnings(cdm_windows_lifecycle_compile)

    if(NOT DOWNLOADMGR_FOUNDATION_ONLY)
        add_executable(cdm
            $<TARGET_OBJECTS:cdm_windows_lifecycle_compile>
            src/platform/daemon_autostart.c)
        target_compile_definitions(cdm PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_definitions(cdm_windows_lifecycle_compile PRIVATE CDM_WINDOWS_LIFECYCLE)
        target_link_libraries(cdm PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(cdm)
        downloadmgr_enable_sanitizer(cdm)
    endif()
endif()

if(BUILD_TESTING)
    add_executable(test_foundation tests/test_foundation.c)
    downloadmgr_enable_warnings(test_foundation)
    target_link_libraries(test_foundation PRIVATE cdm_segmenter cdm_vendor
        CURL::libcurl ${sqlite_target} LibXml2::LibXml2 OpenSSL::Crypto)
    add_test(NAME test_foundation COMMAND test_foundation)
    if(WIN32)
        add_executable(test_diskspace
            tests/test_diskspace.c src/platform/diskspace.c src/platform/file_io.c
            src/platform/download_file_windows.c
            src/platform/paths.c src/platform/spawn.c)
        target_include_directories(test_diskspace PRIVATE src/platform)
        target_link_libraries(test_diskspace PRIVATE advapi32 bcrypt ntdll)
        downloadmgr_enable_warnings(test_diskspace)
        add_test(NAME test_diskspace COMMAND test_diskspace)
        add_executable(test_file_io_windows tests/test_file_io_windows.c)
        target_link_libraries(test_file_io_windows PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_file_io_windows)
        add_test(NAME test_file_io_windows COMMAND test_file_io_windows)
        set_tests_properties(test_file_io_windows PROPERTIES TIMEOUT 20)
        add_executable(test_ipc_windows tests/test_ipc_windows.c)
        target_link_libraries(test_ipc_windows PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_ipc_windows)
        add_test(NAME test_ipc_windows COMMAND test_ipc_windows)
        set_tests_properties(test_ipc_windows PROPERTIES TIMEOUT 20)
        if(TARGET cdm)
            add_executable(windows_scanner_fixture tests/windows_scanner_fixture.c)
            target_link_libraries(windows_scanner_fixture PRIVATE cdm_windows_runtime)
            downloadmgr_enable_warnings(windows_scanner_fixture)
            add_test(NAME test_windows_scanner COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_scanner.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_windows_scanner PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_http COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_http.py"
                "$<TARGET_FILE:cdm>")
            set_tests_properties(test_windows_http PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_http_recovery COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_http_recovery.py"
                "$<TARGET_FILE:cdm>")
            set_tests_properties(test_windows_http_recovery PROPERTIES TIMEOUT 120
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_import_export COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_import_export.py"
                "$<TARGET_FILE:cdm>"
                "${PROJECT_SOURCE_DIR}/tests/fixtures/old_schema_v4.sql")
            set_tests_properties(test_windows_import_export PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_state COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_state.py"
                "$<TARGET_FILE:cdm>"
                "${PROJECT_SOURCE_DIR}/tests/fixtures/old_schema_v4.sql")
            set_tests_properties(test_windows_state PROPERTIES TIMEOUT 90)
            add_test(NAME test_daemon_lifecycle_windows COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_daemon_lifecycle_windows.py"
                "$<TARGET_FILE:cdm>"
                "${PROJECT_SOURCE_DIR}/tests/fixtures/old_schema_v4.sql")
            # Both production tests use their current user's actual endpoint.
            set_tests_properties(test_windows_state test_daemon_lifecycle_windows
                PROPERTIES RESOURCE_LOCK cdm_windows_daemon)
            set_tests_properties(test_daemon_lifecycle_windows PROPERTIES TIMEOUT 90)
        endif()
    endif()
    include(${PROJECT_SOURCE_DIR}/cmake/BrowserTests.cmake)
endif()
