# Makes xb_globe.h: which of GLOBE_DOTS points spread evenly over a sphere (a Fibonacci spiral) are land, and where
# each country of the flags is (its middle, longitude and latitude) - the online hub's globe (xb_menu.cpp globe_draw).
# The land from Natural Earth's 1:50m land outlines (public domain, naturalearthdata.com):
#   python gen_globe.py path\to\ne_50m_land.geojson
import json, math, os, sys
from PIL import Image, ImageDraw

DOTS = 10000
# the countries of xb_country_flags.h, their middle (longitude, latitude)
PLACES = [("MX", -102.5, 23.6), ("US", -98.5, 39.8), ("ES", -3.7, 40.4), ("AR", -64.0, -34.0), ("CO", -74.3, 4.6), ("CL", -71.0, -33.4),
          ("PE", -75.0, -9.2), ("VE", -66.6, 7.1), ("EC", -78.5, -1.8), ("GT", -90.2, 15.8), ("CU", -79.5, 21.5), ("BO", -64.7, -16.3),
          ("DO", -70.2, 18.7), ("HN", -86.2, 14.8), ("PY", -58.4, -23.4), ("SV", -88.9, 13.8), ("NI", -85.2, 12.9), ("CR", -84.1, 9.9),
          ("PA", -80.1, 8.5), ("UY", -56.0, -32.8), ("PR", -66.5, 18.2), ("BR", -51.9, -14.2), ("CA", -106.3, 56.1), ("FR", 2.2, 46.6),
          ("DE", 10.4, 51.2), ("IT", 12.6, 42.5), ("PT", -8.2, 39.6), ("GB", -2.0, 54.0), ("RU", 37.6, 55.8), ("JP", 138.3, 36.2),
          ("KR", 127.8, 36.5), ("CN", 104.2, 35.9), ("AU", 133.8, -25.3), ("NL", 5.3, 52.1), ("PL", 19.1, 51.9), ("SE", 18.6, 60.1),
          ("TR", 35.2, 39.0), ("SA", 45.1, 23.9), ("EG", 30.8, 26.8), ("MA", -7.1, 31.8), ("IN", 78.9, 20.6), ("PH", 121.8, 12.9),
          ("TW", 121.0, 23.7)]

def main(path):
    ne = json.load(open(path, encoding='utf-8'))
    mw, mh = 2880, 1440
    land = Image.new('L', (mw, mh), 0)
    d = ImageDraw.Draw(land)
    for f in ne['features']:
        g = f['geometry']
        for poly in (g['coordinates'] if g['type'] == 'MultiPolygon' else [g['coordinates']]):
            for k, ring in enumerate(poly):
                pts = [((lon + 180) / 360 * mw, (90 - lat) / 180 * mh) for lon, lat in ring]
                if len(pts) > 2: d.polygon(pts, fill=0 if k else 255)
    bits = bytearray((DOTS + 7) // 8)
    n = 0
    for i in range(DOTS):
        y = 1 - 2 * (i + 0.5) / DOTS
        lat = math.degrees(math.asin(y))
        lon = (math.degrees(i * 2.39996323) % 360) - 180
        if land.getpixel((min(mw - 1, int((lon + 180) / 360 * mw)), min(mh - 1, int((90 - lat) / 180 * mh)))):
            bits[i >> 3] |= 1 << (i & 7)
            n += 1
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'xb_globe.h')
    with open(out, 'w', newline='\r\n') as o:
        o.write('// Made by tools/gen_globe.py (Natural Earth 1:50m land, public domain): the online hub\'s globe.\n')
        o.write('// Dot i of GLOBE_DOTS: y = 1 - 2 (i + 0.5) / GLOBE_DOTS, longitude i * 2.39996323 rad (a Fibonacci spiral);\n')
        o.write('// land when bit i of s_globeLand is set (%d of them). s_globePlaces: each flag country\'s middle.\n' % n)
        o.write('#pragma once\n#define GLOBE_DOTS %d\n' % DOTS)
        o.write('static const unsigned char s_globeLand[%d] = {\n' % len(bits))
        for i in range(0, len(bits), 24):
            o.write('    ' + ', '.join('0x%02X' % b for b in bits[i:i + 24]) + ',\n')
        o.write('};\n')
        o.write('struct GlobePlace { const char *code; float lon, lat; };\n')
        o.write('#define GLOBE_PLACES %d\n' % len(PLACES))
        o.write('static const GlobePlace s_globePlaces[GLOBE_PLACES] = {\n')
        for i in range(0, len(PLACES), 6):
            o.write('    ' + ' '.join('{ "%s", %.1ff, %.1ff },' % p for p in PLACES[i:i + 6]) + '\n')
        o.write('};\n')
        o.write('#define GLOBE_HOME_LON -110.96f   // LAIKA\'s home (Hermosillo, Sonora): "LAIKA Server" on the globe\n')
        o.write('#define GLOBE_HOME_LAT 29.07f\n')
    print('wrote', out, n, 'land dots of', DOTS)

if __name__ == '__main__':
    main(sys.argv[1])
