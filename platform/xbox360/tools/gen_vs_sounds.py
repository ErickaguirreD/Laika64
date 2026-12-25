#!/usr/bin/env python3
"""LAIKA 64 - the online VS's sound (platform/xbox360/xb_vs_sounds.h), made here: no sound files.

The VS shown when an online game starts (xb_menu.cpp online_vs_draw, proto_vs_epico.mp4 approved 2026-12-24 without
its voice): a thunder, a sword drawn for each player's band, each avatar charging and landing (an electric hit), the VS
shattering, a taiko on each second of the countdown, the last one with a reversed cymbal and a crowd. One clip for 2, 3
and 4 consoles, mono 22050 Hz, on the timeline below - the same numbers as VS_* in xb_menu.cpp.

    python platform/xbox360/tools/gen_vs_sounds.py
"""
import os
import numpy as np

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
OUT = os.path.join(ROOT, "platform", "xbox360", "xb_vs_sounds.h")
SR = 22050
TOTAL = 7.0   # VS_SECONDS: the countdown the host asks the room for

# the timeline (seconds from the countdown's start), as xb_menu.cpp's VS_*
BOLT, BANDS, AV0, STEP, CSTART, CSTEP = 0.3, 0.42, 0.8, 0.46, TOTAL - 3.6, 1.0
GO = TOTAL - 0.6


def vs_at(n):
    return AV0 + n * STEP + 0.05


rng = np.random.default_rng(23)


def n_(d):
    return int(d * SR)


def lp(x, cut):
    cut = np.broadcast_to(np.asarray(cut, dtype=float), x.shape)
    a = np.exp(-2 * np.pi * cut / SR)
    y = np.empty_like(x)
    z = 0.0
    for i in range(len(x)):
        z = (1 - a[i]) * x[i] + a[i] * z
        y[i] = z
    return y


def hp(x, cut):
    return x - lp(x, cut)


def sine(f, d):
    return np.sin(2 * np.pi * np.cumsum(np.broadcast_to(f, (n_(d),)) / SR))


def dec(d, tau):
    return np.exp(-np.arange(n_(d)) / (tau * SR))


IR = rng.standard_normal(n_(2.4)) * np.exp(-np.arange(n_(2.4)) / (0.55 * SR))
IR[:n_(0.015)] = 0
IR /= np.sqrt((IR ** 2).sum())


def verb(x, wet):
    L = len(x) + len(IR)
    nf = 1 << (L - 1).bit_length()
    w = np.fft.irfft(np.fft.rfft(x, nf) * np.fft.rfft(IR, nf), nf)[:L]
    y = np.zeros(L)
    y[:len(x)] = x
    return y * (1 - 0.4 * wet) + w * 0.5 * wet


def thunder():
    d = 2.0
    return verb(hp(rng.standard_normal(n_(d)), 2000) * dec(d, 0.05) * 0.9 + lp(rng.standard_normal(n_(d)), 180) * 9 * (dec(d, 0.6) - dec(d, 0.03)), 0.6)


def shing():
    d = 0.6
    x = sum(g * sine(np.linspace(f * 0.8, f * 1.15, n_(d)), d) * dec(d, 0.25 / r) for f, g, r in ((2400, 1, 1), (3900, 0.6, 1.4), (6100, 0.4, 2)))
    x = x * 0.5 + hp(rng.standard_normal(n_(d)), 6000) * dec(d, 0.06) * 0.6
    return verb(x * (1 - np.exp(-np.arange(n_(d)) / (0.004 * SR))), 0.35)


def charge(d=0.3):
    t = np.linspace(0, 1, n_(d))
    return (sine(300 * 2 ** (t * 2.3), d) * 0.4 + lp(rng.standard_normal(n_(d)), 500 + 5000 * t) * 1.5) * t ** 1.5


def zap_impact():
    d = 1.4
    t = np.arange(n_(d)) / SR
    zap = np.sin(2 * np.pi * 900 * t + 30 * lp(rng.standard_normal(n_(d)), 300)) * dec(d, 0.12)
    return verb(zap * 0.6 + sine(np.linspace(130, 30, n_(d)), d) * dec(d, 0.35) * 1.3 + hp(rng.standard_normal(n_(d)), 2500) * dec(d, 0.02), 0.5)


def shatter():
    d = 1.8
    x = np.zeros(n_(d))
    for _ in range(60):
        s0 = int(abs(rng.normal(0, 0.12)) * SR)
        g = sine(rng.uniform(2500, 9000), 0.12) * dec(0.12, 0.02)
        e = min(len(x), s0 + len(g))
        x[s0:e] += g[:e - s0] * rng.uniform(0.2, 0.6)
    x += hp(rng.standard_normal(n_(d)), 3000) * dec(d, 0.15) * 0.8
    x += sine(np.linspace(80, 24, n_(d)), d) * dec(d, 0.7) * 1.4 + lp(rng.standard_normal(n_(d)), 150) * 6 * dec(d, 0.5)
    return verb(x, 0.55)


