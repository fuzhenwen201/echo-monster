#!/usr/bin/env python3
"""回声小怪兽外壳参数化模型 (build123d)

尺寸依据: 07-外壳与结构.md
  整机约 66(宽) x 92(高,不含耳) x 38(厚) mm, 含耳高约 115mm
  屏幕模组 36.2x51.8, 显示区 30.6x40.8; 电池仓内腔 52x36x12
  喇叭 31x28x15; SG90 舵机耳轴在头顶两侧
坐标: X=宽(0..66), Y=高(0=底..92=顶), Z=厚(前壳 z=0 向后;
      后壳为本地坐标 z=0 开口面..24 背面, 合拢时全局 z=14..38)
输出: front_shell / back_shell / ear / blush_diffuser / halo_diffuser
      各 .stl + .step (导光嵌件各打印 2 只)
注意: 原型首版, 打印前按实物卡尺复核屏幕/PCB/舵机位置; 公差单边 0.3mm。

2026-12-28 补强 (设计评审 D1/D2/D3):
  - 氛围灯出光口: 腮红窗 x2 + 底座光晕窗 x2 (配半透导光嵌件或留空)
  - 聆听灯窗: 硬连线录音指示 LED 小窗 (麦克风声孔下方) + MIC 凹刻
  - 静音滑动开关标识: 槽两端 ON/MUTE 凹刻 + 触感凸点/凸杠 + 红色填漆槽
  - KEY 标识: 电源环凹刻 + KEY 凹刻 (附 RESET/BOOT 的 R/B 凹刻)
  灯位为推断坐标 (见下方 LED_* 参数), PCB layout 定版时须按此对位,
  或改参数重跑; 详见 README-打印说明.md「对位不确定项」。
"""
from build123d import *
import os

OUT = os.path.dirname(os.path.abspath(__file__))

# ---- 参数 (mm) ----
W, H, D = 66.0, 92.0, 38.0        # 整机宽/高/厚
WALL = 2.0                        # 壁厚
FRONT_D = 14.0                    # 前壳深度
BACK_D = D - FRONT_D              # 后壳深度 24
R_OUT = 6.0                       # 外棱圆角
SCREEN_W, SCREEN_H = 36.2, 51.8   # 屏幕模组
VIEW_W, VIEW_H = 30.6 + 1.0, 40.8 + 1.0   # 脸窗 = 显示区 + 每边0.5
SCREEN_CY = 62.0                  # 屏幕中心高度 (距底)
BAT_W, BAT_H, BAT_D = 52.0, 36.0, 12.0    # 电池仓内腔
EAR_X = 18.0                      # 耳轴距中心
SCREW_INSET = 6.0                 # 螺丝柱距边
MARK_DEPTH = 0.6                  # 凹刻标识深度 (FDM 可辨下限, 建议填漆)

# ---- 灯光/声孔对位参数 (壳体坐标, PCB layout 须照此摆器件) ----
# WS2812B x4 推断分配 (设计师建议 2+2): 腮红=情绪色, 底座光晕=状态
# 5050 灯珠 (5x5) 中心须与窗中心同轴, 灯珠朝前 (+Z 反向, 即朝壳外)
BLUSH_CENTERS = [(9.0, 56.0), (57.0, 56.0)]    # 腮红窗中心 (脸窗两侧)
BLUSH_W, BLUSH_H = 7.0, 14.0                    # 腮红窗 竖胶囊 宽x高
HALO_CENTERS = [(21.0, 5.5), (45.0, 5.5)]       # 底座光晕窗中心 (下巴下方)
HALO_W, HALO_H = 14.0, 3.5                      # 光晕窗 横胶囊 宽x高
DIFFUSER_CLEAR = 0.4                            # 导光嵌件与窗的单边间隙合计
DIFFUSER_T = 1.8                                # 导光嵌件厚度 (壁厚2.0, 微凹)
MIC_HOLE = (57.0, 44.0)                         # 麦克风声孔中心 Ø1.5
LISTEN_LED = (57.0, 38.0)                       # 硬连线聆听 LED 窗中心
LISTEN_D = 2.5                                  # 聆听灯窗直径 (φ2-3 取 2.5)
# 静音滑动开关 (后壳本地坐标): 右侧壁 x=W, 槽中心 y/z, 槽长(沿Y)x宽(沿Z)
MUTE_SLOT_Y, MUTE_SLOT_Z = 30.0, 12.0
MUTE_SLOT_L, MUTE_SLOT_W = 12.0, 4.0
MUTE_AT_TOP = False   # 约定: 拨杆向上=ON(听), 向下=MUTE; PCB 接线须与此一致,
                      # 若开关实际接法相反, 改此开关或对调 PCB 丝印/接线
