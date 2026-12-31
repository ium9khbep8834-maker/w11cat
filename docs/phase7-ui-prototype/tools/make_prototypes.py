# -*- coding: utf-8 -*-
"""Stage 7.2-B prototype image generator (design material only, not production code).

Builds three annotated prototype PNGs from REAL v1.1.0 screenshots
(build/ui/33-expanded.png and 34-expanded-rclick.png), marking every synthesized
part with dashed orange "拟新增" tags. Run from repository root:
    python docs/phase7-ui-prototype/tools/make_prototypes.py
"""
import os
from PIL import Image, ImageDraw, ImageFont, ImageFilter

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
SRC_PANEL = os.path.join(ROOT, "build", "ui", "33-expanded.png")
SRC_MENU = os.path.join(ROOT, "build", "ui", "34-expanded-rclick.png")
OUT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

F_REG = "C:/Windows/Fonts/msyh.ttc"
F_BOLD = "C:/Windows/Fonts/msyhbd.ttc"

ORANGE = (214, 104, 0)
BLUE = (0, 110, 200)
GREY = (110, 110, 110)
TEXT = (28, 28, 28)
PANEL_BG = (249, 249, 249)
HEADER_BASE = 150
LINE_H = 26

CROP_X0, CROP_Y0 = 540, 330
SCALE = 2


def font(size, bold=False):
    return ImageFont.truetype(F_BOLD if bold else F_REG, size)


def dashed_rect(draw, box, color, width=3, dash=10, gap=7):
    x0, y0, x1, y1 = box

    def seg(p0, p1):
        (ax, ay), (bx, by) = p0, p1
        total = ((bx - ax) ** 2 + (by - ay) ** 2) ** 0.5
        if total <= 0:
            return
        d = 0.0
        while d < total:
            e = min(d + dash, total)
            sx = ax + (bx - ax) * d / total
            sy = ay + (by - ay) * d / total
            ex = ax + (bx - ax) * e / total
            ey = ay + (by - ay) * e / total
            draw.line([(sx, sy), (ex, ey)], fill=color, width=width)
            d += dash + gap

    seg((x0, y0), (x1, y0))
    seg((x1, y0), (x1, y1))
    seg((x1, y1), (x0, y1))
    seg((x0, y1), (x0, y0))


def tag(draw, xy, text, color=ORANGE, fg=(255, 255, 255), size=17, bold=True, pad=(8, 4), anchor="la"):
    f = font(size, bold)
    l, t, r, b = draw.textbbox((0, 0), text, font=f)
    w, h = r - l, b - t
    bw, bh = w + pad[0] * 2, h + pad[1] * 2 + 4
    x, y = xy
    if anchor == "ra":
        x = x - bw
    draw.rounded_rectangle([x, y, x + bw, y + bh], radius=6, fill=color)
    draw.text((x + pad[0], y + pad[1] - t + 2), text, font=f, fill=fg)
    return (x, y, x + bw, y + bh)


def rounded_card(base, box, icons, radius=20, border=(212, 212, 212), fill=(255, 255, 255)):
    """Draw a native-category-style card (rounded square, 2x2 preview slots, soft shadow)."""
    x0, y0, x1, y1 = box
    w = x1 - x0
    sh = Image.new("RGBA", base.size, (0, 0, 0, 0))
    sd = ImageDraw.Draw(sh)
    sd.rounded_rectangle([x0 + 2, y0 + 5, x1 + 2, y1 + 7], radius=radius, fill=(0, 0, 0, 34))
    base.alpha_composite(sh.filter(ImageFilter.GaussianBlur(5)))
    d = ImageDraw.Draw(base)
    d.rounded_rectangle([x0, y0, x1, y1], radius=radius, fill=fill, outline=border, width=2)
    pad = int(w * 0.16)
    slot = int((w - pad * 3) / 2)
    for i, ic in enumerate(icons[:4]):
        col, row = i % 2, i // 2
        ix = x0 + pad + col * (slot + pad)
        iy = y0 + pad + row * (slot + pad)
        if ic is not None:
            base.paste(ic.resize((slot, slot), Image.LANCZOS), (ix, iy), ic.resize((slot, slot), Image.LANCZOS))


