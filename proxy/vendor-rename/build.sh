#!/bin/bash
# build.sh — 编译 LD_PRELOAD 改名 shim（arm64, API 30, 平台 __1 ABI）
#
# 两遍编译：
#   1) 先编出 .so，用 llvm-nm 取出 registerAsServiceInternal 的真实 mangled 名
#   2) 用 -DEVS_REAL_SYMBOL 再编一次，保证 dlsym 能找到 libhidlbase 里的实现
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)

NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
BIN=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin
CXX=$BIN/aarch64-linux-android30-clang++

INC="-I$ROOT/hidl/ndk-abi1 -I$ROOT/hidl/gen -I$ROOT/hidl/incs -I$ROOT/hidl/incs/utils \
     -I$ROOT/hidl/incs/cutils -I$ROOT/hidl/incs/log -I$ROOT/hidl/incs/system -I$ROOT/hidl/incs/hwbinder"
FLAGS="-std=c++17 -O2 -fPIC -shared -fno-rtti -Wall -Wno-unused-parameter"

OUT=${1:-build/libevsrename.so}
mkdir -p "$(dirname "$OUT")"

$CXX $FLAGS $INC preload_rename.cpp -o /tmp/_rename_stage.so -llog
SYM=$($BIN/llvm-nm -D /tmp/_rename_stage.so | awk '$2=="T" && $3 ~ /registerAsServiceInternal/ {print $3}' | head -1)
if [ -z "$SYM" ]; then
    echo "ERROR: 找不到 registerAsServiceInternal 符号" >&2
    exit 1
fi
echo "  real symbol: $SYM"
$CXX $FLAGS $INC -DEVS_REAL_SYMBOL="\"$SYM\"" preload_rename.cpp -o "$OUT" -llog
echo "✅ $OUT"
