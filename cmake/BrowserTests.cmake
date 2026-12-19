add_test(NAME test_browser_bundles
         COMMAND "${Python3_EXECUTABLE}" -B
                 "${PROJECT_SOURCE_DIR}/tests/test_browser_bundles.py"
                 "${CMAKE_COMMAND}")

find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
    add_test(NAME test_youtube_sabr_capture
             COMMAND "${NODE_EXECUTABLE}"
                     "${PROJECT_SOURCE_DIR}/tests/test_youtube_sabr_capture.js"
                     "${_browser_shared_dir}/youtube_sabr_capture.js")
    add_test(NAME test_browser_extensions
             COMMAND "${NODE_EXECUTABLE}"
                     "${PROJECT_SOURCE_DIR}/tests/test_browser_extensions.js"
                     "${_browser_bundle_dir}/chromium"
                     "${_browser_bundle_dir}/firefox")
endif()