def make_header(width, title, subtitle, extra=None, notes=None):
    h = HEADER_BASE + (LINE_H * len(notes) if notes else 0)
    hdr = Image.new("RGB", (width, h), (255, 255, 255))
    d = ImageDraw.Draw(hdr)
    d.rectangle([0, 0, width, 3], fill=(232, 232, 232))
    d.text((24, 14), title, font=font(25, True), fill=TEXT)
    d.text((24, 54), subtitle, font=font(15), fill=(70, 70, 70))
    lx, ly = 24, 94
    dashed_rect(d, (lx, ly + 3, lx + 34, ly + 25), ORANGE, width=3, dash=7, gap=5)
    d.text((lx + 42, ly), "拟新增（示意，未实现）", font=font(15), fill=ORANGE)
    lx2 = lx + 240
    d.rectangle([lx2, ly + 3, lx2 + 34, ly + 25], fill=(214, 232, 250), outline=BLUE, width=2)
    d.text((lx2 + 42, ly), "v1.1.0 真实界面（截图未改动）", font=font(15), fill=BLUE)
    if extra:
        d.text((lx2 + 320, ly), extra, font=font(15), fill=GREY)
    if notes:
        ny = HEADER_BASE - 6
        for line in notes:
            d.text((24, ny), line, font=font(15), fill=(90, 90, 90))
            ny += LINE_H
    return hdr


def P(x, y, body_y):
    return (int((x - CROP_X0) * SCALE), int((y - CROP_Y0) * SCALE) + body_y)


def B(x0, y0, x1, y1, body_y):
    ax, ay = P(x0, y0, body_y)
    bx, by = P(x1, y1, body_y)
    return (ax, ay, bx, by)


def body_from(img, crop):
    x0, y0, x1, y1 = crop
    piece = img.crop((x0, y0, x1, y1))
    return piece.resize(((x1 - x0) * SCALE, (y1 - y0) * SCALE), Image.LANCZOS)


def compose(header, body, canvas_w):
    hh = header.size[1]
    canvas = Image.new("RGB", (canvas_w, hh + body.size[1]), (255, 255, 255))
    canvas.paste(header, (0, 0))
    canvas.paste(body, (0, hh))
    return canvas.convert("RGBA")


def grab_icons(base_rgb):
    """Crop the four real app icons (icon only, no label) from the 33-expanded screenshot."""
    centers = {"gb": 695, "steam": 790, "uu": 886, "media": 985}
    return {k: base_rgb.crop((c - 18, 471, c + 18, 507)).convert("RGBA") for k, c in centers.items()}


def clear_panel_interior(img, box):
    ImageDraw.Draw(img).rectangle(box, fill=PANEL_BG)