def taiko(g=1.0, wet=0.4):
    d = 1.6
    return verb((sine(np.linspace(120, 58, n_(d)), d) * dec(d, 0.2) + lp(rng.standard_normal(n_(d)), 1500) * 2.5 * dec(d, 0.03)) * g, wet)


def cymbal(d, reverse):
    x = hp(hp(rng.standard_normal(n_(d)), 5000), 3000) * dec(d, 0.7) * 0.6
    return verb(x[::-1] if reverse else x, 0.3)


def crowd(d=1.2):
    t = np.linspace(0, 1, n_(d))
    x = lp(hp(rng.standard_normal(n_(d)), 300), 2200) * 2.5 * (0.7 + 0.3 * lp(rng.standard_normal(n_(d)), 6) * 20)
    return verb(x * np.minimum(1, t * 6) * np.exp(-np.maximum(0, t - 0.4) * 3), 0.5)


def clip(n):
    a = np.zeros(n_(TOTAL + 3.0))

    def put(x, t, g=1.0):
        s = n_(t)
        e = min(len(a), s + len(x))
        a[s:e] += g * x[:e - s]
    put(thunder(), BOLT, 0.8)
    for k in range(n):
        put(shing(), BANDS + 0.07 * k, 0.6)
        put(charge(), AV0 + STEP * k, 0.6)
        put(zap_impact(), AV0 + STEP * k + 0.3, 0.9)
    put(shatter(), vs_at(n) + 0.12, 1.0)
    for k in range(3):
        put(taiko(1.0, 0.3 + 0.15 * k), CSTART + CSTEP * k, 0.8)
    put(cymbal(0.8, True), GO - 0.8, 0.6)
    put(taiko(1.4, 0.7), GO, 0.95)
    put(cymbal(1.5, False), GO, 0.6)
    put(crowd(), GO, 0.7)
    a = a[:n_(TOTAL)]
    a[-n_(0.15):] *= np.linspace(1, 0, n_(0.15))   # (the game takes over)
    a = np.tanh(a / (np.max(np.abs(a)) + 1e-9) * 1.7) * 0.9
    return (a * 32767).astype(np.int16)


def ready_clip():
    # a player ready (the room, xb_menu.cpp seat_ready_fx): the pillar's charge, the electric landing, a latch locking,
    # the "LISTO!" stamp's thud - 1.6 s
    a = np.zeros(n_(2.6))

    def put(x, t, g=1.0):
        s = n_(t)
        e = min(len(a), s + len(x))
        a[s:e] += g * x[:e - s]
    put(charge(0.3), 0.0, 0.6)
    put(zap_impact(), 0.3, 0.8)
    d = 1.0
    click = hp(rng.standard_normal(n_(d)), 3000) * dec(d, 0.006)
    latch = click + np.roll(click, n_(0.06)) * 0.7 + sine(np.linspace(150, 60, n_(d)), d) * dec(d, 0.12) * 1.2
    chord = sum(sine(f, d) * dec(d, 0.4) for f in (523, 659, 784, 1046)) * 0.18
    put(verb(latch + chord, 0.45), 0.6, 0.8)
    a = a[:n_(1.6)]
    a[-n_(0.1):] *= np.linspace(1, 0, n_(0.1))
    a = np.tanh(a / (np.max(np.abs(a)) + 1e-9) * 1.5) * 0.85
    return (a * 32767).astype(np.int16)


def main():
    lines = ["// GENERATED by tools/gen_vs_sounds.py - do not edit. The online VS's sound: 2, 3 and 4 consoles, mono "
             "%d Hz, %.1f s." % (SR, TOTAL), "#define VS_SOUND_RATE %d" % SR]
    for n in (2, 3, 4):
        pcm = clip(n)
        lines.append("static const short s_vsSound%d[%d] = {" % (n, len(pcm)))
        for i in range(0, len(pcm), 24):
            lines.append(",".join(str(int(v)) for v in pcm[i:i + 24]) + ",")
        lines.append("};")
    pcm = ready_clip()
    lines.append("static const short s_readySound[%d] = {" % len(pcm))
    for i in range(0, len(pcm), 24):
        lines.append(",".join(str(int(v)) for v in pcm[i:i + 24]) + ",")
    lines.append("};")
    with open(OUT, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote", OUT)


if __name__ == "__main__":
    main()
