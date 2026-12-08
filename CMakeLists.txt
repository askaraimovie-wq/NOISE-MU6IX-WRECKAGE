cmake_minimum_required(VERSION 3.20)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" WRECKAGE_VER_STRING)
string(STRIP "${WRECKAGE_VER_STRING}" WRECKAGE_VER_STRING)
string(REPLACE "." ";" VER_LIST "${WRECKAGE_VER_STRING}")
list(GET VER_LIST 0 WRECKAGE_VER_MAJOR)
list(GET VER_LIST 1 WRECKAGE_VER_MINOR)
list(GET VER_LIST 2 WRECKAGE_VER_PATCH)

cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "" FORCE)

if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS deployment version")
endif()

project(NoiseMu6ixWreckage VERSION ${WRECKAGE_VER_STRING} LANGUAGES C CXX)
if(APPLE)
    enable_language(OBJC OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

configure_file("${CMAKE_CURRENT_SOURCE_DIR}/resource/version.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h" @ONLY)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_CXXLIBS OFF CACHE BOOL "" FORCE)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(INSTALL_MANPAGES OFF CACHE BOOL "" FORCE)
set(INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(INSTALL_PKGCONFIG_MODULES OFF CACHE BOOL "" FORCE)
set(WITH_OGG OFF CACHE BOOL "" FORCE)
set(ENABLE_MULTITHREADING OFF CACHE BOOL "" FORCE)
if(APPLE)
    set(WITH_ASM OFF CACHE BOOL "" FORCE)
    set(WITH_AVX OFF CACHE BOOL "" FORCE)
endif()
add_subdirectory(third_party/flac EXCLUDE_FROM_ALL)

set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
set(SMTG_ADD_VST3_PLUGINS_SAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_ADD_VST3_HOSTING_SAMPLES OFF CACHE BOOL "" FORCE)
if(NOT DEFINED SMTG_ADD_VST3_UTILITIES)
    set(SMTG_ADD_VST3_UTILITIES ON CACHE BOOL "" FORCE)
endif()
set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
set(vst3sdk_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst3sdk")
add_subdirectory(${vst3sdk_SOURCE_DIR} ${PROJECT_BINARY_DIR}/vst3sdk EXCLUDE_FROM_ALL)
smtg_enable_vst3_sdk()

set(WRECKAGE_SOURCES
    src/vst3/wreckage_factory.cpp
    src/vst3/wreckage_processor.cpp
    src/vst3/wreckage_controller.cpp
)
if(WIN32)
    list(APPEND WRECKAGE_SOURCES src/vst3/wreckage_view_win.cpp)
elseif(APPLE)
    list(APPEND WRECKAGE_SOURCES src/vst3/wreckage_view_mac.mm)
    set_source_files_properties(src/vst3/wreckage_view_mac.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
endif()

function(wreckage_configure_target TARGET_NAME IS_CREATOR OUTPUT_BASENAME)
    smtg_add_vst3plugin(${TARGET_NAME} ${WRECKAGE_SOURCES})
    set_target_properties(${TARGET_NAME} PROPERTIES OUTPUT_NAME "${OUTPUT_BASENAME}")
    target_include_directories(${TARGET_NAME} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/core"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/vst3"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flac/include"
    )
    target_compile_definitions(${TARGET_NAME} PRIVATE
        WRECKAGE_USE_FLAC=1
        FLAC__NO_DLL=1
        WRECKAGE_CREATOR=${IS_CREATOR}
    )
    target_link_libraries(${TARGET_NAME} PRIVATE
        sdk
        FLAC::FLAC
    )
    if(MSVC)
        target_compile_options(${TARGET_NAME} PRIVATE /utf-8)
    endif()
    if(WIN32)
        target_compile_definitions(${TARGET_NAME} PRIVATE UNICODE _UNICODE NOMINMAX)
        target_link_libraries(${TARGET_NAME} PRIVATE
            legacy_stdio_definitions d2d1 dwrite ole32 shell32 comdlg32 uuid shlwapi user32 gdi32
        )
    elseif(APPLE)
        smtg_target_set_bundle(${TARGET_NAME}
            BUNDLE_IDENTIFIER "studio.noisemu6ix.wreckage"
            COMPANY_NAME "Noise Mu6ix Studio"
        )
        target_link_libraries(${TARGET_NAME} PRIVATE
            "-framework Cocoa"
            "-framework CoreGraphics"
            "-framework UniformTypeIdentifiers"
        )
    endif()
endfunction()

# Commercial Player (Windows & macOS)
wreckage_configure_target(WRECKAGE 0 "WRECKAGE")

# Creator Edition (Windows ONLY)
if(WIN32)
    wreckage_configure_target(WRECKAGE_Creator 1 "WRECKAGE Creator")
endif()
