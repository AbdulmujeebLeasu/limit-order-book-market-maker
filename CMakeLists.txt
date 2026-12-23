cmake_minimum_required(VERSION 3.20)
project(lob_market_maker LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LOB_ENABLE_NATIVE_OPT "Enable -O3 -march=native for Release builds" ON)
option(LOB_BUILD_TESTS "Build GoogleTest unit tests" ON)

add_library(lob_core STATIC
    src/order_book.cpp
    src/lobster_parser.cpp
    src/market_maker.cpp
)

target_include_directories(lob_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if (MSVC)
    target_compile_options(lob_core PRIVATE /W4)
else()
    target_compile_options(lob_core PRIVATE -Wall -Wextra -Wpedantic)
    if (LOB_ENABLE_NATIVE_OPT)
        target_compile_options(lob_core PUBLIC $<$<CONFIG:Release>:-O3 -march=native>)
    endif()
endif()

add_executable(lob_replay src/replay_main.cpp)
target_link_libraries(lob_replay PRIVATE lob_core)

add_executable(lob_bench src/bench_main.cpp)
target_link_libraries(lob_bench PRIVATE lob_core)

add_executable(lob_backtest src/backtest_main.cpp)
target_link_libraries(lob_backtest PRIVATE lob_core)

if (LOB_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    enable_testing()
    include(GoogleTest)

    add_executable(lob_tests
        tests/test_order_book.cpp
        tests/test_lobster_parser.cpp
        tests/test_market_maker.cpp
    )
    target_link_libraries(lob_tests PRIVATE lob_core GTest::gtest_main)
    add_test(NAME lob_tests COMMAND lob_tests)
endif()
