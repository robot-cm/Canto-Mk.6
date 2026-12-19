#!/usr/bin/env python3
"""Generate a Material Design 3 tonal palette from a single seed color.

Offline tool for Canto-Mk.6: pick one brand seed -> emit the full tonal
palette + M3 dark-theme role tokens as C macros. The firmware then ships
static token values with zero runtime color computation.

Tone is approximated with CIELAB L* (perceptually uniform lightness, which
matches M3's HCT tone closely enough for a static palette). Chroma is kept
per-palette with gamut clipping by reducing chroma at each tone.

Usage:
    python3 scripts/gen_m3_palette.py [seed_hex]      # default 0x2094FA
"""

import sys

# ---------------------------------------------------------------- color math

def srgb_to_linear(c):
    c = c / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def linear_to_srgb(c):
    c = max(0.0, min(1.0, c))
    return 12.92 * c if c <= 0.0031308 else 1.055 * (c ** (1 / 2.4)) - 0.055


def hex_to_rgb(h):
    return ((h >> 16) & 0xFF, (h >> 8) & 0xFF, h & 0xFF)


def rgb_to_hex(r, g, b):
    return (int(round(r)) << 16) | (int(round(g)) << 8) | int(round(b))


# sRGB -> XYZ (D65)
_M = (
    (0.4124564, 0.3575761, 0.1804375),
    (0.2126729, 0.7151522, 0.0721750),
    (0.0193339, 0.1191920, 0.9503041),
)
_XN, _YN, _ZN = 0.95047, 1.0, 1.08883
_EPS = (6.0 / 29.0) ** 3
_KAPPA = 3.0 * (6.0 / 29.0) ** 2


def rgb_to_lab(rgb):
    r, g, b = (srgb_to_linear(v) for v in rgb)
    x = _M[0][0] * r + _M[0][1] * g + _M[0][2] * b
    y = _M[1][0] * r + _M[1][1] * g + _M[1][2] * b
    z = _M[2][0] * r + _M[2][1] * g + _M[2][2] * b

    def f(t):
        return t ** (1 / 3) if t > _EPS else t / _KAPPA + 4.0 / 29.0

    fx, fy, fz = f(x / _XN), f(y / _YN), f(z / _ZN)
    L = 116.0 * fy - 16.0
    a = 500.0 * (fx - fy)
    bb = 200.0 * (fy - fz)
    return L, a, bb


def lab_to_linear_rgb(L, a, b):
    fy = (L + 16.0) / 116.0
    fx = a / 500.0 + fy
    fz = fy - b / 200.0

    def finv(t):
        return t ** 3 if t ** 3 > _EPS else _KAPPA * (t - 4.0 / 29.0)

    x = _XN * finv(fx)
    y = _YN * finv(fy)
    z = _ZN * finv(fz)
    # XYZ -> linear sRGB
    r = 3.2404542 * x - 1.5371385 * y - 0.4985314 * z
    g = -0.9692660 * x + 1.8760108 * y + 0.0415560 * z
    bb = 0.0556434 * x - 0.2040259 * y + 1.0572252 * z
    return r, g, bb


def in_gamut(lin):
    return all(-1e-6 <= v <= 1.0 + 1e-6 for v in lin)


def lab_to_rgb_hex(L, hue_deg, chroma):
    """Convert Lab to sRGB hex, gamut-clipping chroma while keeping L/hue."""
    import math

    rad = math.radians(hue_deg)
    lo, hi = 0.0, chroma
    best = lab_to_linear_rgb(L, 0.0, 0.0)
    for _ in range(28):
        mid = (lo + hi) / 2.0
        lin = lab_to_linear_rgb(L, mid * math.cos(rad), mid * math.sin(rad))
        if in_gamut(lin):
            best = lin
            lo = mid
        else:
            hi = mid
    r, g, b = (linear_to_srgb(v) * 255.0 for v in best)
    return rgb_to_hex(r, g, b)


# ------------------------------------------------------------ palette build

def build_palette(hue_deg, chroma, tones=(0, 4, 6, 10, 12, 17, 20, 22, 30, 40,
                                               50, 60, 70, 80, 90, 95, 98, 99, 100)):
    return {t: lab_to_rgb_hex(t, hue_deg, chroma) for t in tones}


