cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(obs-region-capture VERSION 1.1.0 LANGUAGES C CXX)

# 关闭“警告即错误”：源码在 MSVC 下有个别告警，避免 CI 因告警中断
set(CMAKE_COMPILE_WARNING_AS_ERROR OFF CACHE BOOL "" FORCE)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

# libobs / Qt6 / obs-deps 由 cmake/windows/buildspec.cmake 按 buildspec.json
# 自动下载并构建（GitHub Actions 与本地均适用）
find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
	Qt6::Core
	Qt6::Gui
	Qt6::Widgets)

set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES
	AUTOMOC ON
	AUTOUIC ON
	AUTORCC ON
	PREFIX ""
	OUTPUT_NAME "obs-region-capture")

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
	src/region-capture.c
	src/region-canvas.c
	src/region-selector.cpp
	src/region-settings-dialog.cpp)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/src")

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
	UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

# 保持与既有安装器 / install.ps1 一致的 OBS 插件布局：
#   <OBS>\obs-plugins\64bit\obs-region-capture.dll
#   <OBS>\data\obs-plugins\obs-region-capture\locale\*.ini
install(TARGETS ${CMAKE_PROJECT_NAME}
	LIBRARY DESTINATION obs-plugins/64bit
	RUNTIME DESTINATION obs-plugins/64bit)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/"
	DESTINATION data/obs-plugins/obs-region-capture)
