# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

# 固件描述、状态接口和小程序发布清单共用一份版本信息。
set(release_file "${CMAKE_CURRENT_SOURCE_DIR}/main/release.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${release_file}")
file(READ "${release_file}" release_info)
string(JSON PROJECT_VER GET "${release_info}" version)
string(JSON frame_build GET "${release_info}" build)
string(JSON frame_hardware GET "${release_info}" hardware)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(LumenFolio)
idf_component_get_property(frame_main main COMPONENT_LIB)
target_compile_definitions(${frame_main} PRIVATE LUMEN_BUILD_TEXT="${frame_build}" LUMEN_HARDWARE="${frame_hardware}")
