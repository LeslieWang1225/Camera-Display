#!/bin/sh
set -eu

project_dir=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
# 使用板端 SDK 的 AArch64 工具链，默认在源码目录外构建。
sdk=${RK3568_SDK:-"$HOME/rk3568_linux5.10_sdk"}
build_dir=${1:-/tmp/course-camera-build}
compiler="$sdk/buildroot/output/rockchip_atk_dlrk3568/host/bin/aarch64-buildroot-linux-gnu-g++"
if [ ! -x "$compiler" ]; then
    printf '找不到交叉编译器：%s\n' "$compiler" >&2
    exit 1
fi

# 交叉构建的正式程序同时启用采集和预览。
cmake -S "$project_dir" -B "$build_dir" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_CXX_COMPILER="$compiler" -DCMAKE_BUILD_TYPE=Release \
    -DCOURSE_BUILD_DISPLAY_ONCE=ON
cmake --build "$build_dir"
