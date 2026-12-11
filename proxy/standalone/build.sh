#!/bin/bash
# build.sh — 编 standalone 版 evs 引擎（独立进程，自己直采相机，替代厂商 HAL）
set -e
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)

NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
BIN=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin
SYS=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/sysroot
CXX=$BIN/aarch64-linux-android30-clang++
CARLIBS=${CARLIBS:-$HOME/.carlibs}

INC="-I$ROOT/hidl/ndk-abi1 -I$ROOT/hidl/gen -I$ROOT/hidl/incs -I$ROOT/hidl/incs/utils \
     -I$ROOT/hidl/incs/cutils -I$ROOT/hidl/incs/log -I$ROOT/hidl/incs/system -I$ROOT/hidl/incs/hwbinder \
     -I$ROOT/proxy/include -I$ROOT/proxy/src -I$ROOT/protocols"
FLAGS="-std=c++17 -O2 -fPIE -fno-rtti -Wall -Wno-unused-parameter"

OUT=build
rm -rf $OUT && mkdir -p $OUT/obj

SRCS="$ROOT/proxy/src/StreamHub.cpp $ROOT/proxy/src/ProxyCamera.cpp \
      $ROOT/proxy/src/ProxyEnumerator.cpp $ROOT/proxy/src/ProxyDisplay.cpp \
      $ROOT/proxy/src/V4l2Camera.cpp $ROOT/proxy/src/V4l2Backend.cpp $ROOT/proxy/src/HidlBackend.cpp \
      $ROOT/proxy/src/EvsStateReport.cpp $ROOT/proxy/src/PreviewShare.cpp $ROOT/proxy/src/BlindShare.cpp $ROOT/proxy/src/main.cpp"

for f in $SRCS; do
    o=$OUT/obj/$(basename "$f" .cpp).o
    echo "  CXX $(basename $f)"
    $CXX $FLAGS $INC -c "$f" -o "$o"
done

if [ ! -f "$CARLIBS/libhidlbase.so" ]; then
    echo "ERROR: 需要 $CARLIBS 里的车机 stub 库（先跑 scripts/pull-carlibs.sh）" >&2
    exit 1
fi

$CXX -pie -o $OUT/evs_proxy_standalone $OUT/obj/*.o \
    -L"$CARLIBS" -Wl,-rpath-link,"$CARLIBS" \
    -l:android.hardware.automotive.evs@1.0.so -l:libhidlbase.so \
    -l:libutils.so -l:libcutils.so -l:liblog.so -l:libbase.so -l:libbinder.so -l:libc++.so \
    -L$SYS/usr/lib/aarch64-linux-android/30 -lc -lm -ldl

echo "✅ $OUT/evs_proxy_standalone"
ls -la $OUT/evs_proxy_standalone
