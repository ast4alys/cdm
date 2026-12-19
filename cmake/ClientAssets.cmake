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

set(_browser_source_dir "${CMAKE_CURRENT_SOURCE_DIR}/browser")
set(_browser_bundle_dir "${CMAKE_CURRENT_BINARY_DIR}/browser")
set(_browser_shared_dir "${_browser_source_dir}/shared")
file(GLOB _browser_shared_files LIST_DIRECTORIES false CONFIGURE_DEPENDS
     RELATIVE "${_browser_shared_dir}" "${_browser_shared_dir}/*")

add_custom_target(browser_extension_validate ALL
    COMMAND "${CMAKE_COMMAND}" "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ValidateBrowserExtensions.cmake"
    VERBATIM
)

foreach(_browser IN ITEMS chromium firefox)
    set(_browser_overlay_dir "${_browser_source_dir}/${_browser}")
    set(_browser_unpacked "${_browser_bundle_dir}/${_browser}")
    set(_browser_zip "${_browser_bundle_dir}/cdm-${_browser}.zip")
    file(GLOB _browser_overlay_files LIST_DIRECTORIES false CONFIGURE_DEPENDS
         RELATIVE "${_browser_overlay_dir}" "${_browser_overlay_dir}/*")

    # Track both file contents and directory entries so removals trigger a rebuild.
    set(_browser_inputs "${_browser_shared_dir}" "${_browser_overlay_dir}")
    set(_browser_outputs "${_browser_zip}")
    foreach(_asset IN LISTS _browser_shared_files)
        list(APPEND _browser_inputs "${_browser_shared_dir}/${_asset}")
        list(APPEND _browser_outputs "${_browser_unpacked}/${_asset}")
    endforeach()
    foreach(_asset IN LISTS _browser_overlay_files)
        list(APPEND _browser_inputs "${_browser_overlay_dir}/${_asset}")
        list(APPEND _browser_outputs "${_browser_unpacked}/${_asset}")
    endforeach()
    list(REMOVE_DUPLICATES _browser_outputs)

    add_custom_command(OUTPUT ${_browser_outputs}
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BundleBrowserExtension.py"
                "${_browser_shared_dir}"
                "${_browser_overlay_dir}"
                "${_browser_bundle_dir}"
        DEPENDS ${_browser_inputs} cmake/BundleBrowserExtension.py
        COMMENT "Bundling the ${_browser} browser extension"
        VERBATIM
    )
    list(APPEND _browser_bundles "${_browser_zip}")
    list(APPEND _browser_bundle_outputs ${_browser_outputs})
    install(DIRECTORY "${_browser_unpacked}"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/cdm/browser")
endforeach()
add_custom_target(browser_extension_bundle ALL DEPENDS ${_browser_bundle_outputs})
add_dependencies(browser_extension_bundle browser_extension_validate)
