#!/bin/bash
# build-surfacetest.sh — 编译离线编码器诊断工具（arm64, API 30）
#
# 产物 tools/build/surfacetest 是**不入库**的二进制（以前把编译产物提交进仓库，评审待办 3
# 一并清掉；`build/` 已被 .gitignore 忽略）。要推车机时先用这个脚本编出来：
#   ./tools/build-surfacetest.sh
#   adb push tools/build/surfacetest /data/local/tmp/ && adb shell /data/local/tmp/surfacetest
#
# 编码器格式定义和 daemon 共用 recorder/videoenc.h，改编码器参数不用改这里。
set -e
cd "$(dirname "$0")"
NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
CXX=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang++

mkdir -p build
$CXX -std=c++17 -O2 -Wall -Wno-unused-parameter -fPIE -pie surfacetest.cpp \
    -o build/surfacetest -lmediandk -landroid
echo "✅ $(pwd)/build/surfacetest"
ls -la build/surfacetest
