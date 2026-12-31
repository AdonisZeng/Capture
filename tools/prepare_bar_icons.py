# -*- coding: utf-8 -*-
"""
统一处理区域截屏操作栏图标：
1. 从 img/ 读取用户收集的原图（保留原图不动）。
2. 丢弃原 RGB 颜色（解决不同图标深浅不一、单图内部深浅不一），只取 alpha 形状。
3. 将内部 alpha 归一到 255（消除半透明笔画），保留边缘平滑过渡。
4. 自动裁掉多余透明边距（Trim），等比缩放并居中到统一画布，输出纯白蒙版 PNG 到 img/bar_icons/。
5. 长截屏图标若 img/长截屏.png 不存在，自动生成与全套风格一致的矢量图标。
6. 额外生成深色工具栏效果预览图 img/bar_icons_preview.png 供人工查看。

依赖：仅 Pillow。运行：python tools/prepare_bar_icons.py
"""
import math
import os
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IMG_DIR = os.path.join(ROOT, "img")
OUT_DIR = os.path.join(IMG_DIR, "bar_icons")
PREVIEW_PATH = os.path.join(IMG_DIR, "bar_icons_preview.png")

CANVAS = 64          # 输出统一画布 64x64
CONTENT_MAX = 40     # 内容最大边 40px（居中后四周各留 12px 透明边）
# 预览/运行时 100% DPI 下把整张 64x64 画进 32x32 框 -> 实际图标内容最大边 = 40/64*32 = 20px

# (英文资源名, 源文件名候选, 中文标签)
SPEC = [
    ("copy",      ["复制.png"],               "复制"),
    ("save",      ["保存.png"],               "保存"),
    ("save_as",   ["另存为.png"],             "另存为"),
    ("mosaic",    ["打码.png"],               "打码"),
    ("annotate",  ["标注.png"],               "标注"),
    ("ocr",       ["文字识别.png"],           "文字识别"),
    ("translate", ["翻译.png"],               "翻译"),
    ("share",     ["分享.png"],               "分享"),
    ("pin",       ["钉子.png", "贴图.png"],   "贴图"),
    ("longshot",  ["长截屏.png"],             "长截屏"),
    ("close",     ["关闭.png"],               "关闭"),
]
SUB_SPEC = [
    ("wechat",    ["微信.png"],               "微信"),
    ("qq",        ["QQ.png"],                 "QQ"),
]

BAR_BG     = (24, 27, 34, 255)
BAR_BORDER = (62, 68, 82, 255)
BTN_NORMAL = (32, 35, 44, 255)
ACCENT     = (52, 102, 252, 255)
ICON_FG    = (232, 236, 245, 255)
PAGE_BG    = (248, 249, 252, 255)