def generate(seed_hex):
    import math

    rgb = hex_to_rgb(seed_hex)
    L, a, b = rgb_to_lab(rgb)
    hue = math.degrees(math.atan2(b, a)) % 360.0
    chroma = math.hypot(a, b)

    # M3 baseline palette chroma relations (approx, tuned for gamut safety)
    palettes = {
        "primary":         build_palette(hue, chroma),
        "secondary":       build_palette(hue, max(12.0, chroma * 0.35)),
        "tertiary":        build_palette((hue + 60.0) % 360.0,
                                         max(16.0, chroma * 0.70)),
        "neutral":         build_palette(hue, 4.0),
        "neutral_variant": build_palette(hue, 8.0),
    }

    # M3 static error palette (hue ~ 25, chroma ~ 60) - kept static per spec
    error = build_palette(25.0, 60.0)

    return {
        "seed": seed_hex,
        "seed_lab": (L, a, b),
        "palettes": palettes,
        "error": error,
    }


# --------------------------------------------------------------- dark roles

def dark_roles(pal):
    p = pal["palettes"]
    e = pal["error"]

    def tone(name, t):
        return p[name][t]

    roles = {
        "C_PRIMARY":                tone("primary", 80),
        "C_ON_PRIMARY":             tone("primary", 20),
        "C_PRIMARY_CONTAINER":      tone("primary", 30),
        "C_ON_PRIMARY_CONTAINER":   tone("primary", 90),
        "C_SECONDARY":              tone("secondary", 80),
        "C_ON_SECONDARY":           tone("secondary", 20),
        "C_SECONDARY_CONTAINER":    tone("secondary", 30),
        "C_ON_SECONDARY_CONTAINER": tone("secondary", 90),
        "C_TERTIARY":               tone("tertiary", 80),
        "C_ON_TERTIARY":            tone("tertiary", 20),
        "C_TERTIARY_CONTAINER":     tone("tertiary", 30),
        "C_ON_TERTIARY_CONTAINER":  tone("tertiary", 90),
        "C_ERROR":                  e[80],
        "C_ON_ERROR":               e[20],
        "C_ERROR_CONTAINER":        e[30],
        "C_ON_ERROR_CONTAINER":     e[90],
        "C_SURFACE":                tone("neutral", 6),
        "C_ON_SURFACE":             tone("neutral", 90),
        "C_SURFACE_VARIANT":        tone("neutral_variant", 30),
        "C_ON_SURFACE_VARIANT":     tone("neutral_variant", 80),
        "C_OUTLINE":                tone("neutral_variant", 60),
        "C_OUTLINE_VARIANT":        tone("neutral_variant", 30),
        "C_SURFACE_CONTAINER_LOWEST":  tone("neutral", 4),
        "C_SURFACE_CONTAINER_LOW":     tone("neutral", 10),
        "C_SURFACE_CONTAINER":         tone("neutral", 12),
        "C_SURFACE_CONTAINER_HIGH":    tone("neutral", 17),
        "C_SURFACE_CONTAINER_HIGHEST": tone("neutral", 22),
        "C_INVERSE_SURFACE":        tone("neutral", 90),
        "C_INVERSE_ON_SURFACE":     tone("neutral", 20),
        "C_INVERSE_PRIMARY":        tone("primary", 40),
    }
    return roles


def main():
    seed = 0x2094FA
    if len(sys.argv) > 1:
        seed = int(sys.argv[1], 0)

    pal = generate(seed)
    L, a, b = pal["seed_lab"]
    print(f"/* seed 0x{seed:06X}  Lab L*={L:.1f} a*={a:.1f} b*={b:.1f} */")
    print("/* ---- tonal palettes ---- */")
    for name, tbl in pal["palettes"].items():
        row = " ".join(f"{t}:{tbl[t]:06X}" for t in sorted(tbl))
        print(f"/* {name:15s} {row} */")
    print("/* ---- dark theme roles ---- */")
    roles = dark_roles(pal)
    for k, v in roles.items():
        print(f"#define {k:32s} lv_color_hex(0x{v:06X})")


if __name__ == "__main__":
    main()
