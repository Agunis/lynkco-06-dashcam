#!/bin/bash
# build.sh — 回放 App（普通 APK，无需 root / 系统应用）
set -e
cd "$(dirname "$0")"
SDK=$HOME/toolchain/android-sdk
BT=$SDK/build-tools/36.0.0
PLATFORM=$SDK/platforms/android-36/android.jar
JAVA_HOME=$HOME/toolchain/jdk21/Contents/Home
export PATH="$JAVA_HOME/bin:$PATH"

OUT=build
rm -rf $OUT && mkdir -p $OUT/gen $OUT/obj $OUT/apk

echo "[0/4] 同步系统组件到 assets（避免打包旧版本）..."
mkdir -p assets
cp ../recorder/build/dashcamd assets/ 2>/dev/null || echo "  ! 缺少 dashcamd"
cp ../proxy/standalone/build/evs_proxy_standalone assets/ 2>/dev/null || echo "  ! 缺少 evs_proxy_standalone"
cp ../release/files/evs-engine.rc assets/ 2>/dev/null || echo "  ! 缺少 evs-engine.rc"
cp ../release/files/evs-service.rc.orig assets/ 2>/dev/null || echo "  ! 缺少 evs-service.rc.orig"
cp ../release/files/dashcamd.rc assets/ 2>/dev/null || echo "  ! 缺少 dashcamd.rc"
rm -f assets/feishu-bot.gz
cp ../feishu-bot/bin/feishu-bot-android-arm64 assets/feishu-bot 2>/dev/null || echo "  ! 缺少 feishu-bot（可选：没有它就没有远程访问）"
ls -l assets/

echo "[0.5/4] 编译热点辅助 dex（root 侧 app_process 调 startTethering）..."
mkdir -p $OUT/tether
javac --release 8 -nowarn -cp "$PLATFORM" -d $OUT/tether tools/DashcamTether.java
rm -rf $OUT/tetherdex && mkdir -p $OUT/tetherdex
$BT/d8 --lib "$PLATFORM" --min-api 26 --output $OUT/tetherdex $(find $OUT/tether -name '*.class')
cp $OUT/tetherdex/classes.dex assets/tether.dex
ls -l assets/tether.dex

echo "[0.6/4] 编译 Flyme 插件 SDK 桩（只用于编译/给 R8 当 lib，不进 APK）..."
rm -rf $OUT/stub && mkdir -p $OUT/stub/classes $OUT/stub/jar
javac --release 11 -nowarn -cp "$PLATFORM" -d $OUT/stub/classes $(find stub -name '*.java')
"$JAVA_HOME/bin/jar" cf $OUT/stub/jar/flyme-plugin-stub.jar -C $OUT/stub/classes .
ls -l $OUT/stub/jar/flyme-plugin-stub.jar

echo "[1/4] aapt2 资源..."
$BT/aapt2 compile --dir res -o $OUT/res.zip
$BT/aapt2 link -o $OUT/apk/base.apk -I $PLATFORM --manifest AndroidManifest.xml \
    -A assets $OUT/res.zip --java $OUT/gen

echo "[2/4] javac..."
find src -name "*.java" > $OUT/sources.txt
LIBS=$(ls libs/*.jar | tr '\n' ':')
javac -source 11 -target 11 -nowarn \
    -classpath "$PLATFORM:$OUT/gen:$LIBS:$OUT/stub/jar/flyme-plugin-stub.jar" \
    -d $OUT/obj @$OUT/sources.txt

echo "[3/4] R8（压缩 + 混淆）..."
$JAVA_HOME/bin/java -cp $BT/lib/d8.jar com.android.tools.r8.R8 \
    --release --min-api 29 --lib $PLATFORM --lib $OUT/stub/jar/flyme-plugin-stub.jar \
    --pg-conf proguard-rules.pro --pg-conf libs/m3-proguard.txt --output $OUT/apk/ \
    $(find $OUT/obj -name "*.class") libs/*.jar 2>&1 | grep -vE "^Warning|^Info" | head -5

echo "[4/4] 打包签名..."
cp $OUT/apk/base.apk $OUT/app.apk
( cd $OUT/apk && zip -q -j ../app.apk classes.dex )
$BT/zipalign -f -p 4 $OUT/app.apk $OUT/app-aligned.apk
# 签名：
#   有 keys/platform.{pk8,x509.pem} 就用 AOSP 平台证书（能拿 WRITE_SECURE_SETTINGS /
#   TETHER_PRIVILEGED 这些 signature 级权限）；
#   没有就退回自带的 release.keystore（功能不变，只是那两个系统开关会报缺权限）。
KS=$(pwd)/release.keystore
PK8=$(cd .. && pwd)/keys/platform.pk8
PEM=$(cd .. && pwd)/keys/platform.x509.pem
if [ -f "$PK8" ] && [ -f "$PEM" ]; then
    echo "  [sign] 平台证书：$PEM"
    SIGN_ARGS="--key $PK8 --cert $PEM"
else
    echo "  [sign] release.keystore（未找到 keys/platform.*）"
    # 仓库里不带签名密钥：用自己的 keystore
    #   export DASHCAM_KS=~/my.keystore DASHCAM_KS_PASS=... DASHCAM_KEY_PASS=...
    KS="${DASHCAM_KS:-$KS}"
    if [ ! -f "$KS" ]; then
        echo "ERROR: 没有签名密钥。把 keys/platform.{pk8,x509.pem} 放到仓库上一级，" >&2
        echo "       或 export DASHCAM_KS=<keystore> DASHCAM_KS_PASS=... DASHCAM_KEY_PASS=..." >&2
        exit 1
    fi
    SIGN_ARGS="--ks $KS --ks-pass env:DASHCAM_KS_PASS --key-pass env:DASHCAM_KEY_PASS"
fi
$BT/apksigner sign $SIGN_ARGS --out $OUT/dashcam_viewer.apk $OUT/app-aligned.apk
echo "✅ $(pwd)/$OUT/dashcam_viewer.apk"
ls -la $OUT/dashcam_viewer.apk
