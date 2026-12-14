# Build the Rust/GPUI desktop client.
#
# Arch's makepkg enables LTO by default, so CFLAGS contains `-flto`. The `cc`
# crate compiles wayland-backend's C log shim with those flags; the archive then
# holds GCC LTO bitcode that rust-lld (the default linker since Rust 1.90)
# cannot consume, and linking fails with an undefined
# `wl_log_trampoline_to_rust_client`. Cargo does not enable LTO for the Rust
# side of this build, so strip the LTO flags from the C/C++ environment before
# invoking cargo instead of inheriting makepkg's package-wide setting.
#
# Arguments:
#   CARGO_EXECUTABLE  cargo binary
#   MANIFEST          path to cdm-gui/Cargo.toml
#   CARGO_TARGET_DIR shared Cargo output directory
#   CARGO_PROFILE     Cargo profile selected by CMake
#   SOURCE_BINARY     cargo output binary
#   DESTINATION       path to copy the binary to
#   LOG_DIR           directory for cargo logs

foreach(required CARGO_EXECUTABLE MANIFEST CARGO_TARGET_DIR CARGO_PROFILE SOURCE_BINARY DESTINATION LOG_DIR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "BuildRustGui.cmake: ${required} is required")
    endif()
endforeach()

function(cdm_strip_lto var)
    if(DEFINED ENV{${var}})
        string(REGEX REPLACE "(^| )-flto[^ ]*( |$)" " " _flags "$ENV{${var}}")
        set(ENV{${var}} "${_flags}")
    endif()
endfunction()

cdm_strip_lto(CFLAGS)
cdm_strip_lto(CXXFLAGS)

if(CMAKE_HOST_WIN32 AND NOT DEFINED ENV{GPUI_FXC_PATH})
    # GPUI treats all output from where.exe as one path. Select a single SDK
    # compiler even when the developer environment lists it more than once.
    find_program(cdm_fxc NAMES fxc.exe HINTS "$ENV{WindowsSdkVerBinPath}/x64")
    if(cdm_fxc)
        set(ENV{GPUI_FXC_PATH} "${cdm_fxc}")
    endif()
endif()

execute_process(
    COMMAND "${CARGO_EXECUTABLE}" build --locked --profile "${CARGO_PROFILE}"
            --manifest-path "${MANIFEST}" --target-dir "${CARGO_TARGET_DIR}"
    COMMAND_ECHO STDOUT
    RESULT_VARIABLE build_result
    OUTPUT_VARIABLE cargo_stdout
    ERROR_VARIABLE cargo_stderr
    ECHO_OUTPUT_VARIABLE
    ECHO_ERROR_VARIABLE
    ENCODING UTF-8
)
file(WRITE "${LOG_DIR}/cargo-gui.log" "${cargo_stdout}")
file(WRITE "${LOG_DIR}/cargo-gui.err" "${cargo_stderr}")
if(NOT build_result STREQUAL "0")
    message(FATAL_ERROR
        "Rust GUI build failed (${build_result}). See ${LOG_DIR}/cargo-gui.err")
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${SOURCE_BINARY}" "${DESTINATION}"
    RESULT_VARIABLE copy_result
)
if(NOT copy_result EQUAL 0)
    message(FATAL_ERROR "Could not copy ${SOURCE_BINARY} to ${DESTINATION}")
endif()
