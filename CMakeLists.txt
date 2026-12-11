cmake_minimum_required(VERSION 3.16)
project(tcpserver LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)
# The dashboard is embedded as one long string literal; that is fine for GCC and Clang.
add_compile_options(-Wno-overlength-strings)

# -DSANITIZE=address,undefined   or   -DSANITIZE=thread
set(SANITIZE "" CACHE STRING "Sanitizers to enable")
if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${SANITIZE})
endif()

find_package(Threads REQUIRED)

# Embed web/dashboard.html into the binary as a string_view, so tcp_server is
# a single self-contained file. CMake re-runs automatically when the HTML changes,
# and configure_file only touches the header when its content actually changed.
set(DASHBOARD_HTML ${CMAKE_CURRENT_SOURCE_DIR}/web/dashboard.html)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${DASHBOARD_HTML})
file(READ ${DASHBOARD_HTML} DASHBOARD_CONTENT)
string(FIND "${DASHBOARD_CONTENT}" ")__DASH__\"" DASHBOARD_DELIM_FOUND)
if(NOT DASHBOARD_DELIM_FOUND EQUAL -1)
  message(FATAL_ERROR "web/dashboard.html contains the raw-string delimiter )__DASH__\"")
endif()
file(WRITE ${GENERATED_DIR}/dashboard_html.hpp.in
  "#pragma once\n// Generated from web/dashboard.html by CMake. Do not edit.\n#include <string_view>\n"
  "namespace net {\ninline constexpr std::string_view kDashboardHtml = R\"__DASH__(${DASHBOARD_CONTENT})__DASH__\";\n}\n")
configure_file(${GENERATED_DIR}/dashboard_html.hpp.in ${GENERATED_DIR}/dashboard_html.hpp COPYONLY)

add_library(netcore STATIC
  src/net/admin_http.cpp
  src/net/common.cpp
  src/net/cpu.cpp
  src/net/event_loop.cpp
  src/net/platform.cpp
  src/net/server.cpp
  src/net/term.cpp)
target_include_directories(netcore PUBLIC src ${GENERATED_DIR})
target_link_libraries(netcore PUBLIC Threads::Threads)

# Development aid: build the kqueue backend (normally macOS and iOS only) on Linux
# against libkqueue. The unit and integration tests pass this way; for load tests
# use a Mac, since older libkqueue releases cannot watch one socket for reading
# and writing at the same time.
option(ZAP_FORCE_KQUEUE "Use the kqueue backend on Linux through libkqueue" OFF)
if(ZAP_FORCE_KQUEUE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_path(KQUEUE_INCLUDE_DIR sys/event.h PATH_SUFFIXES kqueue REQUIRED)
  find_library(KQUEUE_LIBRARY kqueue REQUIRED)
  target_compile_definitions(netcore PUBLIC ZAP_FORCE_KQUEUE)
  target_include_directories(netcore SYSTEM PUBLIC ${KQUEUE_INCLUDE_DIR})
  target_link_libraries(netcore PUBLIC ${KQUEUE_LIBRARY})
endif()

add_executable(tcp_server src/apps/server_main.cpp)
target_link_libraries(tcp_server PRIVATE netcore)

add_executable(load_client src/apps/load_client.cpp)
target_link_libraries(load_client PRIVATE netcore)

add_executable(baseline_server src/apps/baseline_server.cpp)
target_link_libraries(baseline_server PRIVATE netcore)

# linksim uses timerfd and epoll directly: it is a Linux and Android test tool.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android")
  add_executable(linksim src/apps/linksim.cpp)
  target_link_libraries(linksim PRIVATE netcore)
endif()

enable_testing()
add_executable(tests tests/test_main.cpp)
target_link_libraries(tests PRIVATE netcore)
add_test(NAME tests COMMAND tests)
