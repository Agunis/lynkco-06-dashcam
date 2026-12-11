#!/system/bin/sh
# 在车机上给 EVS 的 init 配置打补丁（幂等）
RC=/vendor/etc/init/android.hardware.automotive.evs@1.0-service.rc
[ -f "$RC" ] || { echo "RC_NOT_FOUND"; exit 1; }
sed -i 's/ media_rw//g; s/ DAC_OVERRIDE//g' "$RC"
sed -i '/setenv LD_PRELOAD/d' "$RC"
sed -i '/^[[:space:]]*group /s/$/ media_rw/' "$RC"
sed -i '/^[[:space:]]*class /a\    setenv LD_PRELOAD /vendor/lib64/libevsproxy_preload.so' "$RC"
sed -i '/^[[:space:]]*capabilities /s/$/ DAC_OVERRIDE/' "$RC"
cat "$RC"
