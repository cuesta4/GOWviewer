cmake_minimum_required(VERSION 3.30)

project(GowTextureViewer VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)

set(BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
set(BUILD_DX11 OFF CACHE BOOL "" FORCE)
set(BUILD_DX12 OFF CACHE BOOL "" FORCE)
set(BC_USE_OPENMP OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    directxtex
    URL https://github.com/microsoft/DirectXTex/archive/refs/tags/may2026.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(directxtex)

FetchContent_Declare(
    imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.8.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(imgui)

set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    zlib
    URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(zlib)

add_library(gow_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
)
target_include_directories(gow_imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(gow_imgui PUBLIC d3d11 dxgi)
target_compile_definitions(gow_imgui PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

add_library(gowtex_core STATIC
    src/core/catalog.cpp
    src/core/dump.cpp
    src/core/gnf.cpp
    src/core/metadata_output.cpp
)
target_include_directories(gowtex_core PUBLIC src)
target_include_directories(gowtex_core PRIVATE ${zlib_BINARY_DIR} ${zlib_SOURCE_DIR})
target_link_libraries(gowtex_core PUBLIC DirectXTex windowscodecs ole32 shell32)
target_link_libraries(gowtex_core PRIVATE zlibstatic)
target_compile_definitions(gowtex_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(gowtex_core PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

add_executable(gowtex src/cli/main.cpp)
target_link_libraries(gowtex PRIVATE gowtex_core)
if(MSVC)
    target_compile_options(gowtex PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

add_executable(gow_texture_viewer WIN32 src/gui/main.cpp)
set_target_properties(gow_texture_viewer PROPERTIES OUTPUT_NAME "GOW Texture Viewer")
target_link_libraries(gow_texture_viewer PRIVATE gowtex_core gow_imgui d3d11 dxgi comdlg32)
if(MSVC)
    target_compile_options(gow_texture_viewer PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

enable_testing()
add_executable(gowtex_tests tests/core_tests.cpp)
target_link_libraries(gowtex_tests PRIVATE gowtex_core)
add_test(NAME core_tests COMMAND gowtex_tests)
add_test(NAME cli_help COMMAND gowtex --help)
add_test(NAME cli_help_alias COMMAND gowtex -help)
add_test(NAME cli_dump_help COMMAND gowtex dump --help)
add_test(NAME cli_dump_requires_wad COMMAND gowtex dump --all --output nowhere)
set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "Every dump requires --wad")
set_tests_properties(cli_dump_help PROPERTIES PASS_REGULAR_EXPRESSION "--wad <relative-wad>")
set_tests_properties(cli_dump_requires_wad PROPERTIES WILL_FAIL TRUE)
