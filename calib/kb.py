#!/usr/bin/env python3
"""Kannala-Brandt (OpenCV fisheye) 模型 + 虚拟相机重投影。

原厂标定来自车机 /persist/calibration/navi/evs/evsrenderengine/avm/cal/SViewCamLens.txt
（`calib_type: "OpenCV"`，4 个 k 系数 + 1280x800 ⇒ 就是 cv::fisheye 的 KB 模型）。

只依赖 numpy；读写图用 cv2 也行，但本文件不 import。
"""
import math
import re
from dataclasses import dataclass

import numpy as np

CAM_NAMES = ["front_srv_camera", "left_srv_camera", "right_srv_camera", "rear_srv_camera"]
# 实车映射（见 STATUS.md 硬事实 #5）：cam0=后 cam1=右 cam2=左 cam3=前
CAM_INDEX = {"front": 3, "left": 2, "right": 1, "rear": 0}


@dataclass
class FisheyeCam:
    name: str
    fx: float
    fy: float
    cx: float
    cy: float
    k1: float
    k2: float
    k3: float
    k4: float
    width: int
    height: int

    # ---- KB 多项式 ----
    def theta_d(self, theta):
        t2 = theta * theta
        return theta * (1.0 + t2 * (self.k1 + t2 * (self.k2 + t2 * (self.k3 + t2 * self.k4))))

    def dtheta_ddtheta(self, theta):
        """d(θd)/dθ，用于牛顿法反解。"""
        t2 = theta * theta
        return (1.0
                + 3.0 * self.k1 * t2
                + 5.0 * self.k2 * t2 * t2
                + 7.0 * self.k3 * t2 * t2 * t2
                + 9.0 * self.k4 * t2 * t2 * t2 * t2)

    def solve_theta(self, r_d, iters=8):
        """r_d → θ（牛顿法，θ 单调区间内收敛很快）。"""
        theta = np.clip(r_d, 1e-9, None).astype(np.float64)
        # 初始值：θ≈r_d（等距近似），再牛顿迭代
        for _ in range(iters):
            f = self.theta_d(theta) - r_d
            fp = self.dtheta_ddtheta(theta)
            fp = np.where(np.abs(fp) < 1e-9, 1e-9, fp)
            theta = theta - f / fp
            theta = np.clip(theta, 1e-4, math.pi)
        return theta

    def pixel_to_ray(self, u, v):
        """像素 → 单位方向向量（相机坐标系，z 轴为光轴）。"""
        xd = (np.asarray(u, np.float64) - self.cx) / self.fx
        yd = (np.asarray(v, np.float64) - self.cy) / self.fy
        r_d = np.hypot(xd, yd)
        theta = self.solve_theta(r_d)
        r = np.tan(theta)
        scale = np.where(r_d < 1e-9, 0.0, r / np.maximum(r_d, 1e-9))
        x = xd * scale
        y = yd * scale
        z = np.ones_like(x)
        n = np.sqrt(x * x + y * y + z * z)
        return np.stack([x / n, y / n, z / n], axis=-1)

    def ray_to_pixel(self, rays):
        """单位方向向量 → 像素坐标。返回 (u, v, valid)。"""
        rays = np.asarray(rays, np.float64)
        x, y, z = rays[..., 0], rays[..., 1], rays[..., 2]
        r = np.hypot(x, y)
        theta = np.arctan2(r, z)
        r_d = self.theta_d(theta)
        scale = np.where(r < 1e-12, 0.0, r_d / np.maximum(r, 1e-12))
        u = self.fx * x * scale + self.cx
        v = self.fy * y * scale + self.cy
        valid = (z > 0) & (theta < math.radians(110))  # 超出 110° 视为外推区
        return u, v, valid


def parse_lens(path):
    """解析 SViewCamLens.txt → {name: FisheyeCam}"""
    txt = open(path, encoding="utf-8", errors="replace").read()
    cams = {}
    for block in re.finditer(r"cam_param\s*\{(.*?)\}", txt, re.S):
        body = block.group(1)
        d = {}
        for k, v in re.findall(r"(\w+)\s*:\s*(\"[^\"]*\"|[-+0-9.eE]+|[A-Za-z_]\w*)", body):
            d[k] = v.strip('"')
        cams[d["name"]] = FisheyeCam(
            name=d["name"],
            fx=float(d["fx"]), fy=float(d["fy"]),
            cx=float(d["cx"]), cy=float(d["cy"]),
            k1=float(d["k1"]), k2=float(d["k2"]),
            k3=float(d["k3"]), k4=float(d["k4"]),
            width=int(d["width"]), height=int(d["height"]),
        )
    return cams


# ---------------- 虚拟相机 ----------------

def euler_to_R(yaw, pitch, roll):
    """标准相机约定 R = Rz(roll)·Ry(yaw)·Rx(pitch)（弧度）。

    yaw   = 绕相机 Y 轴横扫（正=向右看）
    pitch = 绕相机 X 轴俯仰（负=抬头，和 dashcamd 里 blind_pitch 一致）
    roll  = 绕光轴滚转（正=画面顺时针转）
    """
    cy, sy = math.cos(yaw), math.sin(yaw)
    cp, sp = math.cos(pitch), math.sin(pitch)
    cr, sr = math.cos(roll), math.sin(roll)
    Rz = np.array([[cr, -sr, 0], [sr, cr, 0], [0, 0, 1]])
    Ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    Rx = np.array([[1, 0, 0], [0, cp, -sp], [0, sp, cp]])
    return Rz @ Ry @ Rx


def virtual_rays(w, h, hfov_deg, yaw_deg=0.0, pitch_deg=0.0, roll_deg=0.0, aspect=None,
                 proj="pinhole"):
    """生成虚拟针孔相机每个像素的方向向量（相机坐标系下）。

    aspect: 垂直方向额外压缩系数（1.0=方形像素；<1 表示把垂直视场压扁，更像后视镜）
    """
    f = 0.5 * w / math.tan(math.radians(hfov_deg) / 2)
    fy = f if aspect is None else f / aspect
    us = np.arange(w, dtype=np.float64) + 0.5
    vs = np.arange(h, dtype=np.float64) + 0.5
    uu, vv = np.meshgrid(us, vs)
    a = (uu - w * 0.5) / f
    b = (vv - h * 0.5) / fy
    if proj == "cyl":
        # 柱面：水平方向按角度展开（横线保持直），垂直方向按 tan 的余弦修正
        x = np.tan(a)
        y = b / np.cos(a)
        z = np.ones_like(x)
    else:
        x, y, z = a, b, np.ones_like(a)
    rays = np.stack([x, y, z], axis=-1)
    rays /= np.linalg.norm(rays, axis=-1, keepdims=True)
    R = euler_to_R(math.radians(yaw_deg), math.radians(pitch_deg), math.radians(roll_deg))
    # 虚拟相机的朝向相对物理相机：p_cam = R @ p_virtual
    return rays @ R.T


def build_lut(cam: FisheyeCam, w, h, hfov_deg, yaw=0.0, pitch=0.0, roll=0.0, aspect=None,
              proj="pinhole"):
    """输出像素坐标 (sx, sy) 浮点 LUT + 有效掩码。"""
    rays = virtual_rays(w, h, hfov_deg, yaw, pitch, roll, aspect, proj=proj)
    sx, sy, valid = cam.ray_to_pixel(rays)
    valid &= (sx >= 0) & (sx <= cam.width - 1) & (sy >= 0) & (sy <= cam.height - 1)
    return sx.astype(np.float32), sy.astype(np.float32), valid
