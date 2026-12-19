cmake_minimum_required(VERSION 3.22)
project(ue_dumper LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

option(UE_DUMPER_UI "Build the on-screen ImGui panel (Android only)" ON)

add_library(ue_dumper SHARED src/entry.cpp)
target_compile_options(ue_dumper PRIVATE -Wall -Wextra)
find_package(Threads REQUIRED)
target_link_libraries(ue_dumper PRIVATE dl Threads::Threads)

if(ANDROID)
  target_link_libraries(ue_dumper PRIVATE log)
  if(UE_DUMPER_UI)
    include(FetchContent)
    # Needs network access at configure time. Pinned tag; the code uses AddMousePosEvent /
    # AddMouseButtonEvent / ImGuiChildFlags_Border, so use 1.90.x or newer.
    FetchContent_Declare(imgui URL https://github.com/ocornut/imgui/archive/refs/tags/v1.90.9.zip)
    FetchContent_MakeAvailable(imgui)
    target_sources(ue_dumper PRIVATE
      src/ui.cpp
      ${imgui_SOURCE_DIR}/imgui.cpp
      ${imgui_SOURCE_DIR}/imgui_draw.cpp
      ${imgui_SOURCE_DIR}/imgui_tables.cpp
      ${imgui_SOURCE_DIR}/imgui_widgets.cpp
      ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
    target_include_directories(ue_dumper PRIVATE ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_compile_definitions(ue_dumper PRIVATE UE_DUMPER_UI=1 IMGUI_IMPL_OPENGL_ES3=1)
    target_link_libraries(ue_dumper PRIVATE EGL GLESv3 android)
  endif()
endif()
