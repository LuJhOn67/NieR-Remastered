cmake_minimum_required(VERSION 3.20)
project(nier_engine CXX)

# NieR Recomp engine: loads into NieRAutomata.exe as dinput8.dll and replaces the Hw rendering layer
# (Hw::cGraphicDeviceDx11 / cGraphicContextDx11 / cComputeContextDx11) step by step. Backend: DX12 first.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")   # static CRT, no extra DLLs next to the game

add_library(dinput8 SHARED
  src/main.cpp
  src/log.cpp
  src/game.cpp
  src/hooks.cpp
  src/draws.cpp
  src/textures.cpp
  src/buffers.cpp
  src/detour.cpp
  src/passes.cpp
  src/shaders.cpp
  src/state.cpp
  src/dynamic.cpp
  src/fixedstate.cpp
  src/bindings.cpp
  src/dx12.cpp
  src/frame.cpp
  src/preview.cpp
  src/occlusion.cpp
  src/tables.cpp
  src/drawpath.cpp
  src/dinput8.def
)

target_compile_definitions(dinput8 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(dinput8 PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dinput8 PRIVATE d3d12 dxgi)
set_target_properties(dinput8 PROPERTIES OUTPUT_NAME "dinput8")

# Self-check (no game, no GPU: frame fences run on WARP): build\parsers_test.exe
add_executable(parsers_test tests/parsers_test.cpp tests/tables_test.cpp tests/shaders_test.cpp src/frame.cpp src/preview.cpp src/occlusion.cpp src/log.cpp src/tables.cpp
  src/drawpath.cpp src/shaders.cpp src/detour.cpp)
target_compile_options(parsers_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(parsers_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(parsers_test PRIVATE d3d11 d3d12 dxgi d3dcompiler)

# Self-check of the copy worker (needs a DX12 adapter): build\dx12_test.exe
get_target_property(engine_sources dinput8 SOURCES)
list(FILTER engine_sources EXCLUDE REGEX "main\\.cpp$|\\.def$")
add_executable(dx12_test tests/dx12_test.cpp ${engine_sources})
target_compile_options(dx12_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(dx12_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(dx12_test PRIVATE d3d11 d3d12 dxgi d3dcompiler)
