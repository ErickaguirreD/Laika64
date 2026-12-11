# LAIKA 64 - LAIKA Launch in the "What's new" card (xb_menu.cpp news_card): its screenshots (assets/launch_promo/*.jpg,
# taken on the console with L3 + R3) and the QR code of its page, into platform/xbox360/xb_launch_promo.h.
# Run from the repository's root:
#   python platform/xbox360/tools/gen_launch_promo.py
from PIL import Image
import io, os, qrcode

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
SRC = os.path.join(ROOT, 'assets', 'launch_promo')
URL = 'https://github.com/ErickaguirreD/LaikaLaunch'
SHOTS = [('home-canales', 640, 360), ('library-3d-cases', 248, 140), ('settings', 248, 140), ('home-reloj', 248, 140)]

def jpeg(name, w, h):
    im = Image.open(os.path.join(SRC, name + '.jpg')).convert('RGB').resize((w, h), Image.LANCZOS)
    b = io.BytesIO(); im.save(b, 'JPEG', quality=86, optimize=True); return b.getvalue()

def table(name, data):
    out = ['static const unsigned char %s[%d] = {' % (name, len(data))]
    for i in range(0, len(data), 24): out.append('    ' + ', '.join('0x%02X' % c for c in data[i:i + 24]) + ',')
    return out + ['};']

if __name__ == '__main__':
    lines = ["// LAIKA 64 - LAIKA Launch's screenshots and the QR code of its page, for the news' card (tools/gen_launch_promo.py): do not edit.",
             '#ifndef XB_LAUNCH_PROMO_H', '#define XB_LAUNCH_PROMO_H', '', '#define PROMO_SHOTS %d' % len(SHOTS)]
    sizes = []
    for k, (n, w, h) in enumerate(SHOTS):
        d = jpeg(n, w, h); sizes.append(len(d))
        lines += table('s_promoShot%d' % k, d)
    lines.append('static const unsigned char *const s_promoShots[PROMO_SHOTS] = { %s };' % ', '.join('s_promoShot%d' % k for k in range(len(SHOTS))))
    lines.append('static const unsigned s_promoShotSize[PROMO_SHOTS] = { %s };' % ', '.join(str(s) for s in sizes))
    q = qrcode.QRCode(border=0, error_correction=qrcode.constants.ERROR_CORRECT_M); q.add_data(URL); q.make(fit=True)
    m = q.get_matrix()
    lines += ['', '// ' + URL + ' (each row: 1 a dark module)', '#define PROMO_QR %d' % len(m), 'static const char *const s_promoQr[PROMO_QR] = {']
    lines += ['    "%s",' % ''.join('1' if c else '0' for c in row) for row in m]
    lines += ['};', '', '#endif', '']
    open(os.path.join(ROOT, 'platform', 'xbox360', 'xb_launch_promo.h'), 'w', newline='\r\n').write('\n'.join(lines))
    print('ok', sizes, len(m))
