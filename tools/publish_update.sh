#!/bin/bash
# publish_update.sh — 把 APK 发布成"自动更新"目录（放到群晖 NAS 的 web 目录即可）
#
# 用法：
#   ./tools/publish_update.sh 四路记录仪_1.1.1.apk http://192.168.1.2:5000/dashcam/
#   ./tools/publish_update.sh 四路记录仪_1.1.1.apk <url> "支持多行更新说明，\n 换行"
#
# 第三个参数是"更新说明"，会写进 version.json 的 notes 字段，
# App 的「发现新版本」弹窗会原样显示（支持 \n 换行）。
#
# 产出（在当前目录的 dist_update/ 下）：
#   dashcam_<versionName>.apk
#   version.json      ← App 拉这个文件判断有没有新版本
set -e
APK="$1"
BASE="$2"
NOTES="${3:-}"
if [ -z "$APK" ] || [ ! -f "$APK" ]; then
  echo "用法: $0 <apk> <base-url>"; exit 1
fi
if [ -z "$BASE" ]; then
  echo "用法: $0 <apk> <base-url>   例: http://192.168.1.2:5000/dashcam/"; exit 1
fi
[ "${BASE: -1}" = "/" ] || BASE="$BASE/"

SDK=$HOME/toolchain/android-sdk
AAPT2=$SDK/build-tools/36.0.0/aapt2
VER=$("$AAPT2" dump badging "$APK" 2>/dev/null | sed -n "s/.*versionName='\([^']*\)'.*/\1/p" | head -1)
CODE=$("$AAPT2" dump badging "$APK" 2>/dev/null | sed -n "s/.*versionCode='\([^']*\)'.*/\1/p" | head -1)
SHA=$(shasum -a 256 "$APK" | awk '{print $1}')
mkdir -p dist_update
NAME="dashcam_${VER}.apk"
cp "$APK" "dist_update/$NAME"
cat > dist_update/version.json <<JSON
{
  "versionName": "${VER}",
  "versionCode": ${CODE},
  "apk": "${NAME}",
  "sha256": "${SHA}",
  "notes": "${NOTES:-四路记录仪 ${VER}}"
}
JSON
# 追加/更新版本历史（versions.json）：version.json 只留"当前最新"，历史全在这里
python3 - "$VER" "$CODE" "$NAME" "$SHA" "${NOTES:-四路记录仪 ${VER}}" <<'PYEOF'
import json, os, sys, time
ver, code, apk, sha, notes = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5]
path = "dist_update/versions.json"
try:
    hist = json.load(open(path, encoding="utf-8"))
    if isinstance(hist, dict):
        hist = hist.get("versions", [])
except Exception:
    hist = []
hist = [h for h in hist if int(h.get("versionCode", 0)) != code]
hist.append({
    "versionName": ver,
    "versionCode": code,
    "apk": apk,
    "sha256": sha,
    "notes": notes,
    "publishedAt": time.strftime("%Y-%m-%d %H:%M:%S"),
})
hist.sort(key=lambda h: int(h.get("versionCode", 0)), reverse=True)
json.dump({"latest": ver, "versions": hist}, open(path, "w", encoding="utf-8"),
          ensure_ascii=False, indent=2)
print("版本历史：%d 条（最新 %s）" % (len(hist), ver))
PYEOF

echo "已生成 dist_update/："
ls -l dist_update/
echo
echo "把这俩文件放到群晖的 web 目录（例如 /volume1/web/dashcam/），"
echo "然后在 App 里：设置 → 工具 → 自动更新 → 地址 = ${BASE}version.json"
