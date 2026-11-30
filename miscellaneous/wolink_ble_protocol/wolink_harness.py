#!/usr/bin/env python3
"""
Wolink/Zhsunyco BWRY panel harness (offline, no hardware).

  python3 wolink_harness.py testimages [OUTDIR] [--all]
      Test images: PNG to look at, and a baseline JPEG (quality 100, no chroma
      subsampling) to put on the AP for the "Static image" content with dithering
      off. Default OUTDIR is testimages/ next to this script. Needs Pillow.

  python3 wolink_harness.py symptoms [OUTDIR] [--all]
      What the panel shows when one assumption in PANELS is wrong (flip, scan order,
      panel size), next to the correct result. Compare a photo of the real panel with
      these sheets to find the entry to change. Needs Pillow.

  Both cover the panels not yet confirmed on hardware, or every panel with --all.

  python3 wolink_harness.py [W H]
      The 7.5" bring-up history (2bpp column-major / 1bpp dual-plane / 2bpp row-major)
      as PPMs in /tmp, as before. No dependencies.

PANELS mirrors wolinkPanels in ESP32_AP-Flasher/src/ble_filter.cpp: keep them the same.
Panel RAM: 2 bits per pixel, 4 pixels per byte, first pixel in the top bits,
00=black 01=white 10=yellow 11=red. Coordinates are the displayed image (x right, y down).
  column_major  the RAM goes column by column (portrait glass mounted sideways), else row by row
  xflip         columns, or the pixels of a row, go from the right edge to the left
  yflip         rows, or the pixels of a column, go from the bottom edge up
"""
import os
import sys

WHITE, BLACK, RED, YELLOW = (255, 255, 255), (0, 0, 0), (255, 0, 0), (255, 255, 0)

# hwType: (name, model, width, height, column_major, xflip, yflip, dispVer, confirmed on hardware)
PANELS = {
    0xD0: ('2.13"', 'Wolink BWRY', 250, 128, True, False, True, 0x0103, True),
    0xD1: ('3.5"', 'Wolink BWRY', 384, 184, True, False, True, 0x0201, True),
    0xD2: ('7.5"', 'Wolink BWRY', 800, 480, False, False, False, 0x0203, True),
    0xD3: ('3.7"', 'BLE-370BWRY', 416, 240, True, False, True, 0x0403, False),
    0xD4: ('4.2"', 'BLE-420BWRY', 400, 300, False, False, False, 0x0503, False),
}
CODE = {BLACK: 0, WHITE: 1, YELLOW: 2, RED: 3}
FROM_CODE = {0: BLACK, 1: WHITE, 2: YELLOW, 3: RED}


def classify(rgb):
    r, g, b = rgb[:3]
    if r > 180 and g > 180 and b > 180: return WHITE
    if r < 80 and g < 80 and b < 80: return BLACK
    if r > 150 and g < 100 and b < 100: return RED
    return YELLOW


# ---------------------------------------------------------------- panel RAM model

