# ---------------------------------------------------------------------------
# orderbook-engine: a low-latency limit order book / matching engine in C++20
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.20)
project(orderbook_engine VERSION 0.1.0 LANGUAGES CXX)

# Build in Release by default: benchmarks are meaningless in Debug.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OBE_BUILD_TESTS "Build unit tests" ON)
option(OBE_BUILD_BENCH "Build benchmarks" ON)
option(OBE_BUILD_APPS  "Build demo programs" ON)
option(OBE_SANITIZE   "Build with AddressSanitizer + UndefinedBehaviorSanitizer (GCC/Clang)" OFF)

# Sanitizers catch memory bugs (use-after-free, out-of-bounds) and undefined
# behaviour at runtime. CI runs the tests once with them switched on.
if(OBE_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# Common warning flags, applied to our own targets only (not to GoogleTest).
add_library(obe_warnings INTERFACE)
if(MSVC)
  target_compile_options(obe_warnings INTERFACE /W4 /permissive-)
else()
  target_compile_options(obe_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
endif()

# ---- Core library ---------------------------------------------------------
add_library(obe
  src/v1/order_book.cpp
  src/v2/order_book.cpp
  src/v3/order_book.cpp
  src/net/protocol.cpp
  src/net/gateway.cpp
  src/net/server.cpp
  src/sim/order_generator.cpp
  src/sim/order_csv.cpp
)
target_include_directories(obe PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(obe PRIVATE obe_warnings)
if(WIN32)
  target_link_libraries(obe PUBLIC ws2_32)
endif()

# ---- Demo -----------------------------------------------------------------
if(OBE_BUILD_APPS)
  add_executable(obe_demo apps/demo.cpp)
  target_link_libraries(obe_demo PRIVATE obe obe_warnings)
  add_executable(obe_live apps/live_view.cpp)
  target_link_libraries(obe_live PRIVATE obe obe_warnings)
  add_executable(obe_replay apps/replay.cpp)
  target_link_libraries(obe_replay PRIVATE obe obe_warnings)
  add_executable(obe_server apps/gateway_server.cpp)
  target_link_libraries(obe_server PRIVATE obe obe_warnings)
  add_executable(obe_client apps/gateway_client.cpp)
  target_link_libraries(obe_client PRIVATE obe obe_warnings)
  add_executable(obe_fpga_feed apps/fpga_feed.cpp)
  target_link_libraries(obe_fpga_feed PRIVATE obe obe_warnings)
endif()

# ---- Benchmark ------------------------------------------------------------
if(OBE_BUILD_BENCH)
  add_executable(obe_bench bench/bench_main.cpp)
  target_link_libraries(obe_bench PRIVATE obe obe_warnings)
endif()

# ---- Tests (GoogleTest is downloaded automatically) ------------------------
if(OBE_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE
  )
  # Use the same C runtime as the rest of the project on Windows/MSVC.
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(obe_tests
    tests/test_order_book.cpp
    tests/test_advanced_orders.cpp
    tests/test_order_generator.cpp
    tests/test_v2_specific.cpp
    tests/test_differential.cpp
    tests/test_v3_specific.cpp
    tests/test_no_allocation.cpp
    tests/test_v4_specific.cpp
    tests/test_protocol.cpp
    tests/test_gateway.cpp
    tests/test_server.cpp
    tests/test_compact_index.cpp
    tests/test_replay.cpp
    tests/test_level_changes.cpp
  )
  target_link_libraries(obe_tests PRIVATE obe obe_warnings GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(obe_tests)
endif()
