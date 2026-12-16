#!/bin/sh
set -eu

serial=${1:?用法：deploy_rk3568.sh ADB设备序列号 [编译目录]}
build_dir=${2:-/tmp/course-camera-build}
adb_bin=${ADB:-adb}
target=/tmp/course-camera
program="$build_dir/camera_app"
test -x "$program"

# 读取设备树型号，确认 ADB 序列号对应目标开发板。
model=$("$adb_bin" -s "$serial" shell 'tr -d "\000\r\n" </sys/firmware/devicetree/base/model')
if [ "$model" != "Alientek ATK-DLRK3568 Board" ]; then
    printf '设备型号不匹配：%s\n' "$model" >&2
    exit 1
fi

# 推理版随程序部署配套模型、标签和运行库。
if [ -f "$build_dir/librknnrt.so" ]; then
    "$adb_bin" -s "$serial" shell "mkdir -p $target/model"
    "$adb_bin" -s "$serial" push "$build_dir/model/yolov8n.rknn" "$build_dir/model/coco_80_labels_list.txt" "$target/model/"
    "$adb_bin" -s "$serial" push "$build_dir/librknnrt.so" "$target/"
fi

# 先上传到独立临时文件，成功后再替换。
staged=$("$adb_bin" -s "$serial" shell "mkdir -p $target && mktemp $target/camera_app.XXXXXX" | tr -d '\r\n')
case "$staged" in
    "$target"/camera_app.??????) ;;
    *) printf '板端临时文件路径异常\n' >&2; exit 1 ;;
esac
case "$staged" in
    *[!a-zA-Z0-9_./-]*) exit 1 ;;
esac
# 中途失败时清理暂存文件。
trap '"$adb_bin" -s "$serial" shell "rm -f $staged" >/dev/null 2>&1 || true' EXIT
"$adb_bin" -s "$serial" push "$program" "$staged"
"$adb_bin" -s "$serial" shell "chmod 755 $staged && mv -f $staged $target/camera_app"
printf '已部署到 %s/camera_app\n' "$target"
