#!/usr/bin/env python3
"""CoreType Apple CoreText Tracking Parity Harness & Regression Check.

Two modes:
  1. --spec-check (dependency-free): verifies build_fonts.py tracking specs against
     Apple's SF Pro `trak` reference table (2048 UPM) and checks strict monotonicity.
  2. --raw-sfpro <SF-Pro.ttf> --fonts-dir <out_dir> (requires fontTools + uharfbuzz):
     shapes real UI strings via HarfBuzz mirroring Android Minikin (ppem only, no ptem)
     and asserts width parity against Apple CoreText across 12–17pt.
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
    assert len(text_specs) == 1, "Missing CoreType-SFPro-Text.ttf in OPTICAL_SPECS"
    base_track = text_specs[0]["track_units"]

    # Must lie in the universal 12-17sp minimax window (not over-tightened to -48)
    assert -34 <= base_track <= -22, (
        f"Text base track_units={base_track} outside universal 12-17sp parity window [-34, -22]"
    )

    # Weight-adaptive tiers must open monotonically: Regular < Medium < Bold < Heavy <= 0
    by_label = {r["label"]: r["track_units"] for r in build_fonts.TEXT_WEIGHT_VARIATIONS}
    tiers = [base_track, by_label["Text-Medium"], by_label["Text-Bold"], by_label["Text-Heavy"]]
    assert all(tiers[i] < tiers[i + 1] for i in range(len(tiers) - 1)) and tiers[-1] <= 0, (
        f"Text weight tracking tiers not strictly monotonic: {tiers}"
    )

    # Verify unweighted 12..17pt Apple mean is close to base_track
    apple_mean_12_17 = sum(apple_trak_units(pt) for pt in range(12, 18)) / 6.0
    assert abs(base_track - apple_mean_12_17) <= 6.0, (
        f"Text track_units={base_track} deviates >6 UPM from 12-17pt Apple mean ({apple_mean_12_17:.1f})"
    )

    print(
        f"[PASS] Tracking parity spec check OK: Text tiers={tiers} UPM "
        f"(Apple 12-17pt mean={apple_mean_12_17:.1f} UPM)"
    )
    return 0


def run_harfbuzz_check(raw_sfpro: Path, fonts_dir: Path) -> int:
    import uharfbuzz as hb
    from fontTools.ttLib import TTFont

    text_ttf = fonts_dir / "CoreType-SFPro-Text.ttf"
    if not raw_sfpro.is_file():
        raise FileNotFoundError(f"Raw SF-Pro.ttf not found: {raw_sfpro}")
    if not text_ttf.is_file():
        raise FileNotFoundError(f"Built CoreType-SFPro-Text.ttf not found: {text_ttf}")

    raw_tt = TTFont(str(raw_sfpro), lazy=True)
    upem = raw_tt["head"].unitsPerEm
    raw_face = hb.Face(hb.Blob.from_file_path(str(raw_sfpro)))
    text_face = hb.Face(hb.Blob.from_file_path(str(text_ttf)))

    def shape_em(face, text, variations, ppem=100):
        font = hb.Font(face)
        font.scale = (face.upem, face.upem)
        font.ppem = (ppem, ppem)
        font.set_variations(variations)
        buf = hb.Buffer()
        buf.add_str(text)
        buf.guess_segment_properties()
        hb.shape(font, buf, {"kern": True, "liga": True, "calt": True})
        return sum(p.x_advance for p in buf.glyph_positions) / face.upem, len(buf.glyph_infos)

    print("== CoreType Text (wght=400) vs Apple CoreText width error (%) ==")
    print("pt  trak_apple  " + "  ".join(f"{k:>8}" for k in TEST_STRINGS))
    ui_errs = {}
    for pt in (11, 12, 13, 14, 15, 16, 17):
        row = []
        for name, s in TEST_STRINGS.items():
            a_base, n = shape_em(raw_face, s, {"opsz": 17.0, "wght": 400, "wdth": 100})
            a_w = a_base + n * apple_trak_units(pt) / upem
            c_w, _ = shape_em(text_face, s, {"wght": 400, "wdth": 100})
            err = (c_w - a_w) / a_w * 100.0
            if name == "ui":
                ui_errs[pt] = err
            row.append(f"{err:+8.2f}")
        print(f"{pt:>3} {apple_trak_units(pt):+9.1f}u  " + "  ".join(row))

    wrms = math.sqrt(sum(w * (ui_errs[pt] ** 2) for pt, w in UI_SIZE_WEIGHTS.items()))
    max_12_17 = max(abs(ui_errs[pt]) for pt in range(12, 18))
    print(f"Summary (ui): weighted_RMS(11-17pt)={wrms:.2f}%, max_abs(12-17pt)={max_12_17:.2f}%")

    assert wrms < 2.0, f"Weighted RMS error {wrms:.2f}% exceeds 2.0% threshold"
    assert max_12_17 <= 3.1, f"Max 12-17pt error {max_12_17:.2f}% exceeds 3.1% threshold"
    assert abs(ui_errs[14]) <= 1.2 and abs(ui_errs[15]) <= 1.2, (
        f"14-15pt body error out of bounds: 14pt={ui_errs[14]:+.2f}%, 15pt={ui_errs[15]:+.2f}%"
    )
    print("[PASS] HarfBuzz CoreText parity audit PASSED")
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