KEY_POS = (53.0, 8.0)                           # KEY 按键孔中心 (后壳本地)

def capsule(w, h, thickness):
    """XY 平面胶囊棱柱, 沿 Z 居中拉伸 thickness; w/h 为总宽/总高"""
    if w >= h:
        r, d = h / 2, (w - h) / 2
        body = Box(w - h, h, thickness)
        for sx in (-d, d):
            body += Pos(sx, 0, 0) * Cylinder(radius=r, height=thickness)
    else:
        r, d = w / 2, (h - w) / 2
        body = Box(w, h - w, thickness)
        for sy in (-d, d):
            body += Pos(0, sy, 0) * Cylinder(radius=r, height=thickness)
    return body

def annulus(r_out, r_in, thickness):
    """XY 平面圆环棱柱 (凹刻环用), 沿 Z 居中"""
    return Cylinder(radius=r_out, height=thickness) - \
           Cylinder(radius=r_in, height=thickness + 0.2)

def text_solid(text, font_size, thickness=MARK_DEPTH + 1.0):
    """凹刻文字实体: XY 平面居中, 沿 +Z 拉伸 thickness。
    依赖系统默认字体, 换机重跑字形/宽度可能微变, 打印前目视复核。"""
    sketch = Text(text, font_size=font_size,
                  align=(Align.CENTER, Align.CENTER))
    return extrude(sketch, amount=thickness)

def rounded_shell(depth, open_at_back=True):
    """外形圆角盒, 内部挖空; open_at_back=True 时背面开口(前壳), 否则正面开口(后壳)"""
    body = Pos(W/2, H/2, depth/2) * Box(W, H, depth)
    body = fillet(body.edges().filter_by(Axis.Z), radius=R_OUT)
    # 内腔
    z0 = WALL if open_at_back else -1.0
    z1 = depth + 1.0 if open_at_back else depth - WALL
    cavity = Pos(W/2, H/2, (z0+z1)/2) * Box(W-2*WALL, H-2*WALL, z1-z0)
    return body - cavity

def front_shell():
    s = rounded_shell(FRONT_D, open_at_back=True)
    # 脸窗
    s -= Pos(W/2, SCREEN_CY, FRONT_D/2) * Box(VIEW_W, VIEW_H, FRONT_D+2)
    # 屏幕限位台阶: 窗后一圈托边 (内侧凸台框, 托住模组边缘)
    frame_outer = Pos(W/2, SCREEN_CY, WALL+1.0) * Box(SCREEN_W+4, SCREEN_H+4, 2.0)
    frame_inner = Pos(W/2, SCREEN_CY, WALL+1.0) * Box(SCREEN_W+0.6, SCREEN_H+0.6, 2.2)
    s += frame_outer - frame_inner
    # 喇叭孔阵列 (下巴, 5x4, Ø1.5)
    for i in range(5):
        for j in range(4):
            s -= Pos(W/2 + (i-2)*5.0, 14.0 + j*5.0, FRONT_D/2) * \
                 Rot(90, 0, 0) * Cylinder(radius=0.75, height=FRONT_D+2)
    # 腮红出光窗 x2 (竖胶囊, 只穿前壁; 窗外缘距屏幕托边框 0.4mm)
    # 内侧不做导光座: 导光嵌件与窗齐平嵌入 (blush_diffuser), 或留空/贴膜
    for cx, cy in BLUSH_CENTERS:
        s -= Pos(cx, cy, WALL/2) * capsule(BLUSH_W, BLUSH_H, WALL + 2)
    # 底座光晕出光窗 x2 (横胶囊, 喇叭孔阵列下方; 配 halo_diffuser)
    for cx, cy in HALO_CENTERS:
        s -= Pos(cx, cy, WALL/2) * capsule(HALO_W, HALO_H, WALL + 2)
    # 麦克风声孔 Ø1.5 (x+ 侧脸颊, 距喇叭孔 >25mm)
    s -= Pos(MIC_HOLE[0], MIC_HOLE[1], WALL/2) * \
         Cylinder(radius=0.75, height=WALL + 2)
    # 聆听灯窗 Ø2.5 (硬连线录音指示 LED, 声孔正下方 6mm, 正面可见)
    # LED 本体/导光柱须在 PCB 上对位 (57,38); 窗周凹刻环 + 下方 MIC 凹刻
    s -= Pos(LISTEN_LED[0], LISTEN_LED[1], WALL/2) * \
         Cylinder(radius=LISTEN_D/2, height=WALL + 2)
    s -= Pos(LISTEN_LED[0], LISTEN_LED[1], MARK_DEPTH/2 - 0.5) * \
         annulus(2.25, 1.8, MARK_DEPTH + 1.0)
    # MIC 凹刻 (正面朝 -Z, 文字须镜像才可读: Rot(0,180,0))
    s -= Pos(MIC_HOLE[0], LISTEN_LED[1] - 4.2, MARK_DEPTH) * \
         Rot(0, 180, 0) * text_solid("MIC", 3.5)
    # 耳朵轴孔 Ø6 (头顶两侧, 竖直轴)
    for sx in (-EAR_X, EAR_X):
        s -= Pos(W/2 + sx, H - WALL/2, FRONT_D/2 + 4) * \
             Cylinder(radius=3.0, height=WALL+4)
    # 头顶触摸区减薄提示: 内侧浅槽 (壁厚 2.0 -> 1.4)
    s -= Pos(W/2, H - WALL - 0.3, FRONT_D/2 + 4) * Box(24, 0.6, 16)
    # 螺丝柱 x4 (M2 自攻预孔 Ø1.6, 盲孔深约6)
    # 柱体须连到前壁内面 (z=WALL..FRONT_D), 否则是悬空实体无法打印
    for x in (SCREW_INSET, W-SCREW_INSET):
        for y in (SCREW_INSET, H-SCREW_INSET):
            s += Pos(x, y, (WALL+FRONT_D)/2) * \
                 Cylinder(radius=3.0, height=FRONT_D-WALL)
            s -= Pos(x, y, FRONT_D-3) * Cylinder(radius=0.8, height=6.2)
    return s

