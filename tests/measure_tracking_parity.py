#!/usr/bin/env python3
"""CoreType Apple CoreText Tracking & Size-Adaptive XAdvDevice Parity Harness.

Two modes:
  1. --spec-check (dependency-free): verifies build_fonts.py Text & Display tracking specs
     and ppem HintingDevice bands against Apple's SF Pro `trak` reference table (2048 UPM).
  2. --raw-sfpro <SF-Pro.ttf> --fonts-dir <out_dir> (requires fontTools + uharfbuzz):
     shapes real UI strings via HarfBuzz mirroring Android Minikin (scale=ppem*64, ppem=int(pt*d))
     across Xiaomi's universal 400–480 dpi (2.5x–3.0x) range and asserts width parity against
     Apple CoreText for BOTH Text (opsz=17) and Display (opsz=28).
"""

import argparse
import math
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import build_fonts  # noqa: E402

# Official Apple SF-Pro.ttf `trak` table (horizData track=0.0, 2048 UPM)
APPLE_TRAK_UPM = {
    6.0: 82,
    9.0: 38,
    10.0: 24,
    11.0: 12,
    12.0: 0,
    13.0: -12,
    14.0: -22,
    15.0: -32,
    16.0: -40,
    17.0: -52,
    20.0: -46,
    22.0: -24,
    24.0: 6,
    28.0: 28,
    32.0: 26,
    36.0: 21,
}

# Typical HyperOS / Android UI size distribution (11..17sp)
UI_SIZE_WEIGHTS = {
    11: 0.05,
    12: 0.15,
    13: 0.20,
    14: 0.30,
    15: 0.20,
    16: 0.07,
    17: 0.03,
}

# Universal Xiaomi density scales: 400, 440, 450, 480 dpi
XIAOMI_DENSITIES = (2.5, 2.75, 2.8125, 3.0)

TEST_STRINGS = {
    "ui": "Transfer items from your old device",
    "pangram": "The quick brown fox jumps over the lazy dog",
    "short": "Bluetooth",
    "digits": "12:34 0123456789 $1,299.50",
}


def apple_trak_units(pt: float) -> float:
    sizes = sorted(APPLE_TRAK_UPM)
    if pt <= sizes[0]:
        return float(APPLE_TRAK_UPM[sizes[0]])
    if pt >= sizes[-1]:
        return float(APPLE_TRAK_UPM[sizes[-1]])
    for a, b in zip(sizes, sizes[1:]):
        if a <= pt <= b:
            frac = (pt - a) / (b - a)
            return APPLE_TRAK_UPM[a] + frac * (APPLE_TRAK_UPM[b] - APPLE_TRAK_UPM[a])
    return 0.0


def run_spec_check() -> int:
    text_specs = [s for s in build_fonts.OPTICAL_SPECS if s["out"] == "CoreType-SFPro-Text.ttf"]
    disp_specs = [s for s in build_fonts.OPTICAL_SPECS if s["out"] == "CoreType-SFPro-Display.ttf"]
    assert len(text_specs) == 1, "Missing CoreType-SFPro-Text.ttf in OPTICAL_SPECS"
    assert len(disp_specs) == 1, "Missing CoreType-SFPro-Display.ttf in OPTICAL_SPECS"

    base_text = text_specs[0]["track_units"]
    base_disp = disp_specs[0]["track_units"]

    # Text base must lie in universal 12-17sp minimax window
    assert -34 <= base_text <= -22, (
        f"Text base track_units={base_text} outside universal 12-17sp parity window [-34, -22]"
    )
    # Display base must be positive (+6..+28) matching Apple's opsz=28 trak at 24..36pt
    assert 6 <= base_disp <= 28, (
        f"Display base track_units={base_disp} outside Apple 24-36pt trak window [+6, +28]"
    )

    # Text weight-adaptive tiers must open monotonically: Regular < Medium < Bold < Heavy <= 0
    by_label = {r["label"]: r["track_units"] for r in build_fonts.TEXT_WEIGHT_VARIATIONS}
    tiers = [base_text, by_label["Text-Medium"], by_label["Text-Bold"], by_label["Text-Heavy"]]
    assert all(tiers[i] < tiers[i + 1] for i in range(len(tiers) - 1)) and tiers[-1] <= 0, (
        f"Text weight tracking tiers not strictly monotonic: {tiers}"
    )

    # Verify ppem HintingDevice bands exist and have valid non-overlapping ranges
    assert text_specs[0].get("ppem_device_bands") == build_fonts.TEXT_PPEM_DEVICE_BANDS
    assert disp_specs[0].get("ppem_device_bands") == build_fonts.DISPLAY_PPEM_DEVICE_BANDS
    assert all(lo <= hi and px < 0 for lo, hi, px in build_fonts.TEXT_PPEM_DEVICE_BANDS)
    assert all(lo <= hi and px > 0 for lo, hi, px in build_fonts.DISPLAY_PPEM_DEVICE_BANDS)

    apple_mean_12_17 = sum(apple_trak_units(pt) for pt in range(12, 18)) / 6.0
    assert abs(base_text - apple_mean_12_17) <= 6.0, (
        f"Text track_units={base_text} deviates >6 UPM from 12-17pt Apple mean ({apple_mean_12_17:.1f})"
    )

    print(
        f"[PASS] Tracking & XAdvDevice spec check OK: Text={tiers} UPM, "
        f"Display=+{base_disp} UPM (Apple 12-17pt mean={apple_mean_12_17:.1f} UPM)"
    )
    return 0


