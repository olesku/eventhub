cmake_minimum_required(VERSION 3.5)
project (eventhub)

set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
# Keep flags given on the command line (e.g. -fsanitize=...) instead of replacing them.
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall")
set(CMAKE_C_COMPILER "clang")
set(CMAKE_CXX_COMPILER "clang++")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -std=c++17 -DSPDLOG_FMT_EXTERNAL=ON -Wno-deprecated-declarations")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_FLAGS_RELEASE "-O2")
set(CMAKE_CXX_FLAGS_RELEASE "-O2")

set(CMAKE_CXX_FLAGS_DEBUG "-ggdb")
set(CMAKE_C_FLAGS_DEBUG "-ggdb")

OPTION(SKIP_TESTS "Skip building tests" 0)

# An echo server for protocol conformance testing, see tests/harness/README.md.
# It does nothing that Eventhub is for, so it is decided at build time and is
# not something a running server can be configured into.
OPTION(EVENTHUB_ECHO_MODE "Echo WebSocket messages instead of handling RPC. Not for production." OFF)
if (EVENTHUB_ECHO_MODE)
  add_definitions(-DEVENTHUB_ECHO_MODE)
endif()

# To detect data race with thread sanitizer, uncomment those 2 lines
# set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread")
# set(CMAKE_LD_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread")

# Projects headers
include_directories ("${PROJECT_SOURCE_DIR}/include")

# zlib
find_package(ZLIB REQUIRED)

# Fmt
find_package(fmt REQUIRED)

# Spdlog
find_package(spdlog REQUIRED)

# Threads
find_package(Threads REQUIRED)
include_directories(${Threads_INCLUDE_DIR})

# OpenSSL
find_package(OpenSSL REQUIRED)
include_directories(${OPENSSL_INCLUDE_DIR})

# Hiredis
find_path(HIREDIS_HEADER hiredis)
include_directories(${HIREDIS_HEADER})

# Redis++ https://github.com/sewenew/redis-plus-plus
find_path(REDIS_PLUS_PLUS_HEADER sw)
include_directories(${REDIS_PLUS_PLUS_HEADER})

add_subdirectory(src)

# The unit tests expect RPC, which an echo build does not have.
if (NOT ${SKIP_TESTS} AND NOT EVENTHUB_ECHO_MODE)
        add_subdirectory(tests)
        include(CTest)
        add_test(eventhub_tests eventhub_tests)
endif()

file(GLOB_RECURSE ALL_SOURCE_FILES *.cpp *.hpp *.h)

add_custom_target(
        clangformat
        COMMAND /usr/bin/clang-format
        -style=file
        -i
        ${ALL_SOURCE_FILES}
)
