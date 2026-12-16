#!/bin/sh
set -eu

# 复用正点原子 YOLOv8 例程的模型、运行库和后处理，同时构建预览和独立验证工具。
archive=${1:?请指定正点原子 10_yolov8/yolov8.zip}
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
sdk=${RK3568_SDK:-"$HOME/rk3568_linux5.10_sdk"}
cxx="$sdk/buildroot/output/rockchip_atk_dlrk3568/host/bin/aarch64-buildroot-linux-gnu-g++"
out=${2:-/tmp/course-selfpath}
out=$(realpath -m "$out")
src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT
mkdir -p "$out/model"
for file in postprocess.cc postprocess.h yolov8.h utils/common.h utils/image_utils.h 3rdparty/rknpu2/include/rknn_api.h; do
    unzip -p "$archive" "yolov8/cpp/$file" > "$src/${file##*/}"
done
unzip -p "$archive" yolov8/model/yolov8.rknn > "$out/model/yolov8n.rknn"
unzip -p "$archive" yolov8/model/coco_80_labels_list.txt > "$out/model/coco_80_labels_list.txt"
unzip -p "$archive" yolov8/cpp/3rdparty/rknpu2/Linux/aarch64/librknnrt.so > "$out/librknnrt.so"
ln -s "$out/librknnrt.so" "$src/librknnrt.so"
cmake -S "$root" -B "$src/build" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_CXX_COMPILER="$cxx" -DCMAKE_BUILD_TYPE=Release \
    -DCOURSE_BUILD_DISPLAY_ONCE=ON -DCOURSE_YOLO_DIR="$src"
cmake --build "$src/build" -j4
cp "$src/build/camera_app" "$src/build/selfpath_yolov8n" "$out/"
