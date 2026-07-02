# QuantBot — modular algorithmic trading bot (C++17, header-only deps).
#
# Two executables:
#   quantbot — the live/paper trading bot (needs OpenSSL for HTTPS)
#   backtest — offline historical simulation through the same trading
#              pipeline; no network, no OpenSSL required
#
# Dependencies (nlohmann/json, cpp-httplib) are pulled via FetchContent at
# configure time: no vcpkg/conan required. OpenSSL is the one system library
# needed by quantbot; without it the project still builds, but the live bot
# refuses to start since broker APIs are HTTPS-only.

cmake_minimum_required(VERSION 3.16)
project(QuantBot LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# cpp-httplib's own CMake detects OpenSSL and propagates
# CPPHTTPLIB_OPENSSL_SUPPORT through the httplib::httplib target.
FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG        v0.18.3
)

# On Windows, auto-detect an OpenSSL install that ships development files.
# Note: runtime-only distributions ("Light" packages) have no headers/libs
# and are NOT sufficient — FireDaemon.OpenSSL or ShiningLight.OpenSSL.Dev
# are full packages. Must run BEFORE FetchContent_MakeAvailable so httplib's
# own find_package(OpenSSL) sees the hint too.
if(WIN32 AND NOT DEFINED OPENSSL_ROOT_DIR)
  file(GLOB _openssl_candidates
       "C:/Program Files/FireDaemon OpenSSL*"
       "C:/Program Files/OpenSSL-Win64")
  foreach(_cand IN LISTS _openssl_candidates)
    if(EXISTS "${_cand}/include/openssl/ssl.h")
      set(OPENSSL_ROOT_DIR "${_cand}")
      message(STATUS "Using OpenSSL from: ${OPENSSL_ROOT_DIR}")
      break()
    endif()
  endforeach()
endif()

FetchContent_MakeAvailable(nlohmann_json httplib)

# Scalable allocator for the parallel sweep. Measured motivation: after the
# hot-path refactor removed per-tick allocations, the remaining per-EVENT
# ones (trade records, equity-curve growth, reason strings) still serialized
# 28 worker threads on the Windows process heap (N=200 pool wall 1.7s vs
# ~0.3s ideal). mimalloc is linked into the OFFLINE backtest tool only — the
# live bot deliberately stays on the CRT heap (an allocator swap is not a
# risk the trading process needs to take).
set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE)
set(MI_BUILD_TESTS  OFF CACHE BOOL "" FORCE)
set(MI_OVERRIDE     OFF CACHE BOOL "" FORCE)
FetchContent_Declare(mimalloc
  GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
  GIT_TAG        v2.1.7
)
FetchContent_MakeAvailable(mimalloc)

find_package(OpenSSL QUIET)
if(NOT OPENSSL_FOUND)
  message(WARNING
    "OpenSSL not found: quantbot is built WITHOUT HTTPS support and will "
    "refuse to start (the backtest executable is unaffected). Install a "
    "developer package WITH headers (Windows: winget install "
    "FireDaemon.OpenSSL; Linux: libssl-dev) and re-run CMake. Runtime-only "
    "'Light' packages are not sufficient.")
endif()

add_executable(quantbot
  src/main.cpp
  src/Broker.cpp
)

add_executable(backtest
  src/backtest_main.cpp
  src/Backtest.cpp
)

# Offline live-vs-backtest drift auditor; reads logs, never touches the wire.
add_executable(auditor
  src/trade_auditor.cpp
  src/Backtest.cpp
)

# Universe selector + binary bar-cache generator (offline data tooling).
add_executable(cachegen
  src/cachegen.cpp
  src/Backtest.cpp
)

# Parity + benchmark harness for the O(1) incremental indicator engine;
# must pass before the incremental engine may be wired into the pipeline.
add_executable(indverify
  src/indicator_verify.cpp
  src/Backtest.cpp
)

# Synthetic proof for the partial-trim fill model: drives BacktestBroker
# through buy / partial-sell / final-sell and checks the PnL math sums exactly.
add_executable(parttest
  src/partial_trim_test.cpp
  src/Backtest.cpp
)

# Synthetic proof for the short / cover / flip NetPosition matching engine.
add_executable(shorttest
  src/shorting_test.cpp
  src/Backtest.cpp
)

# Offline regime-classifier weight search: parallel grid over the five feature
# weights, ranked by in-sample per-trade Sharpe with a Bonferroni hurdle, the
# final years held out and never touched. Standalone — not part of the live bot.
add_executable(regime_optimizer
  src/regime_optimizer.cpp
  src/Backtest.cpp
)

foreach(tgt IN ITEMS quantbot backtest auditor cachegen indverify parttest shorttest regime_optimizer)
  target_include_directories(${tgt} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(${tgt} PRIVATE nlohmann_json::nlohmann_json)
  if(MSVC)
    target_compile_options(${tgt} PRIVATE /W4 /utf-8)
    target_compile_definitions(${tgt} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  else()
    target_compile_options(${tgt} PRIVATE -Wall -Wextra)
  endif()
endforeach()

# Only the live bot needs HTTP.
target_link_libraries(quantbot PRIVATE httplib::httplib)

# Sweep tool gets the scalable allocator; QB_USE_MIMALLOC turns on the
# global operator new/delete override in backtest_main.cpp.
target_link_libraries(backtest PRIVATE mimalloc-static)
target_compile_definitions(backtest PRIVATE QB_USE_MIMALLOC)

# Drop a starter config next to the binaries so they run out of the box.
add_custom_command(TARGET quantbot POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/config.json
          $<TARGET_FILE_DIR:quantbot>/config.json
)

# Ship the OpenSSL runtime DLLs next to the exe so it runs from anywhere.
if(WIN32 AND OPENSSL_FOUND AND DEFINED OPENSSL_ROOT_DIR)
  file(GLOB _openssl_dlls "${OPENSSL_ROOT_DIR}/bin/*.dll")
  if(_openssl_dlls)
    add_custom_command(TARGET quantbot POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              ${_openssl_dlls} $<TARGET_FILE_DIR:quantbot>)
  endif()
endif()
