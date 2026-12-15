find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
    add_test(NAME test_youtube_sabr_capture
             COMMAND ${NODE_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/test_youtube_sabr_capture.js
                     ${CMAKE_SOURCE_DIR}/browser/chromium/youtube_sabr_capture.js
                     ${CMAKE_SOURCE_DIR}/browser/firefox/youtube_sabr_capture.js)
    add_test(NAME test_browser_extensions
             COMMAND ${NODE_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/test_browser_extensions.js
                     ${CMAKE_SOURCE_DIR}/browser/chromium/service_worker.js
                     ${CMAKE_SOURCE_DIR}/browser/firefox/background.js)
endif()