def pack(img, w, h, column_major, xflip, yflip):
    """RAM bytes for a w x h image (2D list of colours [y][x]), as the AP firmware packs them."""
    out = bytearray(w * h // 4)
    lines, length = (w, h) if column_major else (h, w)
    pos = 0
    for line in range(lines):
        for i in range(length):
            if column_major:
                x = w - 1 - line if xflip else line
                y = h - 1 - i if yflip else i
            else:
                y = h - 1 - line if yflip else line
                x = w - 1 - i if xflip else i
            out[pos >> 2] |= CODE[img[y][x]] << (6 - 2 * (pos & 3))
            pos += 1
    return bytes(out)


def show(ram, w, h, column_major, xflip, yflip):
    """What a panel with this RAM layout displays for the bytes it got (short data leaves the rest white)."""
    img = [[WHITE] * w for _ in range(h)]
    lines, length = (w, h) if column_major else (h, w)
    for pos in range(min(len(ram) * 4, w * h)):
        line, i = divmod(pos, length)
        if column_major:
            x = w - 1 - line if xflip else line
            y = h - 1 - i if yflip else i
        else:
            y = h - 1 - line if yflip else line
            x = w - 1 - i if xflip else i
        img[y][x] = FROM_CODE[(ram[pos >> 2] >> (6 - 2 * (pos & 3))) & 3]
    return img


# ---------------------------------------------------------------- test image

def _font(size, bold=True):
    from PIL import ImageFont
    names = ['DejaVuSans-Bold.ttf', 'LiberationSans-Bold.ttf', 'Arial Bold.ttf', 'arialbd.ttf'] if bold else \
            ['DejaVuSans.ttf', 'LiberationSans-Regular.ttf', 'Arial.ttf', 'arial.ttf']
    for n in names:
        for d in ['', '/usr/share/fonts/truetype/dejavu/', '/usr/share/fonts/truetype/liberation/',
                  '/Library/Fonts/', 'C:/Windows/Fonts/']:
            try:
                return ImageFont.truetype(d + n, size)
            except OSError:
                pass
    return ImageFont.load_default()


def test_image(hw_type):
    """A 4-colour image that shows orientation, mirroring, colour mapping and the edges in one photo."""
    from PIL import Image, ImageDraw
    name, model, w, h = PANELS[hw_type][:4]
    img = Image.new('RGB', (w, h), WHITE)
    d = ImageDraw.Draw(img)
    d.fontmode = '1'  # no anti-aliasing: only the 4 panel colours
    s = min(w, h)

    def text(xy, t, size, fill, anchor='mm'):
        d.text(xy, t, font=_font(size), fill=fill, anchor=anchor)

    # edges: black frame on the outermost pixels, red frame 2 px inside, ruler ticks every 10/50 px
    d.rectangle([0, 0, w - 1, h - 1], outline=BLACK)
    d.rectangle([2, 2, w - 3, h - 3], outline=RED)
    for x in range(10, w - 1, 10):
        d.line([x, 4, x, 4 + (5 if x % 50 == 0 else 2)], fill=BLACK)
    for y in range(10, h - 1, 10):
        d.line([4, y, 4 + (5 if y % 50 == 0 else 2), y], fill=BLACK)

    # corners: a different colour in each, labelled
    c = max(24, s // 5)
    m = 7
    corners = [
        ((m, m), BLACK, WHITE, 'TL'),
        ((w - m - c, m), RED, WHITE, 'TR'),
        ((m, h - m - c), YELLOW, BLACK, 'BL'),
        ((w - m - c, h - m - c), None, BLACK, 'BR'),
    ]
    for (x0, y0), fill, ink, label in corners:
        if fill is None:  # BR: black/white stripes
            for i in range(0, c, 4):
                d.rectangle([x0, y0 + i, x0 + c - 1, y0 + i + 1], fill=BLACK)
            d.rectangle([x0 + c // 6, y0 + c // 4, x0 + c - 1 - c // 6, y0 + c - 1 - c // 4], fill=WHITE)
        else:
            d.rectangle([x0, y0, x0 + c - 1, y0 + c - 1], fill=fill)
        text((x0 + c // 2, y0 + c // 2), label, c // 3, ink)

    # top: arrow and TOP, so upside down / mirrored reads at a glance
    a = max(8, s // 16)
    cx = w // 2
    d.polygon([(cx, m + 2), (cx - a, m + 2 + a), (cx + a, m + 2 + a)], fill=BLACK)
    text((cx, m + 4 + a + a // 2 + 2), 'TOP', a, BLACK)

    # middle: model, size and the hwType this firmware gives it
    ty = int(h * 0.42)
    line2 = f'{w} x {h}   hwType {hw_type:02X}'
    text((cx, ty), f'{model}  {name}', max(12, min(s // 11, w // 17)), BLACK)
    text((cx, ty + max(14, s // 9)), line2, max(10, s // 16), BLACK)
    lw = d.textlength(line2, font=_font(max(10, s // 16)))

    # bottom: the four colours, labelled
    sw = (w - 2 * (m + c) - 20) // 4
    sh = max(14, h // 7)
    sy = h - m - sh - 2
    sx = m + c + 10
    for i, (fill, ink, label) in enumerate([(BLACK, WHITE, 'BLACK'), (WHITE, BLACK, 'WHITE'),
                                            (RED, WHITE, 'RED'), (YELLOW, BLACK, 'YELLOW')]):
        x0 = sx + i * sw
        d.rectangle([x0 + 1, sy, x0 + sw - 2, sy + sh - 1], fill=fill, outline=BLACK)
        text((x0 + sw // 2, sy + sh // 2), label, max(8, min(sh // 2, sw // 6)), ink)

    # a 1-pixel checkerboard (right) and line gratings (left): a wrong scan order turns these into other patterns
    g = max(16, s // 8)
    gy = ty + max(14, s // 9) // 2 - g // 2
    gx = w - m - 8 - g
    for y in range(g):
        for x in range(g):
            if (x + y) % 2 == 0:
                img.putpixel((gx + x, gy + y), BLACK)
    for y in range(g):
        for x in range(g // 2):
            if y % 2 == 0:
                img.putpixel((m + 8 + x, gy + y), BLACK)               # horizontal lines
            if x % 2 == 0:
                img.putpixel((m + 8 + g // 2 + 2 + x, gy + y), BLACK)  # vertical lines
    return img


def to_rows(pil):
    px = pil.convert('RGB').load()
    return [[classify(px[x, y]) for x in range(pil.width)] for y in range(pil.height)]


def from_rows(rows):
    from PIL import Image
    h, w = len(rows), len(rows[0])
    img = Image.new('RGB', (w, h))
    img.putdata([p for r in rows for p in r])
    return img


def write_test_images(outdir, panels):
    os.makedirs(outdir, exist_ok=True)
    for hw in panels:
        p = PANELS[hw]
        name, model, w, h = p[:4]
        img = test_image(hw)
        rows = to_rows(img)
        assert all(px in CODE for r in rows for px in r)
        base = os.path.join(outdir, f'wolink_test_{w}x{h}_{hw:02X}')
        img.save(base + '.png')
        img.save(base + '.jpg', quality=100, subsampling=0, optimize=False, progressive=False)
        print(f'{base}.png / .jpg  {model} {name}')


def write_symptoms(outdir, panels):
    """Per panel: the correct result and what each wrong assumption looks like on the real panel."""
    from PIL import Image, ImageDraw
    os.makedirs(outdir, exist_ok=True)
    for hw in panels:
        p = PANELS[hw]
        name, model, w, h, cm, xf, yf = p[:7]
        rows = to_rows(test_image(hw))
        sent = pack(rows, w, h, cm, xf, yf)  # what the firmware sends
        cases = [('correct (the firmware as built)', (cm, xf, yf), None)]
        cases.append(('upside down: toggle xFlip and yFlip\n(or set the tag rotation to 180)', (cm, not xf, not yf), None))
        cases.append(('mirrored left/right: toggle xFlip', (cm, not xf, yf), None))
        cases.append(('mirrored top/bottom: toggle yFlip', (cm, xf, not yf), None))
        cases.append(('scan order wrong: toggle columnMajor', (not cm, xf, yf), None))
        cases.append(('scan order wrong, other corner', (not cm, not xf, not yf), None))
        # the other new panel size sent to this one (dispVer matched to the wrong panel)
        other = {0xD3: 0xD4, 0xD4: 0xD3}.get(hw)
        if other is not None:
            on, om, ow, oh, ocm, oxf, oyf = PANELS[other][:7]
            orows = to_rows(test_image(other))
            cases.append((f'got the {on} image: dispVer swapped\n({PANELS[hw][7]:#06x} vs {PANELS[other][7]:#06x})',
                          (cm, xf, yf), pack(orows, ow, oh, ocm, oxf, oyf)))
        cols = 2
        pad, cap = 12, 40
        tw, th = w, h
        sheet = Image.new('RGB', (cols * (tw + pad) + pad, ((len(cases) + cols - 1) // cols) * (th + cap + pad) + pad + 30), (235, 235, 235))
        d = ImageDraw.Draw(sheet)
        d.text((pad, 8), f'{model} {name} {w}x{h} hwType {hw:02X}: what the panel shows', font=_font(16), fill=BLACK)
        for i, (label, (acm, axf, ayf), data) in enumerate(cases):
            shown = show(sent if data is None else data, w, h, acm, axf, ayf)
            x0 = pad + (i % cols) * (tw + pad)
            y0 = 30 + pad + (i // cols) * (th + cap + pad)
            d.multiline_text((x0, y0), label, font=_font(13, bold=False), fill=BLACK, spacing=2)
            sheet.paste(from_rows(shown), (x0, y0 + cap))
            d.rectangle([x0 - 1, y0 + cap - 1, x0 + tw, y0 + cap + th], outline=(128, 128, 128))
        path = os.path.join(outdir, f'wolink_symptoms_{w}x{h}_{hw:02X}.png')
        sheet.save(path)
        print(path)


# ---------------------------------------------------------------- 7.5" bring-up history
# Source planes = makeimage.cpp output for a rotatebuffer=1 BWRY tag, column-major:
# pixel(x,y) bit at off = x*(H/8)+y//8, mask 0x80>>(y%8); p1(B/W)=1 for BLACK|YELLOW,
# p2(colour)=1 for RED|YELLOW. Each step matched a field photo:
#   pack 2bpp column-major  -> read by 2bpp row-major panel = "comb teeth"/90deg + stipple
#   pack 1bpp dual-plane row-> read by 2bpp row-major panel = 2x2 tiling + wrong colours
#   pack 2bpp row-major      -> read by 2bpp row-major panel = correct   (shipped)

def planes(img, W, H):
    bpl = H // 8; bw = bytearray(W * bpl); cl = bytearray(W * bpl)
    for x in range(W):
        for y in range(H):
            c = classify(img[y][x]); o = x * bpl + (y >> 3); m = 0x80 >> (y & 7)
            if c in (BLACK, YELLOW): bw[o] |= m
            if c in (RED, YELLOW): cl[o] |= m
    return bw, cl


def pack_2bpp(bw, cl, W, H, row_major=1, xflip=1, yflip=0, msb=1, swap_ry=0):
    bpl = H // 8; out = bytearray((W * H) // 4)
    for x in range(W):
        px = (W - 1 - x) if xflip else x
        for y in range(H):
            o = x * bpl + (y >> 3); m = 0x80 >> (y & 7)
            p1 = 1 if bw[o] & m else 0; p2 = 1 if cl[o] & m else 0
            if swap_ry and p2: p1 ^= 1
            color = ((p2 & 1) << 1) | (0 if p1 else 1)
            py = (H - 1 - y) if yflip else y
            if row_major: ob = py * (W // 4) + (px >> 2); sh = (6 - (px & 3) * 2) if msb else ((px & 3) * 2)
            else:         ob = px * (H // 4) + (py >> 2); sh = (6 - (py & 3) * 2) if msb else ((py & 3) * 2)
            out[ob] |= color << sh
    return bytes(out)


def pack_dual_row(bw, cl, W, H, inv_bw=1):
    bpl = H // 8; op = (W * H) // 8; out = bytearray(2 * op)
    for x in range(W):
        for y in range(H):
            o = x * bpl + (y >> 3); m = 0x80 >> (y & 7)
            p1 = 1 if bw[o] & m else 0; p2 = 1 if cl[o] & m else 0
            b = (0 if p1 else 1) if inv_bw else p1
            ob = y * (W // 8) + (x >> 3); om = 0x80 >> (x & 7)
            if b: out[ob] |= om
            if p2: out[op + ob] |= om
    return bytes(out)


def panel_2bpp_row(buf, W, H, xflip=1):
    """How the real panel (2bpp row-major) renders any buffer."""
    img = [[WHITE] * W for _ in range(H)]
    for X in range(W):
        px = (W - 1 - X) if xflip else X
        for Y in range(H):
            ob = Y * (W // 4) + (px >> 2); sh = 6 - (px & 3) * 2
            img[Y][X] = {0: BLACK, 1: WHITE, 2: YELLOW, 3: RED}[(buf[ob] >> sh) & 3]
    return img


def wppm(p, img, W, H): open(p, 'wb').write(f"P6\n{W} {H}\n255\n".encode() + bytes(v for r in img for px in r for v in px))


def history_image(W, H):
    img = [[WHITE] * W for _ in range(H)]
    for y in range(H):
        for x in range(W):
            if x < W * 0.06 and y < H * 0.5: img[y][x] = BLACK
            elif H * 0.44 < y < H * 0.5 and x < W * 0.3: img[y][x] = BLACK
            elif y < H * 0.05: img[y][x] = RED
            elif x > W * 0.8 and y > H * 0.8: img[y][x] = YELLOW
    return img


def history(W, H):
    img = history_image(W, H); bw, cl = planes(img, W, H)
    wppm("/tmp/wolink_original.ppm", img, W, H)
    # the bug: dual-1bpp output as the 2bpp panel renders it (= 2x2 tiling, bad colours):
    wppm("/tmp/wolink_bug_dual_on_2bpp.ppm", panel_2bpp_row(pack_dual_row(bw, cl, W, H), W, H), W, H)
    # the fix: 2bpp row-major as the same panel renders it (= clean):
    wppm("/tmp/wolink_fix_2bpp_row.ppm", panel_2bpp_row(pack_2bpp(bw, cl, W, H), W, H), W, H)
    print(f"{W}x{H}: wrote original / bug_dual_on_2bpp (2x2 tiles) / fix_2bpp_row (clean) to /tmp")


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    if len(sys.argv) > 1 and sys.argv[1] in ('testimages', 'symptoms'):
        args = [a for a in sys.argv[2:] if a != '--all']
        outdir = args[0] if args else os.path.join(here, 'testimages')
        panels = [hw for hw, p in PANELS.items() if '--all' in sys.argv or not p[8]]
        (write_test_images if sys.argv[1] == 'testimages' else write_symptoms)(outdir, panels)
    else:
        W, H = (int(sys.argv[1]), int(sys.argv[2])) if len(sys.argv) > 2 else (800, 480)
        history(W, H)
