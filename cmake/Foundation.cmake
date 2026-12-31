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
        src/engine/dash.c
        src/engine/engine_runner.c
        src/engine/http_download.c
        src/engine/http_fairness.c
        src/engine/finalize.c
        src/engine/hls.c
        src/engine/media_assets_windows.c
        src/engine/media_publication_windows.c
        src/engine/worker_pool.c
        src/engine/youtube_download.c
        src/engine/youtube_sabr.c
        src/engine/youtube_transfer.c
        src/persistence/db.c
        src/persistence/export.c
        src/platform/sleep_inhibitor.c
        src/platform/bandwidth.c
        src/platform/curl_client.c
        src/platform/curl_stream.c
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
        src/platform/tray_windows.c
        src/platform/update_windows.c
        src/update/apply.c
        src/update/checker.c
        src/update/helper.c
        src/update/manifest.c
        src/update/policy.c
        src/update/service.c
        src/update/signature.c
        src/update/state.c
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
        ${sqlite_target} LibXml2::LibXml2 OpenSSL::Crypto advapi32 bcrypt ntdll
        ole32 uuid powrprof shell32 user32 ws2_32)
    target_sources(cdm_windows_runtime PRIVATE src/engine/media_remux.c)
    target_link_libraries(cdm_windows_runtime PRIVATE cdm_native_muxer)
    downloadmgr_enable_warnings(cdm_windows_runtime)
    downloadmgr_enable_sanitizer(cdm_windows_runtime)
    target_compile_definitions(cdm_windows_runtime PRIVATE
        CDM_WINDOWS_LIFECYCLE _CRT_SECURE_NO_WARNINGS)
    if(DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX)
        target_compile_definitions(cdm_windows_runtime PRIVATE
            CDM_UPDATE_PUBLIC_KEY_HEX="${DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX}")
    endif()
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
            src/native_host/browser_install.c
            src/platform/browser_registration_windows.c
            src/platform/daemon_autostart.c)
        target_include_directories(cdm PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_compile_definitions(cdm PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_definitions(cdm_windows_lifecycle_compile PRIVATE CDM_WINDOWS_LIFECYCLE)
        target_link_libraries(cdm PRIVATE cdm_windows_runtime cdm_vendor CURL::libcurl OpenSSL::Crypto)
        downloadmgr_enable_warnings(cdm)
        downloadmgr_enable_sanitizer(cdm)

        add_executable(cdm_native_host
            src/native_host/main_host.c
            src/platform/native_host_io_windows.c
            "${_foundation_version_header}")
        target_include_directories(cdm_native_host PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_compile_definitions(cdm_native_host PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(cdm_native_host PRIVATE cdm_windows_runtime cdm_vendor CURL::libcurl)
        downloadmgr_enable_warnings(cdm_native_host)
        downloadmgr_enable_sanitizer(cdm_native_host)

        if(TARGET cdm_gui AND VCPKG_TARGET_TRIPLET MATCHES "^x64-windows(-release)?$"
                AND CMAKE_BUILD_TYPE STREQUAL "Release")
            add_custom_target(cdm_desktop_stage_manifest ALL
                COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/packaging/windows/stage_desktop.py" record
                    --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --cargo "${CARGO_EXECUTABLE}"
                BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/desktop-stage.json"
                           "${CMAKE_CURRENT_BINARY_DIR}/desktop-rust-licenses.txt"
                DEPENDS cdm cdm_native_host cdm_gui browser_extension_bundle
                COMMENT "Recording the Windows x64 desktop staging inputs"
                VERBATIM)
        endif()
    endif()
endif()

if(BUILD_TESTING)
    if(TARGET cdm_native_muxer)
        cdm_add_muxer_test()
    endif()
    add_executable(test_foundation tests/test_foundation.c)
    downloadmgr_enable_warnings(test_foundation)
    target_link_libraries(test_foundation PRIVATE cdm_segmenter cdm_vendor
        CURL::libcurl ${sqlite_target} LibXml2::LibXml2 OpenSSL::Crypto)
    add_test(NAME test_foundation COMMAND test_foundation)
    if(WIN32)
        add_executable(test_diskspace tests/test_diskspace.c)
        target_link_libraries(test_diskspace PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_diskspace)
        add_test(NAME test_diskspace COMMAND test_diskspace)
        add_executable(test_file_io_windows tests/test_file_io_windows.c)
        target_link_libraries(test_file_io_windows PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_file_io_windows)
        add_test(NAME test_file_io_windows COMMAND test_file_io_windows)
        set_tests_properties(test_file_io_windows PROPERTIES TIMEOUT 20)
        add_executable(test_youtube_transfer_windows tests/test_youtube_transfer_windows.c)
        target_link_libraries(test_youtube_transfer_windows PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_youtube_transfer_windows)
        add_test(NAME test_youtube_transfer_windows COMMAND test_youtube_transfer_windows)
        set_tests_properties(test_youtube_transfer_windows PROPERTIES TIMEOUT 20)
        add_executable(test_ipc_windows tests/test_ipc_windows.c)
        target_link_libraries(test_ipc_windows PRIVATE cdm_windows_runtime)
        downloadmgr_enable_warnings(test_ipc_windows)
        add_test(NAME test_ipc_windows COMMAND test_ipc_windows)
        set_tests_properties(test_ipc_windows PROPERTIES TIMEOUT 20)
        if(TARGET cdm)
            target_compile_definitions(cdm PRIVATE CDM_ENABLE_TEST_FAILPOINTS=1)
            add_test(NAME test_windows_browser_install COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_browser_install.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:cdm_native_host>")
            set_tests_properties(test_windows_browser_install PROPERTIES TIMEOUT 45)
            add_test(NAME test_windows_desktop_integration COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_desktop_integration.py"
                "$<TARGET_FILE:cdm>")
            set_tests_properties(test_windows_desktop_integration PROPERTIES TIMEOUT 120
                RESOURCE_LOCK cdm_windows_daemon)
            find_program(CDM_INSTALLER_CL cl.exe)
            if(CDM_INSTALLER_CL)
                add_test(NAME test_windows_install_lifecycle COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/test_windows_install_lifecycle.py"
                    "$<TARGET_FILE:cdm>" "$<TARGET_FILE:cdm_native_host>")
                set_tests_properties(test_windows_install_lifecycle PROPERTIES TIMEOUT 110
                    RESOURCE_LOCK cdm_windows_daemon)
            endif()
            # The loopback test signs with RFC 8032 test vector 1. Explicitly
            # select its public key in a test build to run it.
            if(DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX STREQUAL
                    "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
                find_program(CDM_UPDATE_TEST_OPENSSL openssl)
                if(CDM_UPDATE_TEST_OPENSSL)
                    add_executable(windows_update_fixture tests/windows_update_fixture.c)
                    target_include_directories(windows_update_fixture PRIVATE src/platform)
                    target_compile_definitions(windows_update_fixture PRIVATE _CRT_SECURE_NO_WARNINGS)
                    downloadmgr_enable_warnings(windows_update_fixture)
                    add_test(NAME test_windows_managed_updates COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/test_windows_managed_updates.py"
                        "$<TARGET_FILE:cdm>" "${CDM_UPDATE_TEST_OPENSSL}"
                        "$<TARGET_FILE:windows_update_fixture>")
                    set_tests_properties(test_windows_managed_updates PROPERTIES TIMEOUT 100
                        RESOURCE_LOCK cdm_windows_daemon)
                endif()
            endif()
            add_executable(windows_scanner_fixture tests/windows_scanner_fixture.c)
            target_link_libraries(windows_scanner_fixture PRIVATE cdm_windows_runtime)
            downloadmgr_enable_warnings(windows_scanner_fixture)
            add_executable(test_media_storage_windows tests/test_media_storage_windows.c)
            target_link_libraries(test_media_storage_windows PRIVATE cdm_windows_runtime ${sqlite_target})
            downloadmgr_enable_warnings(test_media_storage_windows)
            add_test(NAME test_media_storage_windows COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_media_storage_windows.py"
                "$<TARGET_FILE:test_media_storage_windows>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_media_storage_windows PROPERTIES TIMEOUT 75)
            add_executable(test_spawn_windows tests/test_spawn_windows.c)
            target_link_libraries(test_spawn_windows PRIVATE cdm_windows_runtime)
            downloadmgr_enable_warnings(test_spawn_windows)
            add_test(NAME test_spawn_windows COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_spawn_windows.py"
                "$<TARGET_FILE:test_spawn_windows>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_spawn_windows PROPERTIES TIMEOUT 45)
            # The lifecycle build uses the popup fixture alone. The desktop
            # build also exercises the real GUI's expired-offer path.
            set(_native_host_gui_args)
            if(TARGET cdm_gui)
                list(APPEND _native_host_gui_args "${CDM_GUI_BINARY}")
            endif()
            add_test(NAME test_windows_native_host COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_native_host.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:cdm_native_host>"
                "$<TARGET_FILE:test_spawn_windows>" ${_native_host_gui_args})
            set_tests_properties(test_windows_native_host PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_youtube_context COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_youtube_context.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_windows_youtube_context PROPERTIES TIMEOUT 60
                RESOURCE_LOCK cdm_windows_daemon)
            add_executable(hls_download_driver tests/hls_download_driver.c tests/worker_pool_fixture.c)
            target_link_libraries(hls_download_driver PRIVATE cdm_windows_runtime CURL::libcurl)
            target_compile_definitions(hls_download_driver PRIVATE _CRT_SECURE_NO_WARNINGS)
            downloadmgr_enable_warnings(hls_download_driver)
            foreach(media IN ITEMS hls dash)
                add_test(NAME test_${media}_download COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/test_${media}_download.py"
                    "$<TARGET_FILE:hls_download_driver>")
                set_tests_properties(test_${media}_download PROPERTIES TIMEOUT 120)
            endforeach()
            add_test(NAME test_hls_transport_retry COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_hls_download.py"
                "$<TARGET_FILE:hls_download_driver>" retry)
            add_test(NAME test_windows_scanner COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_scanner.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_windows_scanner PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_media COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_media.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:windows_scanner_fixture>")
            set_tests_properties(test_windows_media PROPERTIES TIMEOUT 120
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_post_actions COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_post_actions.py"
                "$<TARGET_FILE:cdm>" "$<TARGET_FILE:test_spawn_windows>")
            set_tests_properties(test_windows_post_actions PROPERTIES TIMEOUT 100
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_windows_http COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_windows_http.py"
                "$<TARGET_FILE:cdm>")
            set_tests_properties(test_windows_http PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_http_overlap COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_http_overlap.py" "$<TARGET_FILE:cdm>")
            set_tests_properties(test_http_overlap PROPERTIES TIMEOUT 45
                RESOURCE_LOCK cdm_windows_daemon)
            add_test(NAME test_http_segmented COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/test_http_segmented.py"
                "$<TARGET_FILE:cdm>")
            set_tests_properties(test_http_segmented PROPERTIES TIMEOUT 75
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
