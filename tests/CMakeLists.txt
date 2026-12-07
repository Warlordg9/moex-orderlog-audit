add_executable(olv_tests
    test_normalize.cpp
    test_order_book.cpp
    test_orderlog_csv.cpp
)
target_link_libraries(olv_tests PRIVATE olv_core GTest::gtest_main)
target_compile_definitions(olv_tests PRIVATE OLV_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

include(GoogleTest)
gtest_discover_tests(olv_tests)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME CLI.ReportContract
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_cli.py"
            ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:olv> "${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME CLI.InputOutputErrors
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_io_regression.py"
            ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:olv> "${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME CLI.InputManifest
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_input_manifest.py"
            ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:olv>)
add_test(NAME Audit.TradePairs
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_trades.py")
add_test(NAME Audit.ValidateDay
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_validate_day.py"
            ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:olv>)
add_test(NAME CLI.OrderLifecycle
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_lifecycle.py"
            $<TARGET_FILE:olv> $<TARGET_FILE:olv_lifecycle> "${CMAKE_CURRENT_SOURCE_DIR}/data")