# ============================================================== PROTOTYPE 1
def make_proto1():
    src = Image.open(SRC_PANEL).convert("RGB")
    icons = grab_icons(src)
    img = src.copy()
    clear_panel_interior(img, (636, 448, 1040, 735))
    # real native app-tiles block moved lower (as if pushed down by the card row)
    tiles_src = src.crop((640, 462, 1035, 556))
    img.paste(tiles_src, (640, 606))
    img = img.convert("RGBA")

    rounded_card(img, (704, 448, 824, 568), [icons["steam"], icons["gb"], icons["uu"], icons["media"]])
    rounded_card(img, (852, 448, 972, 568), [icons["media"], icons["uu"], icons["gb"], icons["steam"]])

    crop = (CROP_X0, CROP_Y0, 1140, 790)
    canvas_w = (crop[2] - crop[0]) * SCALE
    hdr = make_header(canvas_w,
                      "原型 1 ｜ 父分类面板内显示子分类（基于 v1.1.0 真实截图合成，非运行效果）",
                      "真实部分：面板标题「娱乐」、4 枚应用磁贴（原生渲染）；拟新增部分：橙色虚线框内的 2 张子分类卡片（示意图，按原生分类卡片规范绘制）。")
    by = hdr.size[1]
    canvas = compose(hdr, body_from(img, crop), canvas_w)
    d = ImageDraw.Draw(canvas)

    d.text(P(764, 574, by), "游戏", font=font(28), fill=TEXT, anchor="ma")
    d.text(P(912, 574, by), "影音", font=font(28), fill=TEXT, anchor="ma")

    dashed_rect(d, B(692, 436, 984, 604, by), ORANGE, width=3, dash=12, gap=7)
    tag(d, (P(636, 330, by)[0], by + 6),
        "拟新增：子分类卡片行（同款分类卡片：圆角/尺寸/2×2 缩略/名称在下）", ORANGE)

    dashed_rect(d, B(648, 598, 1028, 700, by), BLUE, width=2, dash=8, gap=6)
    tag(d, (P(1036, 640, by)[0], P(1036, 640, by)[1]), "原生应用磁贴（未改动）", BLUE)
    tag(d, (P(866, 410, by)[0], P(866, 410, by)[1]), "原生标题", BLUE, size=14, pad=(6, 3))

    d.text(P(640, 708, by),
           "规则：子分类在前、应用在后，同一网格同一间距；无子分类时布局与原版完全一致（不出现空行/空标题）。",
           font=font(15), fill=(90, 90, 90))

    out = os.path.join(OUT_DIR, "prototype-parent-panel.png")
    canvas.convert("RGB").save(out)
    print("saved", out, canvas.size)


# ============================================================== PROTOTYPE 2
def make_proto2():
    src = Image.open(SRC_MENU).convert("RGB")
    img = src.copy()
    d0 = ImageDraw.Draw(img)
    # appended menu row: square top (merged with native menu), rounded bottom
    d0.rounded_rectangle([758, 926, 900, 982], radius=8, fill=(255, 255, 255), corners=(False, False, True, True))
    d0.rectangle([759, 926, 899, 944], fill=(255, 255, 255))
    d0.line([(758, 927), (900, 927)], fill=(238, 238, 238), width=1)
    d0.text((782, 946), "＋  新建子分类…", font=font(14), fill=(26, 26, 26))
    img = img.convert("RGBA")

    crop = (CROP_X0, CROP_Y0, 1080, 1010)
    canvas_w = (crop[2] - crop[0]) * SCALE
    hdr = make_header(canvas_w,
                      "原型 2 ｜ 分类面板空白处右键 → 新建子分类（基于 v1.1.0 真实截图合成）",
                      "真实部分：面板「娱乐」、分类面板空白处右键后弹出的原有菜单（v1.1.0 实测）；拟新增部分：菜单末尾 1 个「新建子分类…」项（橙色虚线）。",
                      notes=["父级判定：复用 ResolveHit（面板内容元素的 DataContext = 当前分类 AllAppsGroupViewModel）→ 解析出当前分类 key",
                             "（自定义分类经 g_customPtrToKey，原生分类经 get_CategoryId）。不新增「最近选中分类」等第二套上下文状态。"])
    by = hdr.size[1]
    canvas = compose(hdr, body_from(img, crop), canvas_w)
    d = ImageDraw.Draw(canvas)

    # ① the blank area where the user right-clicks
    dashed_rect(d, B(648, 556, 1036, 676, by), ORANGE, width=3, dash=12, gap=7)
    tag(d, (P(648, 528, by)[0], P(648, 528, by)[1]), "① 在分类面板空白处右键（不是卡片、不是磁贴、不是根网格）", ORANGE)

    # ② the single new menu item
    dashed_rect(d, B(752, 920, 906, 988, by), ORANGE, width=3, dash=10, gap=6)
    tag(d, (P(746, 946, by)[0], P(746, 946, by)[1]),
        "② 拟新增：新建子分类…（父级＝「娱乐」）", ORANGE, anchor="ra", size=15)

    out = os.path.join(OUT_DIR, "prototype-blank-context-menu.png")
    canvas.convert("RGB").save(out)
    print("saved", out, canvas.size)


