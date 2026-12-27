cmake_minimum_required(VERSION 3.20)
project(ACLauncher C CXX)
file(WRITE ${CMAKE_BINARY_DIR}/gen/miniz_export.h "#pragma once\n#define MINIZ_EXPORT\n")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
cmake_policy(SET CMP0091 NEW)
add_executable(ACLauncher WIN32 main.cpp
  miniz/miniz.c miniz/miniz_tdef.c miniz/miniz_tinfl.c miniz/miniz_zip.c
  imgui/imgui.cpp imgui/imgui_draw.cpp imgui/imgui_tables.cpp imgui/imgui_widgets.cpp
  imgui/backends/imgui_impl_win32.cpp imgui/backends/imgui_impl_dx11.cpp)
target_include_directories(ACLauncher PRIVATE imgui imgui/backends miniz ${CMAKE_BINARY_DIR}/gen)
target_compile_definitions(ACLauncher PRIVATE UNICODE _UNICODE)
target_link_libraries(ACLauncher PRIVATE d3d11 d3dcompiler shell32 ole32)
