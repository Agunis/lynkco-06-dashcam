# 四大组件不能被改名（清单里按名字引用）
-keep class com.dashcam.viewer.MainActivity { *; }
-keep class com.dashcam.viewer.SettingsActivity { *; }
-keep class com.dashcam.viewer.PlayerActivity { *; }
-keep class com.dashcam.viewer.RecordsActivity { *; }
-keep class com.dashcam.viewer.TimelineView { *; }
-keep class com.dashcam.viewer.PreviewActivity { *; }
-keep class com.dashcam.viewer.LivePreviewActivity { *; }
-keep class com.dashcam.viewer.MosaicView { *; }
-keep class com.dashcam.viewer.CoreService { *; }
-keep class com.dashcam.viewer.OverlayService { *; }
-keep class com.dashcam.viewer.BlindSpotService { *; }
-keep class com.dashcam.viewer.BootReceiver { *; }
-keep class com.dashcam.viewer.StatusBarActionReceiver { *; }
-keep class com.dashcam.viewer.SystemUiReadyReceiver { *; }
# 状态栏插件：只在清单里被引用，且 SystemUI 插件宿主会按名字反射实例化 + 读 @Requires 注解
-keep class com.dashcam.viewer.plugin.** { *; }
-keepattributes *Annotation*,RuntimeVisibleAnnotations,AnnotationDefault
-dontwarn com.flyme.**

# 其余类允许混淆（Adb / Installer / Integrity / Remote / Storage / Thumbnails）
-repackageclasses ''
-allowaccessmodification
-dontwarn **
