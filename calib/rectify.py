#!/usr/bin/env python3
"""用原厂 KB 内参把一路 1280x800 鱼眼帧重投影成指定视锥的针孔图。

用法：
  python3 rectify.py --ch right --in a.jpg --out r.png --hfov 90 --yaw 0 --pitch 0 --roll 0
  python3 rectify.py --ch right --in a.jpg --out grid.png --grid     # 叠加经纬网格看直线
"""
import argparse
import os

import cv2
import numpy as np

import kb

HERE = os.path.dirname(os.path.abspath(__file__))
LENS = os.path.join(HERE, "vendor", "cal", "SViewCamLens.txt")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ch", default="right", choices=list(kb.CAM_INDEX))
    ap.add_argument("--in", dest="inp", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--w", type=int, default=760)
    ap.add_argument("--h", type=int, default=475)
    ap.add_argument("--hfov", type=float, default=90.0)
    ap.add_argument("--yaw", type=float, default=0.0)
    ap.add_argument("--pitch", type=float, default=0.0)
    ap.add_argument("--roll", type=float, default=0.0)
    ap.add_argument("--aspect", type=float, default=None,
                    help="<1 压扁垂直视场")
    ap.add_argument("--proj", default="pinhole", choices=["pinhole", "cyl"],
                    help="pinhole=透视（直线直，边缘拉伸大）；cyl=柱面（横竖都直，视场保留更多）")
    ap.add_argument("--grid", action="store_true", help="叠加 10° 经纬网格")
    a = ap.parse_args()

    cams = kb.parse_lens(LENS)
    cam = cams[f"{a.ch}_srv_camera"]

    img = cv2.imread(a.inp)
    if img is None:
        raise SystemExit(f"读不到 {a.inp}")
    if img.shape[:2] != (cam.height, cam.width):
        img = cv2.resize(img, (cam.width, cam.height), interpolation=cv2.INTER_AREA)

    sx, sy, valid = kb.build_lut(cam, a.w, a.h, a.hfov, a.yaw, a.pitch, a.roll,
                                 a.aspect, proj=a.proj)
    out = cv2.remap(img, sx, sy, interpolation=cv2.INTER_LINEAR,
                    borderMode=cv2.BORDER_CONSTANT, borderValue=(0, 0, 0))
    out[~valid] = (0, 0, 40)

    if a.grid:
        out = draw_grid(out, a.w, a.h, a.hfov, cam, a)

    cv2.imwrite(a.out, out)
    cov = 100.0 * valid.mean()
    print(f"{a.out}: {a.w}x{a.h} hfov={a.hfov} yaw={a.yaw} pitch={a.pitch} "
          f"roll={a.roll} aspect={a.aspect} 有效像素={cov:.1f}%")


def draw_grid(out, w, h, hfov, cam, a):
    """把相机坐标系里的等角度线投到输出图上，直不直一眼可见。"""
    g = out.copy()
    f = 0.5 * w / np.tan(np.radians(hfov) / 2)
    # 水平线：仰角固定，方位角扫
    for elev in range(-60, 61, 10):
        pts = []
        for az in np.linspace(-89, 89, 180):
            d = np.array([np.sin(np.radians(az)) * np.cos(np.radians(elev)),
                          np.sin(np.radians(elev)),
                          np.cos(np.radians(az)) * np.cos(np.radians(elev))])
            R = kb.euler_to_R(np.radians(a.yaw), np.radians(a.pitch), np.radians(a.roll))
            d = R.T @ d
            u = d[0] / d[2] * f + w / 2
            v = d[1] / d[2] * f + h / 2
            if 0 <= u < w and 0 <= v < h and d[2] > 0:
                pts.append((u, v))
        if len(pts) > 1:
            cv2.polylines(g, [np.array(pts, np.int32)], False, (0, 255, 0), 1,
                          cv2.LINE_AA)
    for az in range(-80, 81, 10):
        pts = []
        for elev in np.linspace(-89, 89, 180):
            d = np.array([np.sin(np.radians(az)) * np.cos(np.radians(elev)),
                          np.sin(np.radians(elev)),
                          np.cos(np.radians(az)) * np.cos(np.radians(elev))])
            R = kb.euler_to_R(np.radians(a.yaw), np.radians(a.pitch), np.radians(a.roll))
            d = R.T @ d
            u = d[0] / d[2] * f + w / 2
            v = d[1] / d[2] * f + h / 2
            if 0 <= u < w and 0 <= v < h and d[2] > 0:
                pts.append((u, v))
        if len(pts) > 1:
            cv2.polylines(g, [np.array(pts, np.int32)], False, (0, 200, 255), 1,
                          cv2.LINE_AA)
    return g


if __name__ == "__main__":
    main()