def back_shell():
    s = rounded_shell(BACK_D, open_at_back=False)
    # 电池仓: 底部扁仓限位筋 (内腔 52x36, 高12) —— 三面筋 + 引线槽口
    bx, by = W/2, 22.0  # 仓中心
    rib_h = BAT_D
    for dx, dy, sx, sy in [(-BAT_W/2-1, 0, 2, BAT_H+4), (BAT_W/2+1, 0, 2, BAT_H+4),
                           (0, -BAT_H/2-1, BAT_W+4, 2)]:
        s += Pos(bx+dx, by+dy, WALL + rib_h/2) * Box(sx, sy, rib_h)
    # 仓顶压筋 (轻压防窜, 不挤压电芯)
    s += Pos(bx, by + BAT_H/2 + 1, WALL + rib_h/2) * Box(BAT_W+4, 2, rib_h)
    # Type-C 口 (背面底部 9.5x3.5)
    s -= Pos(W/2, 8.0, BACK_D - WALL/2) * Box(9.5, 3.5, WALL+2)
    # KEY 按键孔 Ø3 (背面, IP5306 唤醒, 必须可按) + 电源环/KEY 凹刻标识
    s -= Pos(KEY_POS[0], KEY_POS[1], BACK_D - WALL/2) * Rot(90, 0, 0) * \
         Cylinder(radius=1.5, height=WALL+2)
    s -= Pos(KEY_POS[0], KEY_POS[1], BACK_D - MARK_DEPTH/2 + 0.5) * \
         annulus(3.0, 2.4, MARK_DEPTH + 1.0)
    # 电源符号竖杠 (穿过环顶)
    s -= Pos(KEY_POS[0], KEY_POS[1] + 1.6, BACK_D - MARK_DEPTH/2 + 0.5) * \
         Box(0.8, 3.2, MARK_DEPTH + 1.0)
    s -= Pos(KEY_POS[0], KEY_POS[1] + 5.5, BACK_D - MARK_DEPTH) * \
         text_solid("KEY", 4.0)
    # RESET/BOOT 牙签孔 Ø1.5 x2 + R/B 凹刻
    for dx, label in [(-20.0, "R"), (-15.0, "B")]:
        s -= Pos(W/2 + dx, 8.0, BACK_D - WALL/2) * Rot(90, 0, 0) * \
             Cylinder(radius=0.75, height=WALL+2)
        s -= Pos(W/2 + dx, 12.5, BACK_D - MARK_DEPTH) * \
             text_solid(label, 3.5)
    # 电量 LED 窗 Ø2 x4 (背面底部一排)
    for i in range(4):
        s -= Pos(W/2 - 7.5 + i*5.0, 16.0, BACK_D - WALL/2) * Rot(90, 0, 0) * \
             Cylinder(radius=1.0, height=WALL+2)
    # 静音滑动开关长槽 (右侧壁, 沿 Y 拨动; 合拢后全局 z=24..28)
    s -= Pos(W - WALL/2, MUTE_SLOT_Y, MUTE_SLOT_Z) * \
         Box(WALL+2, MUTE_SLOT_L, MUTE_SLOT_W)
    # 开关物理标识 (侧面 x=W): 槽上端 ON / 下端 MUTE 凹刻 (MUTE_AT_TOP 可对调)
    # 文字平面: Rot(0,90,0) 使字面朝 +X 且从右侧看可读 (字行沿 -Z)
    top_label, bot_label = ("MUTE", "ON") if MUTE_AT_TOP else ("ON", "MUTE")
    label_dy = MUTE_SLOT_L/2 + 4.5
    for label, cy in [(top_label, MUTE_SLOT_Y + label_dy),
                      (bot_label, MUTE_SLOT_Y - label_dy)]:
        s -= Pos(W - MARK_DEPTH, cy, MUTE_SLOT_Z) * Rot(0, 90, 0) * \
             text_solid(label, 4.5)
    # 触感标记 (不看也能摸): ON 端凸点 Ø2.2, MUTE 端斜凸杠
    on_y = MUTE_SLOT_Y - label_dy if MUTE_AT_TOP else MUTE_SLOT_Y + label_dy
    mute_y = MUTE_SLOT_Y + label_dy if MUTE_AT_TOP else MUTE_SLOT_Y - label_dy
    s += Pos(W, on_y, MUTE_SLOT_Z + 6.0) * Rot(0, 90, 0) * \
         Cylinder(radius=1.1, height=1.2)
    s += Pos(W, mute_y, MUTE_SLOT_Z + 8.5) * Rot(45, 0, 0) * \
         Box(1.2, 5.0, 1.2)
    # MUTE 端红色填漆/贴纸槽 (MUTE 字下方一横槽, 涂红漆或贴红贴纸)
    red_y = mute_y - 3.8 if not MUTE_AT_TOP else mute_y + 3.8
    s -= Pos(W - MARK_DEPTH/2 + 0.5, red_y, MUTE_SLOT_Z) * \
         Box(MARK_DEPTH + 1.0, 1.2, 8.0)
    # 螺丝通孔 x4 (与前壳柱对位, M2 螺丝头沉孔)
    for x in (SCREW_INSET, W-SCREW_INSET):
        for y in (SCREW_INSET, H-SCREW_INSET):
            s += Pos(x, y, BACK_D-4) * Cylinder(radius=3.0, height=8)
            s -= Pos(x, y, BACK_D-4) * Cylinder(radius=1.1, height=8.2)
    # 舵机仓横梁提示筋 (头顶内侧, 两只 SG90 仓位 24x14)
    for sx in (-EAR_X, EAR_X):
        s += Pos(W/2 + sx, H - WALL - 7, BACK_D/2) * Box(26, 2, BACK_D-2*WALL)
    return s

