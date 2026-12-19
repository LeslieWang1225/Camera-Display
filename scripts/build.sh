#!/bin/sh
set -eu

# 本机构建配置
sdk="$HOME/rk3568_linux5.10_sdk"
out=/tmp/camera-yolo-build
jobs=24

cxx="$sdk/buildroot/output/rockchip_atk_dlrk3568/host/bin/aarch64-buildroot-linux-gnu-g++"
root=$(dirname "$0")/..

cmake -S "$root" -B "$out" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_CXX_COMPILER="$cxx"
cmake --build "$out" -j"$jobs"
