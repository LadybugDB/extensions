if (${BUILD_EXTENSION_TESTS})
    add_lbug_test(json_scan_prepare_test json_scan_prepare_test.cpp)
    target_include_directories(json_scan_prepare_test PRIVATE
        ${PROJECT_SOURCE_DIR}/extension/json/src/include)
endif ()
