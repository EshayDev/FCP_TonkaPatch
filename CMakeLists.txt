cmake_minimum_required(VERSION 3.28)

# spdlog's cmake_minimum_required(VERSION 3.10) is the binding constraint
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)

project(FCP_TonkaPatch
    LANGUAGES CXX RC
    VERSION 0.1.0
)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "FCP_TonkaPatch requires 64-bit Windows")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(TONKAPATCH_WERROR "Treat warnings as errors" OFF)

include(cmake/deps/safetyhook.cmake)
include(cmake/deps/mINI.cmake)
include(cmake/deps/spdlog.cmake)

# ---- Generated version info -------------------------------------------------

set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file(src/resources/plugin_info.hpp.in "${GENERATED_DIR}/plugin_info.hpp" @ONLY)
set(PLUGIN_NAME "${PROJECT_NAME}")
configure_file(src/resources/version.rc.in "${GENERATED_DIR}/${PLUGIN_NAME}.rc" @ONLY)

# ---- Plugin -----------------------------------------------------------------

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp")
add_library(${PROJECT_NAME} SHARED ${SOURCES} "${GENERATED_DIR}/${PROJECT_NAME}.rc")
set_target_properties(${PROJECT_NAME} PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF PREFIX "" SUFFIX ".asi")
target_include_directories(${PROJECT_NAME} PRIVATE src "${GENERATED_DIR}")
target_compile_definitions(${PROJECT_NAME} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX SPDLOG_WCHAR_FILENAMES UNICODE _UNICODE)
target_compile_options(${PROJECT_NAME} PRIVATE /W4 $<$<BOOL:${TONKAPATCH_WERROR}>:/WX>)
target_link_options(${PROJECT_NAME} PRIVATE /ENTRY:patch_dll_entry)
target_link_libraries(${PROJECT_NAME} PRIVATE safetyhook mINI spdlog::spdlog_header_only dxgi d3d11 user32 advapi32 comctl32 gdi32)

set(config "${PROJECT_NAME}.ini")
add_custom_target(copy_config
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/${config}"
            "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/${config}")
add_dependencies(${PROJECT_NAME} copy_config)
install(FILES "$<TARGET_FILE:${PROJECT_NAME}>" "${config}" LICENSE DESTINATION .)
install(DIRECTORY licenses DESTINATION .)
