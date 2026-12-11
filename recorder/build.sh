#!/bin/bash
# build.sh — 编译四路记录仪守护进程（arm64, API 30）
set -e
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)
NDK=${NDK:-$HOME/toolchain/android-sdk/ndk/28.2.13676358}
BIN=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin
SYS=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/sysroot
CXX=$BIN/aarch64-linux-android30-clang++
CARLIBS=${CARLIBS:-$HOME/.carlibs}

INC="-Ijpeg-inc -I$ROOT/hidl/ndk-abi1 -I$ROOT/hidl/gen -I$ROOT/hidl/incs -I$ROOT/hidl/incs/utils \
     -I$ROOT/hidl/incs/cutils -I$ROOT/hidl/incs/log -I$ROOT/hidl/incs/system -I$ROOT/hidl/incs/hwbinder"
FLAGS="-std=c++17 -O2 -fPIE -pie -fno-rtti -Wall -Wno-unused-parameter"

# 版本号：只用于**排障** —— /status 的 ver= 行、App 诊断页显示，以及判断"老二进制有没有 ver 字段"。
# 注意组件新旧（要不要点「一键启用」）判定看的是**字节数**（Installer.componentStale 比
# dsz= 和 APK 里 asset 的大小），不是这个号；所以递增它不会让车机多弹更新提示，
# 但出问题时能一眼看出车上跑的是哪一版。约定：daemon 有实质改动就 +1，和改动放同一个提交。
FLAGS="$FLAGS -DDASHCAM_VER=\"1.7.22\""
echo "  version: 1.7.22"

mkdir -p build
# 车机上的 VHAL 客户端库（原生读属性用）；没拷到就退回 fork cmd 轮询
VHAL_LIB="$CARLIBS/android.hardware.automotive.vehicle@2.0.so"
if [ -f "$VHAL_LIB" ]; then
  FLAGS="$FLAGS -DHAVE_VHAL"
  VHAL_LINK="-l:android.hardware.automotive.vehicle@2.0.so"
else
  # 没有这个库时编出来的 daemon 会**丢掉转向补盲和下电检测**，
  # 而且源码里有些 VHAL 调用没被 #ifdef 包住，会直接编译失败。
  # 以前是静默降级，差点把"没有 VHAL 的 stable"发出去 —— 现在直接拦住。
  #
  # 车机不在线时，可以显式打开 ALLOW_FAKE_STUBS=1：
  # 用"只有 SONAME 的假 stub + 忽略未定义符号"链接，DT_NEEDED 与原版一致、
  # 符号留给运行时从车机库解析。**不做符号校验，产物必须实车验证。**
  if [ "${ALLOW_FAKE_STUBS:-0}" != "1" ]; then
    echo "ERROR: 缺少 VHAL stub 库：$VHAL_LIB" >&2
    echo "       编出来的 daemon 会没有转向补盲/下电检测，不能用于发布。" >&2
    echo "       车机在线时补齐（一次性，放在 ~/.carlibs）：" >&2
    echo "         adb pull /vendor/lib64/android.hardware.automotive.vehicle@2.0.so $CARLIBS/" >&2
    echo "       还需要：libhidlbase/libutils/libcutils/liblog/libbase/libbinder/libc++" >&2
    echo "               android.hardware.automotive.evs@1.0/libjpeg" >&2
    echo "       没有车机时可用：ALLOW_FAKE_STUBS=1 ./build.sh （产物需实车验证）" >&2
    exit 1
  fi
  echo "WARN: ALLOW_FAKE_STUBS=1，用假 stub 链接（未做符号校验）" >&2
  CARLIBS=$PWD/build/fake-stubs
  rm -rf "$CARLIBS" && mkdir -p "$CARLIBS"
  echo 'void __stub(void){}' > "$CARLIBS/s.c"
  FSTUB_CC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang
  $FSTUB_CC -c "$CARLIBS/s.c" -o "$CARLIBS/s.o"
  for n in android.hardware.automotive.evs@1.0.so android.hardware.automotive.vehicle@2.0.so \
           libhidlbase.so libutils.so libcutils.so liblog.so libbase.so libbinder.so \
           libc++.so libjpeg.so; do
      $FSTUB_CC -shared -nostdlib -Wl,-soname,$n -o "$CARLIBS/$n" "$CARLIBS/s.o"
  done
  FAKE_UNRESOLVED="-Wl,--unresolved-symbols=ignore-all"
  FLAGS="$FLAGS -DHAVE_VHAL"
  VHAL_LINK="-l:android.hardware.automotive.vehicle@2.0.so"
fi
$CXX $FLAGS $INC dashcamd.cpp watermark.cpp initsvc.cpp sysprobe.cpp qrcodegen.c -o build/dashcamd -nostdlib++ \
    -L"$CARLIBS" -Wl,-rpath-link,"$CARLIBS" \
    -l:android.hardware.automotive.evs@1.0.so -l:libhidlbase.so -l:libutils.so \
    -l:libcutils.so -l:liblog.so -l:libbase.so -l:libbinder.so -l:libc++.so \
    -lmediandk -l:libjpeg.so $VHAL_LINK \
    -L$SYS/usr/lib/aarch64-linux-android/30 -lc -lm -ldl ${FAKE_UNRESOLVED:-}
echo "✅ $(pwd)/build/dashcamd"
ls -la build/dashcamd
