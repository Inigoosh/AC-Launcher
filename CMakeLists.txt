cmake_minimum_required(VERSION 3.20)
project(ACLauncher C CXX RC)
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

# dbghelp stand-in: forward every export of dbghelp except SymEnumSymbols
execute_process(COMMAND ${CMAKE_LINKER} /dump /exports C:/Windows/System32/dbghelp.dll OUTPUT_VARIABLE dump COMMAND_ERROR_IS_FATAL ANY)
string(REGEX MATCHALL "\n +[0-9]+ +[0-9A-F]+ +([0-9A-F]+ +)?[A-Za-z_][A-Za-z0-9_]*" rows "${dump}")
set(fwd "#pragma comment(linker, \"/export:SymEnumSymbols=proxy_SymEnumSymbols\")\n")
foreach(row IN LISTS rows)
  string(REGEX MATCH "[A-Za-z_][A-Za-z0-9_]*$" name "${row}")
  if(NOT name STREQUAL "SymEnumSymbols")
    string(APPEND fwd "#pragma comment(linker, \"/export:${name}=dbghelp_wine.${name}\")\n")
  endif()
endforeach()
file(WRITE ${CMAKE_BINARY_DIR}/gen/forwards.h "${fwd}")
add_library(dbghelp SHARED proxy.cpp)
target_include_directories(dbghelp PRIVATE ${CMAKE_BINARY_DIR}/gen)
set_target_properties(dbghelp PROPERTIES RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/proxy)
file(WRITE ${CMAKE_BINARY_DIR}/gen/fix.rc "1 RCDATA \"${CMAKE_BINARY_DIR}/proxy/dbghelp.dll\"\n")
target_sources(ACLauncher PRIVATE ${CMAKE_BINARY_DIR}/gen/fix.rc)
add_dependencies(ACLauncher dbghelp)
target_sources(ACLauncher PRIVATE app.rc)  # the icon
