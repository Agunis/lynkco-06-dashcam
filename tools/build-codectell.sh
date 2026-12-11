#!/bin/bash
# 编译 codectell（arm64, API 30）。产物在 tools/build/，不入库。
set -e
cd "$(dirname "$0")"
NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
CXX=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang++
mkdir -p build
$CXX -std=c++17 -O2 -Wall -fPIE -pie codectell.cpp -o build/codectell -lmediandk
echo "✅ $(pwd)/build/codectell"
