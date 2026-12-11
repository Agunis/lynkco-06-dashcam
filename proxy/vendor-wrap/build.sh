#!/bin/bash
# build.sh — 编 libevsproxy_preload.so（LD_PRELOAD 进厂商 HAL 进程）
#
# 产物包含：StreamHub / ProxyEnumerator / ProxyCamera / ProxyDisplay / DirectBackend
#           + registerAsServiceInternal 拦截器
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
     -I$ROOT/proxy/include -I$ROOT/proxy/src"
FLAGS="-std=c++17 -O2 -fPIC -fno-rtti -Wall -Wno-unused-parameter"

OUT=build
rm -rf $OUT && mkdir -p $OUT/obj

SRCS="$ROOT/proxy/src/StreamHub.cpp $ROOT/proxy/src/ProxyCamera.cpp \
      $ROOT/proxy/src/ProxyEnumerator.cpp $ROOT/proxy/src/ProxyDisplay.cpp \
      $ROOT/proxy/src/DirectBackend.cpp $ROOT/proxy/src/HidlBackend.cpp \
      $ROOT/proxy/src/EvsStateReport.cpp"

for f in $SRCS preload_wrap.cpp; do
    o=$OUT/obj/$(basename "$f" .cpp).o
    echo "  CXX $(basename $f)"
    $CXX $FLAGS $INC -c "$f" -o "$o"
done

# 取出真实的 mangled 名（NDK/平台 ABI 一致时等价于默认值）
SYM=$($BIN/llvm-nm $OUT/obj/preload_wrap.o | awk '$2=="T" && $3 ~ /registerAsServiceInternal/ {print $3}' | head -1)
if [ -z "$SYM" ]; then
    echo "ERROR: 找不到 registerAsServiceInternal 符号" >&2
    exit 1
fi
echo "  real symbol: $SYM"

$CXX $FLAGS $INC -DEVS_REAL_SYMBOL="\"$SYM\"" -c preload_wrap.cpp -o $OUT/obj/preload_wrap.o

# 链接需要车机上的 stub 库（只用来校验符号 + 生成 DT_NEEDED）。
# 车机不在线时用"假 stub"兜底：只保留 SONAME/NEEDED，符号留给运行时解析。
# 前提是这些库在厂商 HAL 进程里本来就加载着（EVS HAL 一定会加载）。
# 兜底链接不会做符号校验，所以会打印 WARNING。
if [ ! -f "$CARLIBS/libhidlbase.so" ]; then
    echo "  WARN: 找不到 $CARLIBS/libhidlbase.so，用假 stub 兜底链接（未做符号校验）"
    echo "        车机在线时可以补：adb pull /system/lib64/libhidlbase.so $CARLIBS/ …"
    CARLIBS=$OUT/fake-stubs
    rm -rf "$CARLIBS" && mkdir -p "$CARLIBS"
    echo 'void __evs_stub(void){}' > "$CARLIBS/s.c"
    $CXX -c "$CARLIBS/s.c" -o "$CARLIBS/s.o"
    for n in android.hardware.automotive.evs@1.0.so libhidlbase.so libutils.so \
             libcutils.so liblog.so libbase.so libbinder.so libc++.so; do
        $BIN/aarch64-linux-android30-clang -shared -nostdlib -Wl,-soname,$n \
            -o "$CARLIBS/$n" "$CARLIBS/s.o"
    done
    UNRESOLVED="-Wl,--unresolved-symbols=ignore-all"
else
    UNRESOLVED=""
fi

$CXX -shared -nostdlib++ -o $OUT/libevsproxy_preload.so $OUT/obj/*.o \
    -L"$CARLIBS" -Wl,-rpath-link,"$CARLIBS" \
    -l:android.hardware.automotive.evs@1.0.so -l:libhidlbase.so \
    -l:libutils.so -l:libcutils.so -l:liblog.so -l:libbase.so -l:libbinder.so -l:libc++.so \
    -L$SYS/usr/lib/aarch64-linux-android/30 -lc -lm -ldl $UNRESOLVED

echo "✅ $OUT/libevsproxy_preload.so"
ls -la $OUT/libevsproxy_preload.so
