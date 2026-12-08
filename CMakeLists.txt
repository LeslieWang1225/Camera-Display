cmake_minimum_required(VERSION 3.10)
project(course_camera LANGUAGES CXX)

add_library(course_capture STATIC src/capture/v4l2_capture.cpp)
target_include_directories(course_capture PUBLIC include)
add_executable(camera_app src/main.cpp)
target_link_libraries(camera_app PRIVATE course_capture)
set_target_properties(camera_app course_capture PROPERTIES
    CXX_STANDARD 11
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(camera_app PRIVATE -Wall -Wextra -Wpedantic)
target_compile_options(course_capture PRIVATE -Wall -Wextra -Wpedantic)

option(COURSE_BUILD_DISPLAY_ONCE "Enable RK3568 camera preview" OFF)
if(COURSE_BUILD_DISPLAY_ONCE)
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-sysroot
        OUTPUT_VARIABLE camera_sysroot OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(camera_sysroot)
        find_path(CAMERA_DRM_HEADERS drm.h PATHS "${camera_sysroot}/usr/include/libdrm"
            NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    else()
        find_path(CAMERA_DRM_HEADERS drm.h PATH_SUFFIXES libdrm)
    endif()
    if(NOT CAMERA_DRM_HEADERS)
        message(FATAL_ERROR "libdrm headers were not found in the selected SDK")
    endif()
    add_library(course_preview STATIC src/display/display_preview.cpp)
    target_include_directories(course_preview PUBLIC include PRIVATE "${CAMERA_DRM_HEADERS}")
    target_link_libraries(course_preview PUBLIC course_capture drm rga)
    set_target_properties(course_preview PROPERTIES
        CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_compile_options(course_preview PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(camera_app PRIVATE course_preview)
    target_compile_definitions(camera_app PRIVATE COURSE_WITH_PREVIEW=1)
endif()