def run_harfbuzz_check(raw_sfpro: Path, fonts_dir: Path) -> int:
    import uharfbuzz as hb
    from fontTools.ttLib import TTFont

    text_ttf = fonts_dir / "CoreType-SFPro-Text.ttf"
    disp_ttf = fonts_dir / "CoreType-SFPro-Display.ttf"
    for p in (raw_sfpro, text_ttf, disp_ttf):
        if not p.is_file():
            raise FileNotFoundError(f"Required font not found: {p}")

    raw_tt = TTFont(str(raw_sfpro), lazy=True)
    upem = raw_tt["head"].unitsPerEm
    raw_face = hb.Face(hb.Blob.from_file_path(str(raw_sfpro)))
    text_face = hb.Face(hb.Blob.from_file_path(str(text_ttf)))
    disp_face = hb.Face(hb.Blob.from_file_path(str(disp_ttf)))

    def shape_minikin_em(face, text, variations, ppem):
        font = hb.Font(face)
        font.ppem = (int(ppem), int(ppem))
        font.scale = (int(ppem) * 64, int(ppem) * 64)
        font.set_variations(variations)
        buf = hb.Buffer()
        buf.add_str(text)
        buf.guess_segment_properties()
        hb.shape(font, buf, {"kern": True, "liga": True, "calt": True})
        return sum(p.x_advance for p in buf.glyph_positions) / (int(ppem) * 64.0), len(buf.glyph_infos)

    def apple_em(text, pt, wght):
        opsz = max(17.0, min(28.0, float(pt)))
        a_base, n = shape_minikin_em(raw_face, text, {"opsz": opsz, "wght": wght, "wdth": 100}, 100)
        return a_base + n * apple_trak_units(pt) / upem

    s_ui = TEST_STRINGS["ui"]

    # 1. Text (opsz=17, wght=400) across 11..34pt at Xiaomi 2.8125x (450 dpi) + worst across 2.5x..3.0x
    print("== CoreType Text (wght=400, ppem-adaptive XAdvDevice) vs Apple CoreText (%) ==")
    print("pt   |  d=2.50   d=2.75   d=2.81   d=3.00")
    ui_errs_450 = {}
    large_text_worst = 0.0
    for pt in (11, 12, 13, 14, 15, 16, 17, 20, 24, 28, 34):
        a_w = apple_em(s_ui, pt, 400)
        cols = []
        for d in XIAOMI_DENSITIES:
            c_w, _ = shape_minikin_em(text_face, s_ui, {"wght": 400, "wdth": 100}, int(pt * d))
            err = (c_w - a_w) / a_w * 100.0
            if d == 2.8125:
                ui_errs_450[pt] = err
            if pt >= 24:
                large_text_worst = max(large_text_worst, abs(err))
            cols.append(f"{err:+7.2f}")
        print(f"{pt:>3}  | " + "  ".join(cols))

    wrms = math.sqrt(sum(w * (ui_errs_450[pt] ** 2) for pt, w in UI_SIZE_WEIGHTS.items()))
    max_12_17 = max(abs(ui_errs_450[pt]) for pt in range(12, 18))
    print(f"Text Summary (450dpi): weighted_RMS(11-17pt)={wrms:.2f}%, max_abs(12-17pt)={max_12_17:.2f}%, max_large(24-34pt,all_dpi)={large_text_worst:.2f}%")

    assert wrms < 2.0, f"Text weighted RMS {wrms:.2f}% exceeds 2.0%"
    assert max_12_17 <= 3.1, f"Text max 12-17pt error {max_12_17:.2f}% exceeds 3.1%"
    assert abs(ui_errs_450[14]) <= 1.2 and abs(ui_errs_450[15]) <= 1.2
    assert large_text_worst <= 6.8, f"Large Text (24-34pt) worst error {large_text_worst:.2f}% exceeds 6.8%"

    # 2. Display (opsz=28, wght=700) across 14..34pt at Xiaomi 2.5x..3.0x
    print("\n== CoreType Display (wght=700, +16/+18 UPM + ppem XAdvDevice) vs Apple CoreText (%) ==")
    print("pt   |  d=2.50   d=2.75   d=2.81   d=3.00")
    disp_headline_worst = 0.0
    disp_small_bold_worst = 0.0
    for pt in (14, 15, 16, 17, 20, 24, 28, 34):
        a_w = apple_em(s_ui, pt, 700)
        cols = []
        for d in XIAOMI_DENSITIES:
            c_w, _ = shape_minikin_em(disp_face, s_ui, {"wght": 700, "wdth": 100}, int(pt * d))
            err = (c_w - a_w) / a_w * 100.0
            if pt >= 24:
                disp_headline_worst = max(disp_headline_worst, abs(err))
            elif pt <= 17:
                disp_small_bold_worst = max(disp_small_bold_worst, abs(err))
            cols.append(f"{err:+7.2f}")
        print(f"{pt:>3}  | " + "  ".join(cols))

    print(f"Display Summary (all Xiaomi dpi): max_headline(24-34pt)={disp_headline_worst:.2f}%, max_small_bold(14-17pt)={disp_small_bold_worst:.2f}%")
    assert disp_headline_worst <= 2.2, f"Display headline error {disp_headline_worst:.2f}% exceeds 2.2%"
    assert disp_small_bold_worst <= 5.5, f"Display small-bold error {disp_small_bold_worst:.2f}% exceeds 5.5%"

    # 3. Verify XAdvDevice is genuinely active in HarfBuzz (width changes at ppem boundary)
    w_t_body, _ = shape_minikin_em(text_face, s_ui, {"wght": 400, "wdth": 100}, 42)
    w_t_hero, _ = shape_minikin_em(text_face, s_ui, {"wght": 400, "wdth": 100}, 80)
    assert w_t_hero < w_t_body - 0.3, f"Text XAdvDevice did not tighten large ppem: body={w_t_body:.4f}, hero={w_t_hero:.4f}"

    w_d_small, _ = shape_minikin_em(disp_face, s_ui, {"wght": 700, "wdth": 100}, 42)
    w_d_hero, _ = shape_minikin_em(disp_face, s_ui, {"wght": 700, "wdth": 100}, 80)
    assert w_d_small > w_d_hero + 0.3, f"Display XAdvDevice did not open small ppem: small={w_d_small:.4f}, hero={w_d_hero:.4f}"

    print("[PASS] HarfBuzz CoreText & ppem XAdvDevice parity audit PASSED")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="CoreType Apple CoreText tracking parity harness.")
    parser.add_argument("--spec-check", action="store_true", help="Run dependency-free spec check")
    parser.add_argument("--raw-sfpro", type=Path, help="Path to Apple SF-Pro.ttf")
    parser.add_argument("--fonts-dir", type=Path, help="Directory containing built CoreType-*.ttf")
    args = parser.parse_args()

    if args.spec_check or (not args.raw_sfpro and not args.fonts_dir):
        rc = run_spec_check()
        if rc != 0 or not (args.raw_sfpro and args.fonts_dir):
            return rc
    return run_harfbuzz_check(args.raw_sfpro, args.fonts_dir)


if __name__ == "__main__":
    raise SystemExit(main())