def ear():
    """耳朵: 20宽 x 28高 x 4厚 薄壁 + Ø10 耳根座, 中心孔套舵机臂"""
    blade = Pos(0, 16, 0) * Box(20, 28, 4)
    blade = fillet(blade.edges().filter_by(Axis.Z), radius=6)
    # 减重内凹 (背面挖槽, 壁厚留1.2)
    blade -= Pos(0, 17, -1.4) * Box(15, 22, 1.6)
    root = Pos(0, 0, 0) * Cylinder(radius=5.0, height=6)  # 耳根座 Ø10x6, 轴竖直
    e = blade + root
    e -= Pos(0, 0, 0) * Cylinder(radius=2.6, height=8)    # 套舵机臂中心
    for dx in (-3.2, 3.2):  # M2 锁紧孔 x2
        e -= Pos(dx, 0, 0) * Cylinder(radius=1.0, height=8)
    return e

def blush_diffuser():
    """腮红导光嵌件 x2: 乳白半透 PETG 打印, 与窗齐平嵌入后点胶固定"""
    return capsule(BLUSH_W - DIFFUSER_CLEAR, BLUSH_H - DIFFUSER_CLEAR,
                   DIFFUSER_T)

def halo_diffuser():
    """底座光晕导光嵌件 x2: 同上"""
    return capsule(HALO_W - DIFFUSER_CLEAR, HALO_H - DIFFUSER_CLEAR,
                   DIFFUSER_T)

if __name__ == "__main__":
    parts = {"front_shell": front_shell(), "back_shell": back_shell(),
             "ear": ear(), "blush_diffuser": blush_diffuser(),
             "halo_diffuser": halo_diffuser()}
    for name, part in parts.items():
        bb = part.bounding_box()
        solids = len(part.solids())
        print(f"{name}: bbox {bb.size.X:.1f} x {bb.size.Y:.1f} x {bb.size.Z:.1f} mm, "
              f"volume {part.volume/1000:.2f} cm3, valid={part.is_valid}, "
              f"solids={solids}")
        assert part.is_valid and solids == 1, f"{name} 实体校验失败"
        export_stl(part, os.path.join(OUT, f"{name}.stl"))
        export_step(part, os.path.join(OUT, f"{name}.step"))
    print("done ->", OUT)
