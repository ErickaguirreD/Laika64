# LAIKA 64 - the intro's emblem in parts (xb_menu.cpp wiz_splash): Laika alone (her head, the red mane, the blue
# shards, the black outline), the N64 cubes alone (what is behind her) and the cubes' edges (a white line, for the
# intro that draws them in light), from LOGO LAIKA 64.png, each the same square (on top of each other they are the
# emblem). Writes platform/xbox360/xb_intro_parts.h. Run from the repository's root:
#   python platform/xbox360/tools/gen_intro_parts.py
from PIL import Image, ImageDraw, ImageFilter, ImageChops
import io, os
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
SIDE = 320
# Laika's outline in the emblem (LOGO LAIKA 64.png cut at 60, 60), traced by hand
POLY = [(363, 50), (373, 44), (384, 54), (398, 130), (406, 142), (420, 110), (452, 58), (466, 52), (478, 62), (480, 196),
        (522, 222), (566, 258), (604, 314), (638, 330), (626, 362), (600, 382), (560, 390), (520, 388), (492, 396), (470, 414),
        (456, 456), (448, 520), (444, 596), (430, 600), (406, 556), (372, 512), (336, 524), (304, 552), (276, 576), (262, 566),
        (232, 528), (208, 494), (190, 470), (194, 446), (214, 396), (250, 310), (292, 214), (330, 128)]

def parts():
    src = Image.open(os.path.join(ROOT, 'LOGO LAIKA 64.png')).convert('RGBA')
    em = src.crop((60, 60, 720, 690))
    m = Image.new('L', em.size, 0)
    ImageDraw.Draw(m).polygon(POLY, fill=255)
    a = np.array(em).astype(np.float32)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    mx = np.maximum(np.maximum(r, g), b)
    mn = np.minimum(np.minimum(r, g), b)
    sat = np.where(mx > 0, (mx - mn) / np.maximum(mx, 1), 0)
    yellow = (r > 150) & (g > 120) & (b < 110) & (sat > 0.4)
    green = (g > r * 1.4) & (g > b * 1.4) & (g > 60) & (sat > 0.4)
    cube = Image.fromarray(((yellow | green) * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(3))
    keep = ImageChops.subtract(m, cube).filter(ImageFilter.GaussianBlur(0.8))   # inside her outline, not a cube's colour
    laika = em.copy()
    laika.putalpha(ImageChops.multiply(keep, em.split()[3]))
    cubes = em.copy()
    cubes.putalpha(ImageChops.multiply(ImageChops.invert(keep), em.split()[3]))
    edge = cubes.split()[3].filter(ImageFilter.FIND_EDGES).point(lambda v: 255 if v > 60 else 0).filter(ImageFilter.MaxFilter(5))
    clip = Image.new('L', edge.size, 0)
    ImageDraw.Draw(clip).rectangle([4, 4, edge.width - 5, edge.height - 5], fill=255)
    edge = ImageChops.multiply(edge, clip).filter(ImageFilter.GaussianBlur(1.0))
    edges = Image.new('RGBA', em.size, (255, 255, 255, 0))
    edges.putalpha(edge)
    # all three in the same clear square round the emblem (as UiLaikaEmblem centres the mark)
    box = em.split()[3].getbbox()
    side = max(box[2] - box[0], box[3] - box[1])
    out = []
    for im in (laika, cubes, edges):
        sq = Image.new('RGBA', (side, side), (0, 0, 0, 0))
        sq.paste(im.crop(box), ((side - (box[2] - box[0])) // 2, (side - (box[3] - box[1])) // 2))
        out.append(sq.resize((SIDE, SIDE), Image.LANCZOS))
    return out

def png(im):
    b = io.BytesIO()
    im.save(b, 'PNG', optimize=True)
    return b.getvalue()

def table(name, data):
    out = ['static const unsigned char %s[%d] = {' % (name, len(data))]
    for i in range(0, len(data), 24): out.append('    ' + ', '.join('0x%02X' % c for c in data[i:i + 24]) + ',')
    return out + ['};']

if __name__ == '__main__':
    names = ['s_introLaikaPng', 's_introCubesPng', 's_introEdgesPng']
    lines = ["// LAIKA 64 - the intro's emblem in parts: Laika, the cubes behind her, their edges (tools/gen_intro_parts.py): do not edit.",
             '#ifndef XB_INTRO_PARTS_H', '#define XB_INTRO_PARTS_H', '', '#define INTRO_PART_SIDE %d' % SIDE]
    sizes = []
    for n, im in zip(names, parts()):
        d = png(im)
        sizes.append(len(d))
        lines += table(n, d)
    lines += ['', '#endif', '']
    open(os.path.join(ROOT, 'platform', 'xbox360', 'xb_intro_parts.h'), 'w', newline='\r\n').write('\n'.join(lines))
    print('ok', sizes)
