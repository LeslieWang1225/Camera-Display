#!/bin/sh
set -eu

serial=${1:?用法：deploy.sh ADB设备序列号 [编译目录]}
target=/tmp/course-camera
stage=$target/.deploy-$$
out=${2:-/tmp/camera-yolo-build}

board() { "${ADB:-adb}" -s "$serial" "$@"; }

set -- "$out/camera_app" "$out/librknnrt.so" "$out/model/yolov8n.rknn" "$out/model/coco_80_labels_list.txt"
for file do
    test -s "$file" || { echo "缺少 $file" >&2; exit 1; }
done
model=$(board shell 'tr -d "\000\r\n" </sys/firmware/devicetree/base/model')
test "$model" = "Alientek ATK-DLRK3568 Board" || { echo "设备型号不匹配：$model" >&2; exit 1; }

# 全部上传成功后再替换，最后更新主程序。
board shell "mkdir -p $target/model && mkdir $stage"
trap 'board shell "rm -rf $stage"' EXIT
board push "$@" "$stage/"
board shell "cd $stage && chmod 755 camera_app &&
    mv yolov8n.rknn coco_80_labels_list.txt ../model/ &&
    mv librknnrt.so .. && mv camera_app .."
echo "已部署到 $target/camera_app"
