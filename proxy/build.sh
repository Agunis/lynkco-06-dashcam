#!/bin/bash
# build.sh — 用 NDK 交叉编译 evs_proxy（arm64, API 30）
#
# 说明：
#   * 只做编译（-c）到 obj/，链接放到车上做（需要 /system/lib64 里的
#     libhidlbase / libhidlbinder / libandroid.hardware.automotive.evs@1.0 等桩库）
#   * 头文件全部随仓库携带（hidl/gen + hidl/incs），不依赖 AOSP 源码树
set -e
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)

NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
CXX=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang++

INC="-I$ROOT/hidl/ndk-abi1 -I$ROOT/hidl/gen -I$ROOT/hidl/incs -I$ROOT/hidl/incs/utils -I$ROOT/hidl/incs/cutils -I$ROOT/hidl/incs/log -I$ROOT/hidl/incs/system -I$ROOT/hidl/incs/hwbinder -Isrc -Iinclude -I$ROOT/protocols"
FLAGS="-std=c++17 -O2 -fPIC -fno-rtti -Wall -Wno-unused-parameter"

mkdir -p obj
for f in src/*.cpp; do
    obj=obj/$(basename "$f" .cpp).o
    echo "  CXX $f"
    $CXX $FLAGS $INC -c "$f" -o "$obj"
done

echo "✅ objects in $(pwd)/obj ($(ls obj | wc -l | tr -d ' ') files)"
