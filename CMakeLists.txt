cmake_minimum_required(VERSION 3.20)
project(HudClient C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
include(FetchContent)
FetchContent_Declare(minhook GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git GIT_TAG v1.3.3)
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.90.9)
FetchContent_MakeAvailable(minhook imgui)

add_library(hud SHARED src/dllmain.cpp
  ${minhook_SOURCE_DIR}/src/buffer.c ${minhook_SOURCE_DIR}/src/hook.c
  ${minhook_SOURCE_DIR}/src/trampoline.c ${minhook_SOURCE_DIR}/src/hde/hde64.c
  ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(hud PRIVATE ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends
  ${minhook_SOURCE_DIR}/include ${minhook_SOURCE_DIR}/src)
target_link_libraries(hud PRIVATE d3d11 dxgi iphlpapi ws2_32)
set_target_properties(hud PROPERTIES OUTPUT_NAME "hud")

add_executable(injector WIN32 src/injector.cpp)
target_link_libraries(injector PRIVATE user32 gdi32 advapi32 shell32 comdlg32)
