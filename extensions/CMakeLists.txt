cmake_minimum_required(VERSION 3.20)
project(olv_research VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
get_filename_component(OLV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

add_library(olv_replay_support
    "${OLV_ROOT}/src/normalize.cpp"
    "${OLV_ROOT}/src/price_levels.cpp"
    "${OLV_ROOT}/src/order_book.cpp"
    "${OLV_ROOT}/src/orderlog_csv.cpp"
    "${OLV_ROOT}/app/report.cpp"
    "${OLV_ROOT}/app/boundaries.cpp"
    "${OLV_ROOT}/app/input_manifest.cpp"
)
target_include_directories(olv_replay_support PUBLIC "${OLV_ROOT}/include"
                                             PRIVATE "${OLV_ROOT}/app")
add_library(olv_research_core src/research.cpp)
target_include_directories(olv_research_core PUBLIC include)
target_link_libraries(olv_research_core PUBLIC olv_replay_support)

add_executable(olv_research app/main.cpp app/research_report.cpp)
target_include_directories(olv_research PRIVATE "${OLV_ROOT}/app")
target_link_libraries(olv_research PRIVATE olv_research_core)

foreach(target olv_replay_support olv_research_core olv_research)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endforeach()

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    add_executable(olv_research_tests tests/test_research.cpp)
    target_compile_options(olv_research_tests PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(olv_research_tests PRIVATE olv_research_core)
    add_test(NAME research.unit COMMAND olv_research_tests)
    add_test(NAME research.integration COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_integration.py"
        "$<TARGET_FILE:olv_research>" "${OLV_ROOT}/tests/data")
endif()
