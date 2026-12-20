cmake_minimum_required(VERSION 3.13)
project(rk3568_camera LANGUAGES CXX)

set(RKNN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/rknn")
configure_file("${RKNN_DIR}/lib/aarch64/librknnrt.so" librknnrt.so COPYONLY)
configure_file(model/yolov8n.rknn model/yolov8n.rknn COPYONLY)
configure_file(model/coco_80_labels_list.txt model/coco_80_labels_list.txt COPYONLY)

# 图形和显示依赖来自板端 SDK。
execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-sysroot
    OUTPUT_VARIABLE sysroot OUTPUT_STRIP_TRAILING_WHITESPACE)
set(headers "${sysroot}/usr/include")
if(NOT sysroot OR NOT EXISTS "${headers}/qt5/QtGui/QGuiApplication")
    message(FATAL_ERROR "The target SDK must provide Qt 5 Gui")
endif()

set(aiq "${headers}/rkaiq")
if(NOT EXISTS "${aiq}/uAPI2/rk_aiq_user_api2_sysctl.h" OR
   NOT EXISTS "${aiq}/uAPI2/rk_aiq_user_api2_ae.h" OR
   NOT EXISTS "${sysroot}/usr/lib/librkaiq.so")
    message(FATAL_ERROR "The target SDK must provide RKAIQ uAPI2 and librkaiq.so")
endif()

find_package(Threads REQUIRED)
add_executable(camera_app
    src/main.cpp
    src/stop_event.cpp
    src/camera/media_controller.cpp
    src/camera/aiq_manager.cpp
    src/capture/v4l2_capture.cpp
    src/display/display_preview.cpp
    src/display/drm_display.cpp
    src/display/frame_processor.cpp
    src/display/osd_renderer.cpp
    src/inference/yolo_detector.cpp
    src/ui/camera_ui.cpp
    src/inference/yolo_decoder.cpp
)
set_target_properties(camera_app PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    POSITION_INDEPENDENT_CODE ON
    BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN"
)
target_compile_options(camera_app PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(camera_app PRIVATE src "${RKNN_DIR}/include")
target_include_directories(camera_app SYSTEM PRIVATE
    "${aiq}" "${aiq}/uAPI2" "${aiq}/xcore" "${aiq}/algos" "${aiq}/common"
    "${aiq}/iq_parser" "${aiq}/iq_parser_v2"
    "${headers}/libdrm" "${headers}/qt5" "${headers}/qt5/QtCore" "${headers}/qt5/QtGui")
target_link_libraries(camera_app PRIVATE
    Threads::Threads Qt5Gui Qt5Core drm rga rkaiq "${CMAKE_CURRENT_BINARY_DIR}/librknnrt.so")
