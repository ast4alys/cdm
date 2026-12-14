# Rust/GPUI frontend. `cdm gui` execs a sibling `cdm-gui` binary; there is no
# C desktop fallback. Keep this opt-in so the daemon/CLI-only build still works
# without a cargo toolchain, and install `cdm-gui` separately when disabled.
option(DOWNLOADMGR_BUILD_RUST_GUI
       "Build the Rust/GPUI frontend (cdm-gui) with cargo" OFF)
if(DOWNLOADMGR_BUILD_RUST_GUI)
    find_program(CARGO_EXECUTABLE cargo REQUIRED)
    set(CDM_GUI_BINARY "${CMAKE_CURRENT_BINARY_DIR}/cdm-gui${CMAKE_EXECUTABLE_SUFFIX}")
    set(DOWNLOADMGR_RUST_GUI_PROFILE "release" CACHE STRING "Cargo profile for cdm-gui (release or dev)")
    set_property(CACHE DOWNLOADMGR_RUST_GUI_PROFILE PROPERTY STRINGS release dev)
    set(_cargo_target_dir "${CMAKE_CURRENT_SOURCE_DIR}/cdm-gui/target")
    if(DOWNLOADMGR_RUST_GUI_PROFILE STREQUAL "dev")
        set(_cargo_output_profile debug)
    elseif(DOWNLOADMGR_RUST_GUI_PROFILE STREQUAL "release")
        set(_cargo_output_profile release)
    else()
        message(FATAL_ERROR "DOWNLOADMGR_RUST_GUI_PROFILE must be release or dev")
    endif()
    add_custom_target(cdm_gui ALL
        COMMAND "${CMAKE_COMMAND}"
                "-DCARGO_EXECUTABLE=${CARGO_EXECUTABLE}"
                "-DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/cdm-gui/Cargo.toml"
                "-DCARGO_TARGET_DIR=${_cargo_target_dir}"
                "-DCARGO_PROFILE=${DOWNLOADMGR_RUST_GUI_PROFILE}"
                "-DSOURCE_BINARY=${_cargo_target_dir}/${_cargo_output_profile}/cdm-gui${CMAKE_EXECUTABLE_SUFFIX}"
                "-DDESTINATION=${CDM_GUI_BINARY}"
                "-DLOG_DIR=${CMAKE_CURRENT_BINARY_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BuildRustGui.cmake"
        BYPRODUCTS "${CDM_GUI_BINARY}"
        COMMENT "Building Rust/GPUI frontend (cdm-gui)"
        USES_TERMINAL
        VERBATIM
    )
    install(PROGRAMS "${CDM_GUI_BINARY}" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

add_custom_target(browser_extension_validate ALL
    COMMAND "${CMAKE_COMMAND}" "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ValidateBrowserExtensions.cmake"
    DEPENDS browser/chromium/manifest.json browser/chromium/service_worker.js
            browser/firefox/manifest.json browser/firefox/background.js
            browser/chromium/filters.js browser/firefox/filters.js
            browser/chromium/options.js browser/firefox/options.js
            browser/chromium/media_overlay.js browser/firefox/media_overlay.js
            browser/chromium/youtube_probe.js browser/firefox/youtube_probe.js
            browser/chromium/youtube_sabr_capture.js
            browser/firefox/youtube_sabr_capture.js
            browser/chromium/background.js browser/firefox/background.js
            browser/chromium/media_manifest.js browser/firefox/media_manifest.js
            browser/chromium/popup.html browser/firefox/popup.html
            browser/chromium/popup.js browser/firefox/popup.js
            browser/chromium/popup.css browser/firefox/popup.css
    VERBATIM
)

set(_browser_bundle_dir "${CMAKE_CURRENT_BINARY_DIR}/browser")
foreach(_browser IN ITEMS chromium firefox)
    set(_browser_zip "${_browser_bundle_dir}/cdm-${_browser}.zip")
    if(_browser STREQUAL "chromium")
        set(_browser_script service_worker.js)
    else()
        set(_browser_script background.js)
    endif()
    add_custom_command(OUTPUT "${_browser_zip}"
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BundleBrowserExtension.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/browser/${_browser}"
                "${_browser_zip}"
        DEPENDS browser/${_browser}/manifest.json
                browser/${_browser}/${_browser_script}
                browser/${_browser}/README.md
                browser/${_browser}/options.html
                browser/${_browser}/filters.js
                browser/${_browser}/options.js
                browser/${_browser}/media_overlay.js
                browser/${_browser}/youtube_probe.js
                browser/${_browser}/youtube_sabr_capture.js
                browser/${_browser}/background.js
                browser/${_browser}/media_manifest.js
                browser/${_browser}/popup.html
                browser/${_browser}/popup.js
                browser/${_browser}/popup.css
                cmake/BundleBrowserExtension.py
        VERBATIM
    )
    list(APPEND _browser_bundles "${_browser_zip}")
    install(DIRECTORY "browser/${_browser}"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/cdm/browser")
endforeach()
add_custom_target(browser_extension_bundle ALL DEPENDS ${_browser_bundles})
add_dependencies(browser_extension_bundle browser_extension_validate)