# ============================================================== PROTOTYPE 3
def make_proto3():
    src = Image.open(SRC_PANEL).convert("RGB")
    icons = grab_icons(src)
    img = src.copy()
    clear_panel_interior(img, (630, 392, 1046, 735))
    gb_cell = src.crop((652, 462, 760, 556))
    uu_cell = src.crop((848, 462, 936, 556))
    img.paste(gb_cell, (688, 606))
    img.paste(uu_cell, (828, 606))
    img = img.convert("RGBA")

    # next-level card inside 「游戏」 (3rd level)
    rounded_card(img, (704, 452, 824, 572), [icons["steam"], icons["gb"], icons["uu"], None])

    crop = (CROP_X0, CROP_Y0, 1140, 790)
    canvas_w = (crop[2] - crop[0]) * SCALE
    hdr = make_header(canvas_w,
                      "原型 3 ｜ 点击子分类后在同一个面板内进入下一层（基于 v1.1.0 真实截图合成）",
                      "层级示例：娱乐 → 游戏 → Steam（任意深度同理）。进入后标题切换为子分类名，内容为子分类的应用与下一层子分类；返回仅一个轻量「‹」按钮。")
    by = hdr.size[1]
    canvas = compose(hdr, body_from(img, crop), canvas_w)
    d = ImageDraw.Draw(canvas)

    # title switches to the current category name
    d.text(P(838, 420, by), "游戏", font=font(42), fill=TEXT, anchor="mm")

    # lightweight back affordance (only when inside a child)
    bx, byy = P(654, 420, by)
    d.ellipse([bx - 30, byy - 30, bx + 30, byy + 30], fill=(255, 255, 255), outline=(200, 200, 200), width=2)
    d.text((bx, byy - 2), "‹", font=font(46), fill=TEXT, anchor="mm")
    dashed_rect(d, (bx - 38, byy - 38, bx + 38, byy + 38), ORANGE, width=3, dash=8, gap=5)
    tag(d, (P(700, 384, by)[0], P(700, 384, by)[1] - 12),
        "拟新增：返回上一级（仅当位于子分类时出现；点击回到父分类，面板不关闭）", ORANGE, size=15)

    d.text(P(764, 578, by), "Steam", font=font(28), fill=TEXT, anchor="ma")

    dashed_rect(d, B(692, 444, 836, 608, by), ORANGE, width=3, dash=12, gap=7)
    tag(d, (P(856, 470, by)[0], P(856, 470, by)[1]),
        "拟新增：下一层子分类卡片「Steam」（点击继续进入下一层）", ORANGE, size=15)

    dashed_rect(d, B(644, 598, 956, 700, by), BLUE, width=2, dash=8, gap=6)
    tag(d, (canvas_w - 12, P(644, 576, by)[1]),
        "子分类「游戏」的应用磁贴（原生磁贴渲染）", BLUE, size=15, anchor="ra")

    d.text(P(636, 708, by),
           "导航：点击卡片＝在本面板内切换（标题→子分类名，内容→其应用＋下一层卡片）",
           font=font(15), fill=(90, 90, 90))
    d.text(P(636, 727, by),
           "返回：「‹」逐层回到父分类；关闭面板后从根网格重新开始，不记忆上次层级。",
           font=font(15), fill=(90, 90, 90))

    out = os.path.join(OUT_DIR, "prototype-child-navigation.png")
    canvas.convert("RGB").save(out)
    print("saved", out, canvas.size)


if __name__ == "__main__":
    os.makedirs(OUT_DIR, exist_ok=True)
    make_proto1()
    make_proto2()
    make_proto3()
