cmake_minimum_required(VERSION 3.10)
project(course_camera LANGUAGES CXX)

# 采集库可独立构建，供命令行程序和预览共用。
add_library(course_capture STATIC src/v4l2_capture.cpp)
target_include_directories(course_capture PUBLIC inc)
add_executable(camera_app src/main.cpp)
target_link_libraries(camera_app PRIVATE course_capture)
set_target_properties(camera_app course_capture PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(camera_app PRIVATE -Wall -Wextra -Wpedantic)
target_compile_options(course_capture PRIVATE -Wall -Wextra -Wpedantic)

option(COURSE_BUILD_DISPLAY_ONCE "Enable RK3568 camera preview" OFF)
if(COURSE_BUILD_DISPLAY_ONCE)
    # 交叉编译时，从编译器的 sysroot 查找板端 libdrm 头文件。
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
    # 离屏绘框对照，按需构建。
    add_executable(osd_rect_bench EXCLUDE_FROM_ALL tools/osd_rect_bench.cpp)
    target_include_directories(osd_rect_bench PRIVATE src "${CAMERA_DRM_HEADERS}")
    target_compile_features(osd_rect_bench PRIVATE cxx_std_17)
    target_link_libraries(osd_rect_bench PRIVATE drm rga cairo)

    find_package(Threads REQUIRED)
    add_library(course_preview STATIC src/display_preview.cpp)
    target_include_directories(course_preview PUBLIC inc PRIVATE "${CAMERA_DRM_HEADERS}")
    target_link_libraries(course_preview PUBLIC course_capture drm rga PRIVATE Threads::Threads cairo)
    set_target_properties(course_preview PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_compile_options(course_preview PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(camera_app PRIVATE course_preview)
    # 只在链接预览库的构建中启用预览入口。
    target_compile_definitions(camera_app PRIVATE COURSE_WITH_PREVIEW=1)
endif()

if(COURSE_BUILD_DISPLAY_ONCE AND COURSE_YOLO_DIR)
    add_library(course_yolo STATIC src/yolo_detector.cpp "${COURSE_YOLO_DIR}/postprocess.cc")
    target_include_directories(course_yolo PUBLIC src PRIVATE "${COURSE_YOLO_DIR}")
    target_compile_features(course_yolo PUBLIC cxx_std_17)
    target_link_libraries(course_yolo PUBLIC course_capture PRIVATE
        "${COURSE_YOLO_DIR}/librknnrt.so" rga Threads::Threads)
    target_compile_definitions(course_preview PUBLIC COURSE_WITH_YOLO)
    target_link_libraries(course_preview PRIVATE course_yolo)
    add_executable(selfpath_yolov8n tools/selfpath_yolov8n.cpp)
    target_link_libraries(selfpath_yolov8n PRIVATE course_yolo)
    set_target_properties(camera_app selfpath_yolov8n PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN")
endif()
