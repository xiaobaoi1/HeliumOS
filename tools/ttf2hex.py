#!/usr/bin/env python3
"""把 Windows TTF 转换成 HeliumOS 使用的 Unifont hex 位图字体。

格式：每个字形 16 行；宽 8 的字形每行 1 字节（32 hex），
宽 16 的字形每行 2 字节（64 hex）。

依赖 Pillow（FreeType 光栅化）。可在 Windows 上用系统 Python 运行，例如：

    python tools/ttf2hex.py --font C:/Windows/Fonts/msyh.ttc \
        --out third_party/fonts/msyh-16.hex

生成结果会被 makefile 拷贝成镜像里的 /SYSTEM/FONTS/UNIFONT-17.HEX。
"""
import argparse
import os

from PIL import Image, ImageDraw, ImageFont

WIDE_BASE = 0x2E80  # 大于等于此码点使用 16x16 全角字形

COVERAGE = [
    (0x0020, 0x007E),  # ASCII
    (0x00A0, 0x00FF),  # Latin-1
    (0x2000, 0x206F),  # 常用标点
    (0x20A0, 0x20CF),  # 货币符号
    (0x2100, 0x214F),  # 字母式符号
    (0x2190, 0x21FF),  # 箭头
    (0x2200, 0x22FF),  # 数学符号
    (0x2500, 0x257F),  # 制表符
    (0x25A0, 0x25FF),  # 几何图形
    (0x2600, 0x26FF),  # 杂项符号
    (0x3000, 0x303F),  # CJK 标点
    (0x3040, 0x30FF),  # 假名
    (0x3400, 0x4DBF),  # CJK 扩展 A
    (0x4E00, 0x9FFF),  # CJK 统一汉字
    (0xFF00, 0xFFEF),  # 全角字符
]


def render_glyph(font, ch, wide, em, baseline):
    cw = 16 if wide else 8
    img = Image.new("L", (cw, 16), 0)
    d = ImageDraw.Draw(img)
    try:
        d.text((0, baseline), ch, font=font, fill=255, anchor="ls")
    except Exception:
        return None

    if not wide:
        bbox = img.getbbox()
        if bbox and bbox[2] > cw:
            # 超宽西文字形（M/W 等）横向压缩到 8px
            ink = img.crop((bbox[0], 0, bbox[2], 16))
            ink = ink.resize((cw, 16), Image.LANCZOS)
            img = Image.new("L", (cw, 16), 0)
            img.paste(ink, (0, 0))

    img = img.point(lambda v: 255 if v >= 128 else 0)
    return img


def glyph_bytes(img, wide):
    out = bytearray()
    for y in range(16):
        if wide:
            v = 0
            for x in range(16):
                if img.getpixel((x, y)):
                    v |= 0x8000 >> x
            out += bytes(((v >> 8) & 0xFF, v & 0xFF))
        else:
            v = 0
            for x in range(8):
                if img.getpixel((x, y)):
                    v |= 0x80 >> x
            out.append(v)
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--font", default=r"C:/Windows/Fonts/msyh.ttc")
    ap.add_argument("--index", type=int, default=0)
    ap.add_argument("--out", default="third_party/fonts/msyh-16.hex")
    ap.add_argument("--ascii-em", type=int, default=13)
    ap.add_argument("--cjk-em", type=int, default=16)
    ap.add_argument("--baseline", type=int, default=13)
    args = ap.parse_args()

    f_ascii = ImageFont.truetype(args.font, args.ascii_em, index=args.index)
    f_cjk = ImageFont.truetype(args.font, args.cjk_em, index=args.index)

    cps = []
    for lo, hi in COVERAGE:
        cps.extend(range(lo, hi + 1))
    cps = sorted(set(cps))

    lines = []
    total = 0
    for i, cp in enumerate(cps):
        ch = chr(cp)
        wide = cp >= WIDE_BASE
        img = render_glyph(f_cjk if wide else f_ascii, ch, wide,
                           args.cjk_em if wide else args.ascii_em,
                           args.baseline)
        if img is None:
            continue
        data = glyph_bytes(img, wide)
        if not any(data):
            if cp != 0x0020:
                continue  # 空白字形不写入（空格除外）
        lines.append("%04X:%s" % (cp, data.hex().upper()))
        total += len(data)
        if (i + 1) % 2000 == 0:
            print("  rendered %d/%d" % (i + 1, len(cps)), flush=True)

    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")

    print("glyphs=%d bytes=%d file=%s (%.1f KB)" %
          (len(lines), total, args.out, os.path.getsize(args.out) / 1024.0))


if __name__ == "__main__":
    main()
