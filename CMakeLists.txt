cmake_minimum_required(VERSION 3.24)
project(NextDLNAPlayer VERSION 1.0.0 LANGUAGES CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "NextDLNAPlayer must be built on Windows with the Windows 10/11 SDK.")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Use LLVM clang++ and scripts/build.ps1 to build this project.")
endif()
message(STATUS "C++ compiler: ${CMAKE_CXX_COMPILER}")
message(STATUS "Resource compiler: ${CMAKE_RC_COMPILER}")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_library(NextDLNACommon STATIC
    src/common/Common.cpp
    src/common/Xml.cpp
    src/common/Common.h
)
target_include_directories(NextDLNACommon PUBLIC src/common)
target_compile_definitions(NextDLNACommon PUBLIC
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    WINVER=0x0A00 _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000000
)
target_link_libraries(NextDLNACommon PUBLIC
    ws2_32 shlwapi xmllite ole32 shell32 user32
)

add_executable(NextDLNAPlayer WIN32
    src/player/main.cpp
    src/player/PlayerWindow.cpp
    src/player/PlayerWindow.h
    src/player/MediaEnginePlayer.cpp
    src/player/MediaEnginePlayer.h
    src/player/DlnaRenderer.cpp
    src/player/DlnaRenderer.h
    resources/player.rc
)
target_include_directories(NextDLNAPlayer PRIVATE resources)
target_link_libraries(NextDLNAPlayer PRIVATE
    NextDLNACommon d3d11 dxgi mfplat mfuuid shcore comctl32 iphlpapi
)

add_executable(NextDLNASettings WIN32
    src/settings/main.cpp
    resources/settings.rc
)
target_include_directories(NextDLNASettings PRIVATE resources)
target_link_libraries(NextDLNASettings PRIVATE NextDLNACommon comctl32)

add_executable(NextDLNAPlayerService
    src/service/main.cpp
)
target_link_libraries(NextDLNAPlayerService PRIVATE NextDLNACommon wtsapi32 userenv advapi32)

foreach(target NextDLNACommon NextDLNAPlayer NextDLNASettings NextDLNAPlayerService)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endforeach()


install(TARGETS NextDLNAPlayer NextDLNASettings NextDLNAPlayerService RUNTIME DESTINATION .)
install(FILES scripts/install.ps1 scripts/uninstall.ps1 DESTINATION .)
