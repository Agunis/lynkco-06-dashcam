#!/usr/bin/env bash
# 从车机拉"链接用的 stub 库"到 ~/.carlibs（车机在线时跑一次即可）。
#
# 为什么需要：daemon 和代理 .so 链接时要用到车机上的这些库来校验符号、
# 生成 DT_NEEDED。没有它们只能走 ALLOW_FAKE_STUBS=1 的兜底链接（不做符号校验）。
#
# 用法：
#   ./scripts/pull-carlibs.sh            # 默认 adb 里唯一/第一台设备
#   ADB_SERIAL=192.168.1.100:5555 ./scripts/pull-carlibs.sh
set -euo pipefail
DEST=${CARLIBS:-$HOME/.carlibs}
ADB=${ADB:-adb}
if [ -n "${ADB_SERIAL:-}" ]; then ADB="$ADB -s $ADB_SERIAL"; fi

FILES=(
  /system/lib64/android.hardware.automotive.vehicle@2.0.so
  /system/lib64/android.hardware.automotive.evs@1.0.so
  /system/lib64/libhidlbase.so
  /system/lib64/libutils.so
  /system/lib64/libcutils.so
  /system/lib64/libbase.so
  /system/lib64/libbinder.so
  /system/lib64/libc++.so
  /system/lib64/liblog.so
  /system/lib64/libjpeg.so
)

mkdir -p "$DEST"
echo "目标目录：$DEST"
fail=0
for f in "${FILES[@]}"; do
  base=$(basename "$f")
  if [ -f "$DEST/$base" ]; then
    echo "  已存在 $base"
    continue
  fi
  if $ADB pull "$f" "$DEST/$base" >/dev/null 2>&1; then
    echo "  ✅ $base"
  else
    echo "  ❌ 拉取失败：$f" >&2
    fail=$((fail+1))
  fi
done

echo
if [ "$fail" -gt 0 ]; then
  echo "有 $fail 个文件没拉到。若路径不对，先在车机上找："
  echo "  adb shell 'find /vendor/lib64 /system/lib64 -name \"*evs*\" -o -name \"*vehicle*\" -o -name \"libjpeg.so\"'"
  exit 1
fi
echo "全部就绪。现在可以不带 ALLOW_FAKE_STUBS 重新构建："
echo "  cd recorder && ./build.sh"
echo "  ./proxy/vendor-wrap/build.sh"