def load_font(size):
    for p in [r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\msyh.ttf"]:
        if os.path.exists(p):
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def make_longshot_source():
    """生成 200x200 原图尺寸的长截屏图标（竖长圆角框 + 内部向下箭头），线条粗细对齐其它图标。"""
    S = 4  # 超采样抗锯齿
    W = 200 * S
    im = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    stroke = int(15 * S)  # 对应 200 画布上约 15px 线宽，与保存/复制一致

    # 竖长外框（细高矩形，表达「一整屏滚动的长页面」）
    fx0, fy0, fx1, fy1 = int(50 * S), int(16 * S), int(150 * S), int(184 * S)
    d.rounded_rectangle([fx0, fy0, fx1, fy1], radius=int(14 * S),
                        outline=(0, 0, 0, 255), width=stroke)

    # 内部居中向下箭头（底部与外框留出明显距离，避免看成「下载到托盘」）
    cx = W // 2
    ay0, ay1 = int(60 * S), int(142 * S)
    head_half = int(21 * S)
    head_top = int(120 * S)
    d.line([(cx, ay0), (cx, ay1)], fill=(0, 0, 0, 255), width=stroke)
    d.line([(cx - head_half, head_top), (cx, ay1), (cx + head_half, head_top)],
           fill=(0, 0, 0, 255), width=stroke, joint="curve")
    # 箭头端点圆角化（画小圆补圆头）
    r = stroke / 2.0
    for px, py in [(cx, ay0), (cx - head_half, head_top), (cx + head_half, head_top)]:
        d.ellipse([px - r, py - r, px + r, py + r], fill=(0, 0, 0, 255))

    return im.resize((200, 200), Image.Resampling.LANCZOS)


def normalize_alpha(im):
    """只取 alpha 通道，消除内部半透明差异并保留边缘平滑，返回单通道 L 图。"""
    a = im.getchannel("A")
    # 阈值窗口 [30, 170]：alpha>=170 的内部全部拉满为 255，<=30 的杂点归零，中间平滑过渡
    lut = [0 if v <= 30 else (255 if v >= 170 else int(round((v - 30) * 255.0 / 140.0)))
           for v in range(256)]
    a = a.point(lut)
    # 以 alpha>=16 计算紧致内容边界，去掉画布留白不一致的问题
    bbox = a.point(lambda v: 255 if v >= 16 else 0).getbbox()
    if not bbox:
        return None
    return a.crop(bbox)


def normalize_to_canvas(src_rgba):
    mask = normalize_alpha(src_rgba)
    if mask is None:
        return Image.new("RGBA", (CANVAS, CANVAS), (255, 255, 255, 0))
    w, h = mask.size
    scale = CONTENT_MAX / float(max(w, h))
    nw, nh = max(1, int(round(w * scale))), max(1, int(round(h * scale)))
    mask = mask.resize((nw, nh), Image.Resampling.LANCZOS)
    # 去掉重采样产生的极微弱噪点 (<6)，保持边缘干净
    mask = mask.point(lambda v: 0 if v < 6 else v)
    out = Image.new("RGBA", (CANVAS, CANVAS), (255, 255, 255, 0))
    white = Image.new("RGBA", (nw, nh), (255, 255, 255, 255))
    white.putalpha(mask)
    out.paste(white, ((CANVAS - nw) // 2, (CANVAS - nh) // 2))
    return out


def tint_icon(icon_rgba, color):
    r, g, b, _ = color
    tinted = Image.new("RGBA", icon_rgba.size, (r, g, b, 0))
    tinted.putalpha(icon_rgba.getchannel("A"))
    return tinted


def draw_round_rect(d, box, radius, fill, outline=None, width=1):
    d.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def draw_bar_row(base, icons_dict, origin, zoom, hover_idx):
    """按 C++ 端规划的参数画操作栏：按钮 36、间距 5、面板 pad 10、圆角 8、图标 32x32 居中。"""
    btn, gap, pad, radius = 36, 5, 10, 8
    count = len(SPEC)
    bar_w = pad * 2 + count * btn + (count - 1) * gap
    bar_h = pad * 2 + btn

    def z(v):
        return int(round(v * zoom))

    ox, oy = origin
    d = ImageDraw.Draw(base)
    draw_round_rect(d, [ox, oy, ox + z(bar_w), oy + z(bar_h)],
                    z(radius), BAR_BG, BAR_BORDER, max(1, int(round(zoom))))

    keys = [s[0] for s in SPEC]
    for i, key in enumerate(keys):
        bx = ox + z(pad + i * (btn + gap))
        by = oy + z(pad)
        hovered = (i == hover_idx)
        if hovered:
            draw_round_rect(d, [bx, by, bx + z(btn), by + z(btn)], z(6), ACCENT)
        else:
            draw_round_rect(d, [bx, by, bx + z(btn), by + z(btn)], z(6), BTN_NORMAL)

        box = z(32)
        ix = bx + (z(btn) - box) // 2
        iy = by + (z(btn) - box) // 2
        src = icons_dict[key].resize((box, box), Image.Resampling.LANCZOS)
        # 正常态染成 ICON_FG，悬停态纯白（RGB 原图本身就是白，直接染对应色即可）
        fg = (255, 255, 255, 255) if hovered else ICON_FG
        src = tint_icon(src, fg)
        base.alpha_composite(src, (ix, iy))
    return (bar_w, bar_h)


def draw_share_popup(base, icons_dict, origin, zoom):
    btn, gap, pad, radius = 36, 5, 10, 8
    box32 = 32

    def z(v):
        return int(round(v * zoom))

    ox, oy = origin
    pop_w = pad * 2 + 2 * btn + gap
    pop_h = pad * 2 + btn
    d = ImageDraw.Draw(base)
    draw_round_rect(d, [ox, oy, ox + z(pop_w), oy + z(pop_h)],
                    z(radius), BAR_BG, BAR_BORDER, max(1, int(round(zoom))))
    for i, key in enumerate(["wechat", "qq"]):
        bx = ox + z(pad + i * (btn + gap))
        by = oy + z(pad)
        draw_round_rect(d, [bx, by, bx + z(btn), by + z(btn)], z(6), BTN_NORMAL)
        ibox = z(box32)
        ix = bx + (z(btn) - ibox) // 2
        iy = by + (z(btn) - ibox) // 2
        src = tint_icon(icons_dict[key].resize((ibox, ibox), Image.Resampling.LANCZOS), ICON_FG)
        base.alpha_composite(src, (ix, iy))
    return (pop_w, pop_h)


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    icons = {}
    report = []

    for key, cands, label in SPEC + SUB_SPEC:
        path = None
        for c in cands:
            p = os.path.join(IMG_DIR, c)
            if os.path.exists(p):
                path = p
                break
        synthesized = False
        if path is None:
            if key == "longshot":
                src = make_longshot_source()
                synthesized = True
            else:
                raise FileNotFoundError(f"缺少图标原图: {label} ({cands})")
        else:
            src = Image.open(path).convert("RGBA")

        norm = normalize_to_canvas(src)
        out_path = os.path.join(OUT_DIR, key + ".png")
        norm.save(out_path)
        icons[key] = norm

        a = norm.getchannel("A")
        # 检查内部实心像素（3x3 腐蚀后）是否 100% 达到 alpha=255
        px = a.load()
        inner_alphas = []
        for y in range(1, CANVAS - 1):
            for x in range(1, CANVAS - 1):
                if min(px[x + dx, y + dy] for dx in (-1, 0, 1) for dy in (-1, 0, 1)) >= 200:
                    inner_alphas.append(px[x, y])
        min_inner = min(inner_alphas) if inner_alphas else 0
        report.append((label, key, os.path.basename(path) if path else "(程序生成)",
                       min_inner, len(inner_alphas), norm.size))

    # 生成效果预览图：深色底排布（左）+ 文字说明（右），同时给 1x 实尺与 3x 放大
    f_title = load_font(20)
    f_text = load_font(15)
    f_small = load_font(13)

    # 布局尺寸
    bar_w_3 = 10 * 2 + 11 * 36 * 3 + 10 * 5 * 3
    canvas_w = bar_w_3 + 90
    canvas_h = 1080
    preview = Image.new("RGBA", (canvas_w, canvas_h), PAGE_BG)
    d = ImageDraw.Draw(preview)

    d.text((32, 22), "操作栏图标统一效果预览（颜色已统一染白，仅裁边居中与缩放）", font=f_title, fill=(30, 34, 42))

    # 1x 实尺预览
    d.text((32, 66), "1x 实际显示大小（100% DPI，按钮 36px、图标内容约 20px）：", font=f_text, fill=(50, 55, 66))
    draw_bar_row(preview, icons, (32, 100), 1.0, hover_idx=6)   # 第 7 个「翻译」演示悬停态
    draw_share_popup(preview, icons, (32, 166), 1.0)
    d.text((205, 177), "<- 点「分享」弹出的子面板（微信 / QQ 图标）", font=f_small, fill=(90, 96, 110))

    # 顺序文字对照表
    d.text((32, 232), "主栏从左到右顺序：", font=f_text, fill=(50, 55, 66))
    names_line = "   ".join(f"{i+1}.{s[2]}" for i, s in enumerate(SPEC))
    d.text((32, 258), names_line, font=f_small, fill=(50, 55, 66))

    # 3x 放大预览（方便检查线条颜色是否均匀、边缘是否平滑）
    d.text((32, 306), "3x 放大细节（第 7 个「翻译」蓝底为鼠标悬停示意）：", font=f_text, fill=(50, 55, 66))
    draw_bar_row(preview, icons, (32, 342), 3.0, hover_idx=6)
    draw_share_popup(preview, icons, (32, 342 + 3 * (36 + 20) + 16), 3.0)

    # 下方附深色底上的对比大字说明
    y_note = 342 + 3 * (36 + 20) + 16 + 190
    notes = [
        "说明：",
        "1. 所有图标原图里的黑/深灰/浅灰已被丢弃，统一按透明度重染为浅色，图标内部颜色 100% 一致。",
        "2. 画布统一裁边居中，避免「复制留白多显小、分享顶边显大」的问题。",
        "3. 「长截屏」原图未找到，上图为脚本按同风格补画的「长框 + 向下箭头」。",
        "4. 悬停提示（Tooltip）会在鼠标停留约 0.45 秒时显示对应中文名称。",
    ]
    for i, line in enumerate(notes):
        d.text((32, y_note + i * 24), line, font=f_small, fill=(70, 75, 88))

    preview.convert("RGB").save(PREVIEW_PATH)

    print("=== 处理完成 ===")
    for label, key, src_name, min_inner, n_inner, size in report:
        print(f"{label:6s} ({key:9s}) 源={src_name:12s} 内部最小alpha={min_inner} (内部像素{ n_inner }个) 输出={size}")
    print("输出目录:", OUT_DIR)
    print("预览图:", PREVIEW_PATH)


if __name__ == "__main__":
    main()
