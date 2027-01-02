# Test sources.
set(TEST_SOURCES
    test_segmenter.c
    test_queue_manager.c
    test_db.c
    test_file_io.c
    test_finalize.c
    test_format.c
    test_ipc.c
    test_curl_client.c
    test_log.c
    test_log_category.c
    test_redact.c
    test_thread.c
    test_tray.c
    test_spawn.c
    test_ipc_socket.c
    test_scheduler.c
    test_engine_runner.c
    test_worker_pool.c
    test_http_fairness.c
    test_path.c
    test_platform_paths.c
    test_config.c
    test_i18n.c
    test_url.c
    test_youtube_sabr.c
    test_update_version.c
    test_update_manifest.c
    test_update_policy.c
    test_update_state.c
    test_update_install_source.c
    test_update_apply.c
    test_update_checker.c
    test_update_service.c
)

foreach(TEST_SOURCE ${TEST_SOURCES})
    get_filename_component(TEST_NAME ${TEST_SOURCE} NAME_WE)
    add_executable(${TEST_NAME} ${TEST_SOURCE})
    downloadmgr_enable_warnings(${TEST_NAME})
    downloadmgr_enable_sanitizer(${TEST_NAME})
    if(TEST_NAME STREQUAL test_engine_runner)
        target_sources(${TEST_NAME} PRIVATE
            ${CMAKE_SOURCE_DIR}/src/engine/engine_runner.c
        )
        # The coordinator test supplies a deterministic HTTP transfer fixture.
        target_link_options(${TEST_NAME} PRIVATE
            -Wl,--wrap=http_download_run
            -Wl,--wrap=hls_run_download
            -Wl,--wrap=dash_run_download
            -Wl,--wrap=hls_discard_state
            -Wl,--wrap=dash_discard_state)
    elseif(TEST_NAME STREQUAL test_file_io)
        target_link_options(${TEST_NAME} PRIVATE -Wl,--wrap=posix_fallocate -Wl,--wrap=pwrite)
    elseif(TEST_NAME STREQUAL test_youtube_sabr AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${TEST_NAME} PRIVATE CDM_TEST_SABR_TRANSFER)
        target_link_options(${TEST_NAME} PRIVATE
            -Wl,--wrap=curl_easy_setopt -Wl,--wrap=curl_easy_perform
            -Wl,--wrap=curl_easy_getinfo -Wl,--wrap=ipc_request_youtube_context)
    elseif(TEST_NAME STREQUAL test_tray AND DOWNLOADMGR_ENABLE_TRAY
           AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
           AND TRAY_GIO_FOUND AND TRAY_MENU_FOUND)
        target_compile_definitions(${TEST_NAME} PRIVATE CDM_HAVE_TRAY=1)
    endif()
    if(TEST_NAME STREQUAL test_db)
        target_compile_definitions(${TEST_NAME} PRIVATE
            CDM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    if(TEST_NAME STREQUAL test_config)
        target_compile_definitions(${TEST_NAME} PRIVATE
            CDM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    if(TEST_NAME STREQUAL test_log)
        target_compile_definitions(${TEST_NAME} PRIVATE
            CDM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    if(TEST_NAME STREQUAL test_platform_paths)
        target_compile_definitions(${TEST_NAME} PRIVATE
            CDM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    target_link_libraries(${TEST_NAME}
        PRIVATE
        downloadmgr_core
        PkgConfig::CRITERION
    )
    if(TEST_NAME STREQUAL test_scheduler)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_options(${TEST_NAME} PRIVATE -Wl,--wrap=spawn_post_action -Wl,--wrap=sleep_inhibitor_set)
        endif()
        # Expose Criterion case names in verbose CTest output.
        add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME} --verbose)
    else()
        add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
    endif()
endforeach()

if(UNIX AND NOT WIN32)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME test_native_host_protocol
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_native_host_protocol.py
                         $<TARGET_FILE:cdm_native_host>)
        add_test(NAME test_browser_install
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_browser_install.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_browser_end_to_end
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_browser_end_to_end.py
                         $<TARGET_FILE:cdm> $<TARGET_FILE:cdm_native_host>)
        add_test(NAME test_browser_autostart
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_browser_autostart.py
                         $<TARGET_FILE:cdm_native_host>)
        add_test(NAME test_browser_media_selection
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_browser_media_selection.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_manifest
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_browser_media_selection.py
                         $<TARGET_FILE:cdm> --cli)
        add_test(NAME test_daemon_lifecycle
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_daemon_lifecycle.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_daemon_autostart_systemd
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_daemon_autostart_systemd.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_headers
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_headers.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_rejected_add
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_rejected_add.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_duplicates
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_duplicates.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_download_controls
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_download_controls.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_http_overlap
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_http_overlap.py
                         $<TARGET_FILE:cdm>)
        set_tests_properties(test_http_overlap PROPERTIES TIMEOUT 30)
        add_test(NAME test_http_refresh
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_http_segmented.py
                         $<TARGET_FILE:cdm> refresh)
        add_test(NAME test_http_mirrors
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_http_mirrors.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_http_segmented
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_http_segmented.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_batch
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_batch.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_list
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_list.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_config
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_config.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_cli_log
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_log.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_log_secrets
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_log_secrets.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_paths_portable
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_paths_portable.py
                         $<TARGET_FILE:cdm>)
        add_test(NAME test_config_schema
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_config_schema.py
                         ${CMAKE_SOURCE_DIR})
        add_test(NAME test_ipc_protocol_sync
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_ipc_protocol_sync.py)
        add_test(NAME test_cli_export
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_export.py
                         $<TARGET_FILE:cdm>)
        # Signed loopback fixtures use a public test key only in explicitly
        # configured test binaries. Production builds never trust this key.
        if(DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX STREQUAL
                "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
            add_test(NAME test_update_cli
                     COMMAND ${Python3_EXECUTABLE} -B
                             ${CMAKE_CURRENT_SOURCE_DIR}/test_update_cli.py
                             $<TARGET_FILE:cdm>)
            add_test(NAME test_update_daemon
                     COMMAND ${Python3_EXECUTABLE} -B
                             ${CMAKE_CURRENT_SOURCE_DIR}/test_update_daemon.py
                             $<TARGET_FILE:cdm>)
            add_test(NAME test_update_apply_cli
                     COMMAND ${Python3_EXECUTABLE} -B
                             ${CMAKE_CURRENT_SOURCE_DIR}/test_update_apply.py
                             $<TARGET_FILE:cdm>)
        endif()
        add_test(NAME test_build_rust_gui_flags
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_build_rust_gui_flags.py
                         ${CMAKE_COMMAND})
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_test(NAME test_cmake_daemon_upgrade
                     COMMAND ${Python3_EXECUTABLE} -B
                             ${CMAKE_CURRENT_SOURCE_DIR}/test_cmake_daemon_upgrade.py
                             ${CMAKE_COMMAND} $<TARGET_FILE:cdm>)
        endif()
        add_test(NAME test_release_commits
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_release_commits.py)
        add_test(NAME test_release_bump
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_release_bump.py)
        add_test(NAME test_install_sh
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_install_sh.py)
        add_test(NAME test_sign_update_manifest
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_sign_update_manifest.py)
        add_test(NAME test_gen_appcast
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_gen_appcast.py)
        add_test(NAME test_update_packaging
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_update_packaging.py)
        add_test(NAME test_hardening
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_hardening.py)
        add_test(NAME test_release_signing
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_release_signing.py)
        add_test(NAME test_ipc_fallback
                 COMMAND ${Python3_EXECUTABLE} -B
                         ${CMAKE_CURRENT_SOURCE_DIR}/test_ipc_fallback.py
                         $<TARGET_FILE:cdm>)
        add_executable(test_curl_http_integration test_curl_http_integration.c)
        downloadmgr_enable_warnings(test_curl_http_integration)
        downloadmgr_enable_sanitizer(test_curl_http_integration)
        target_link_libraries(test_curl_http_integration
            PRIVATE downloadmgr_core PkgConfig::CRITERION)
        add_test(NAME test_curl_http_integration
                 COMMAND test_curl_http_integration)
    endif()
endif()

include(${PROJECT_SOURCE_DIR}/cmake/BrowserTests.cmake)

if(UNIX AND NOT WIN32)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(test_engine_http_integration test_engine_http_integration.c)
        downloadmgr_enable_warnings(test_engine_http_integration)
        downloadmgr_enable_sanitizer(test_engine_http_integration)
        target_link_libraries(test_engine_http_integration
            PRIVATE downloadmgr_core PkgConfig::CRITERION)
        add_test(NAME test_engine_http_integration
                 COMMAND test_engine_http_integration)
    endif()
endif()
