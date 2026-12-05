# SPDX-License-Identifier: GPL-2.0-only
# nekodrop-radio-rtl: the Realtek RTL8852BE / RTL8852CE radio daemon.
#
# The card is driven through devourer, the same user-mode PCIe backend
# winawdl/radio uses; the frozen hardware abstraction (src/rtl_hw.h) keeps
# every devourer type out of the daemon and the station.  The Wi-Fi station
# reuses iwxradio's WifiStation (join, WPA2/WPA3, TAP bridge) through
# StaDevice, exactly as mtradio does.
cmake_minimum_required(VERSION 3.20)

# devourer only picks the vcpkg toolchain when it is the top-level project.
if(WIN32 AND NOT DEFINED CMAKE_TOOLCHAIN_FILE AND NOT "$ENV{VCPKG_ROOT}" STREQUAL "")
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
endif()

project(rtlradio CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(_CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)

set(RTL_DEFS WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(RTL_OPTS /W3 /EHsc -Wno-address-of-packed-member -Wno-unused-function -Wno-microsoft-anon-tag)
else()
    set(RTL_OPTS /W4 /permissive- /utf-8 /wd4005 /EHsc)
endif()

# third_party\winawdl is fetched by scripts\fetch-deps.ps1 (pinned there).
set(WINAWDL_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/winawdl" CACHE PATH "winawdl source root")
set(IWX_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../iwxradio/src")
set(MT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../mtradio/src")
set(WINAWDL_RADIO "${WINAWDL_ROOT}/radio")

if(NOT EXISTS "${WINAWDL_ROOT}/upstream/devourer/CMakeLists.txt")
    message(FATAL_ERROR
        "winawdl sources missing at ${WINAWDL_ROOT}: run scripts\\fetch-deps.ps1 first.")
endif()
if(NOT EXISTS "${WINAWDL_ROOT}/driver/regproxy/regproxy_ioctl.h")
    message(FATAL_ERROR
        "winawdl's register proxy headers missing at ${WINAWDL_ROOT}/driver/regproxy.")
endif()

# Same dependency and chip selection as winawdl/radio/CMakeLists.txt: only the
# Kestrel 8852B/8852C PCIe transport is compiled, through the register proxy.
foreach(chip JAGUAR1 8814 JAGUAR2_8822B JAGUAR2_8821C JAGUAR3_8822C
             JAGUAR3_8822E 8733B)
    set(DEVOURER_${chip} OFF CACHE BOOL "" FORCE)
endforeach()
set(DEVOURER_KESTREL_8852B ON CACHE BOOL "" FORCE)
set(DEVOURER_KESTREL_8852C ON CACHE BOOL "" FORCE)
set(DEVOURER_PCIE ON CACHE BOOL "" FORCE)
set(DEVOURER_REGPROXY_INCLUDE_DIR "${WINAWDL_ROOT}/driver/regproxy"
    CACHE PATH "" FORCE)
add_subdirectory("${WINAWDL_ROOT}/upstream/devourer" devourer EXCLUDE_FROM_ALL)

# The shared station core from iwxradio (join, WPA2/WPA3, TAP bridge).
add_library(rtl_stashared STATIC
    ${IWX_SRC}/wifi_sta.cpp
    ${IWX_SRC}/tap.cpp
    ${IWX_SRC}/crypto.cpp
    ${IWX_SRC}/wpa3.cpp
)
target_include_directories(rtl_stashared PUBLIC ${IWX_SRC})
target_compile_definitions(rtl_stashared PRIVATE ${RTL_DEFS})
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_compile_options(rtl_stashared PRIVATE ${RTL_OPTS})
else()
    target_compile_options(rtl_stashared PRIVATE /W3 /EHsc /wd4005 /utf-8)
endif()
target_link_libraries(rtl_stashared PUBLIC bcrypt setupapi)

# The frozen-contract devourer adapter (rtl_hw_devourer.cpp, Agent Anti).
add_library(rtl_hw STATIC src/rtl_hw_devourer.cpp)
target_include_directories(rtl_hw
    PUBLIC src
    PRIVATE
        "${WINAWDL_ROOT}/upstream/devourer/src"
        "${WINAWDL_ROOT}/driver/regproxy"
)
target_compile_definitions(rtl_hw PRIVATE ${RTL_DEFS} DEVOURER_HAVE_PCIE=1)
target_compile_options(rtl_hw PRIVATE ${RTL_OPTS})
target_link_libraries(rtl_hw PUBLIC devourer)
# The host-side RTL station (rtl_station.cpp, Agent Cursor): StaDevice for
# iwxradio's WifiStation, with mtradio's host CCMP.
add_library(rtl_sta STATIC
    src/rtl_station.cpp
    ${MT_SRC}/ccmp.cpp
)
target_include_directories(rtl_sta PUBLIC src ${IWX_SRC} ${MT_SRC})
target_compile_definitions(rtl_sta PRIVATE ${RTL_DEFS})
target_compile_options(rtl_sta PRIVATE ${RTL_OPTS})
target_link_libraries(rtl_sta PUBLIC rtl_stashared bcrypt)

# The daemon itself: winawdl's radio pipe and block-ack helpers, plus the
# TDD AWDL + 5 GHz station scheduler.
add_executable(nekodrop-radio-rtl src/radio_rtl_main.cpp)
target_include_directories(nekodrop-radio-rtl PRIVATE
    src
    ${MT_SRC}
    ${IWX_SRC}
    ${WINAWDL_RADIO}
)
target_compile_definitions(nekodrop-radio-rtl PRIVATE ${RTL_DEFS})
target_compile_options(nekodrop-radio-rtl PRIVATE ${RTL_OPTS})
target_link_libraries(nekodrop-radio-rtl PRIVATE
    rtl_sta
    rtl_hw
    rtl_stashared
    devourer
    winmm
    advapi32
    bcrypt
    setupapi
)
