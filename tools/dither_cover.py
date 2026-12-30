"""Offline 6-color Spectra 6 cover preprocessor for M5Stack PaperColor.

Core image processing functions (`fit_cover`, `quantize_nearest`,
`quantize_floyd_steinberg`, `encode_jpeg_under_limit`, `process_cover`) are
decoupled from the CLI entry point so they can be imported directly by a local
web publisher or cloud backend.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import io
from pathlib import Path
import time

import numpy as np
from PIL import Image, ImageOps

DEFAULT_WIDTH = 400
DEFAULT_HEIGHT = 600
# Matches `wallpaperMaxBytes` in firmware/firmware_config.h (128 KiB).
DEFAULT_MAX_BYTES = 128 * 1024

# Aligned with `epd_palette[]` in M5GFX Panel_ED2208.cpp (epd_fastest uses
# unweighted RGB squared Euclidean distance against this exact table).
EPD_PALETTE = np.array([
    [0, 0, 0],        # 0x0: EPD_BLACK
    [255, 255, 255],  # 0x1: EPD_WHITE
    [255, 243, 56],   # 0x2: EPD_YELLOW
    [191, 0, 0],      # 0x3: EPD_RED
    [100, 64, 255],   # 0x5: EPD_BLUE
    [67, 138, 28],    # 0x6: EPD_GREEN
], dtype=np.uint8)


@dataclass(frozen=True)
class CoverResult:
    """Processed cover image bytes plus diagnostics."""

    mode: str
    width: int
    height: int
    jpeg_bytes: bytes
    quality: int
    subsampling: int
    unique_colors: int
    roundtrip_fidelity: float
    elapsed_ms: float
    rgb_array: np.ndarray


def fit_cover(
    img: Image.Image,
    target_w: int = DEFAULT_WIDTH,
    target_h: int = DEFAULT_HEIGHT,
) -> Image.Image:
    """Apply EXIF orientation, scale proportionally, and center-crop to exact size."""
    img = ImageOps.exif_transpose(img).convert("RGB")
    w, h = img.size
    scale = max(target_w / w, target_h / h)
    new_w = max(target_w, round(w * scale))
    new_h = max(target_h, round(h * scale))
    resized = img.resize((new_w, new_h), Image.Resampling.LANCZOS)

    left = (new_w - target_w) // 2
    top = (new_h - target_h) // 2
    return resized.crop((left, top, left + target_w, top + target_h))


def quantize_nearest(
    rgb_arr: np.ndarray,
    palette: np.ndarray = EPD_PALETTE,
) -> np.ndarray:
    """Map each RGB pixel to the nearest palette color (unweighted squared Euclidean)."""
    diff = (
        rgb_arr[:, :, None, :].astype(np.int32)
        - palette[None, None, :, :].astype(np.int32)
    )
    dist2 = np.sum(diff * diff, axis=-1)
    indices = np.argmin(dist2, axis=-1)
    return palette[indices].astype(np.uint8)


def rgb_to_lab(rgb: np.ndarray) -> np.ndarray:
    """Convert sRGB (0..255, shape (..., 3)) to CIE L*a*b* (D65 illuminant)."""
    c = np.asarray(rgb, dtype=np.float64) / 255.0
    linear = np.where(c > 0.04045, ((c + 0.055) / 1.055) ** 2.4, c / 12.92)

    x = (
        linear[..., 0] * 0.4124564
        + linear[..., 1] * 0.3575761
        + linear[..., 2] * 0.1804375
    ) / 0.95047
    y = (
        linear[..., 0] * 0.2126729
        + linear[..., 1] * 0.7151522
        + linear[..., 2] * 0.0721750
    )
    z = (
        linear[..., 0] * 0.0193339
        + linear[..., 1] * 0.1191920
        + linear[..., 2] * 0.9503041
    ) / 1.08883

    eps = 216.0 / 24389.0
    kappa = 24389.0 / 27.0
    fx = np.where(x > eps, np.cbrt(x), (kappa * x + 16.0) / 116.0)
    fy = np.where(y > eps, np.cbrt(y), (kappa * y + 16.0) / 116.0)
    fz = np.where(z > eps, np.cbrt(z), (kappa * z + 16.0) / 116.0)

    L = 116.0 * fy - 16.0
    a = 500.0 * (fx - fy)
    b = 200.0 * (fy - fz)
    return np.stack((L, a, b), axis=-1)


def quantize_floyd_steinberg(
    rgb_arr: np.ndarray,
    palette: np.ndarray = EPD_PALETTE,
    serpentine: bool = True,
    use_lab: bool = True,
    strength: float = 0.85,
) -> np.ndarray:
    """Apply 2D Floyd-Steinberg error diffusion against the 6-color palette.

    Args:
        serpentine: Alternate left-to-right / right-to-left scanlines to break
            diagonal grid patterns in flat or gradient areas.
        use_lab: Perform nearest-color matching and error diffusion in CIE
            L*a*b* perceptual space (avoids neutral gray mapping to EPD_GREEN
            in RGB space), while still outputting exact `palette` RGB values.
        strength: Error diffusion damping factor in (0, 1]; slightly below 1.0
            (e.g. 0.85) reduces noise in near-solid regions and improves JPEG
            compression efficiency under the 128 KiB limit.
    """
    h, w, _ = rgb_arr.shape
    out = np.empty((h, w, 3), dtype=np.uint8)
    pal_rgb = [(int(r), int(g), int(b)) for r, g, b in palette]

    if use_lab:
        work = rgb_to_lab(rgb_arr).tolist()
        pal_space = [tuple(float(v) for v in row) for row in rgb_to_lab(palette)]
        c0_lo, c0_hi = 0.0, 100.0
        c1_lo, c1_hi = -128.0, 127.0
        c2_lo, c2_hi = -128.0, 127.0
    else:
        work = rgb_arr.astype(float).tolist()
        pal_space = [(float(r), float(g), float(b)) for r, g, b in pal_rgb]
        c0_lo, c0_hi = 0.0, 255.0
        c1_lo, c1_hi = 0.0, 255.0
        c2_lo, c2_hi = 0.0, 255.0

    w7 = (7.0 / 16.0) * strength
    w3 = (3.0 / 16.0) * strength
    w5 = (5.0 / 16.0) * strength
    w1 = (1.0 / 16.0) * strength
    pal_count = len(pal_space)

    for y in range(h):
        row = work[y]
        next_row = work[y + 1] if y + 1 < h else None
        reverse = serpentine and ((y & 1) == 1)
        x_range = range(w - 1, -1, -1) if reverse else range(w)
        dx = -1 if reverse else 1

        for x in x_range:
            px = row[x]
            c0 = c0_lo if px[0] < c0_lo else (c0_hi if px[0] > c0_hi else px[0])
            c1 = c1_lo if px[1] < c1_lo else (c1_hi if px[1] > c1_hi else px[1])
            c2 = c2_lo if px[2] < c2_lo else (c2_hi if px[2] > c2_hi else px[2])

            best_dist = 1e18
            best_idx = 0
            for idx in range(pal_count):
                p0, p1, p2 = pal_space[idx]
                d0 = c0 - p0
                d1 = c1 - p1
                d2 = c2 - p2
                dist = d0 * d0 + d1 * d1 + d2 * d2
                if dist < best_dist:
                    best_dist = dist
                    best_idx = idx

            out[y, x] = pal_rgb[best_idx]

            p0, p1, p2 = pal_space[best_idx]
            e0 = c0 - p0
            e1 = c1 - p1
            e2 = c2 - p2

            nx_fwd = x + dx
            if 0 <= nx_fwd < w:
                n = row[nx_fwd]
                n[0] += e0 * w7
                n[1] += e1 * w7
                n[2] += e2 * w7

            if next_row is not None:
                nx_back = x - dx
                if 0 <= nx_back < w:
                    n = next_row[nx_back]
                    n[0] += e0 * w3
                    n[1] += e1 * w3
                    n[2] += e2 * w3
                n = next_row[x]
                n[0] += e0 * w5
                n[1] += e1 * w5
                n[2] += e2 * w5
                if 0 <= nx_fwd < w:
                    n = next_row[nx_fwd]
                    n[0] += e0 * w1
                    n[1] += e1 * w1
                    n[2] += e2 * w1

    return out


def encode_jpeg_under_limit(
    img: Image.Image,
    max_bytes: int = DEFAULT_MAX_BYTES,
    min_quality: int = 35,
    max_quality: int = 95,
) -> tuple[bytes, int, int]:
    """Binary-search highest JPEG quality fitting within `max_bytes`.

    Tries 4:4:4 (`subsampling=0`) first to preserve 1-pixel color dither dots,
    falling back to 4:2:0 (`subsampling=2`) only if needed to meet the budget.
    """
    for subsampling in (0, 2):
        lo, hi = min_quality, max_quality
        best_bytes: bytes | None = None
        best_q = -1

        while lo <= hi:
            mid = (lo + hi) // 2
            buf = io.BytesIO()
            img.save(
                buf,
                format="JPEG",
                quality=mid,
                subsampling=subsampling,
                optimize=True,
            )
            data = buf.getvalue()
            if len(data) <= max_bytes:
                best_bytes = data
                best_q = mid
                lo = mid + 1
            else:
                hi = mid - 1

        if best_bytes is not None:
            return best_bytes, best_q, subsampling

    raise ValueError(
        f"Unable to compress JPEG under {max_bytes} bytes "
        f"(min_quality={min_quality})"
    )


def measure_roundtrip_fidelity(
    target_palette_rgb: np.ndarray,
    jpeg_bytes: bytes,
    palette: np.ndarray = EPD_PALETTE,
) -> float:
    """Simulate on-device JPEG decode + RGB565 canvas + epd_fastest nearest lookup."""
    with Image.open(io.BytesIO(jpeg_bytes)) as decoded:
        arr = np.asarray(decoded.convert("RGB"), dtype=np.uint8)

    # Simulate M5Canvas RGB565 truncation (5-6-5 bits expanded back to 8-bit).
    r5 = arr[:, :, 0] & 0xF8
    g6 = arr[:, :, 1] & 0xFC
    b5 = arr[:, :, 2] & 0xF8
    rgb565_expanded = np.stack(
        (r5 | (r5 >> 5), g6 | (g6 >> 6), b5 | (b5 >> 5)),
        axis=-1,
    )

    remapped = quantize_nearest(rgb565_expanded, palette)
    same = np.all(remapped == target_palette_rgb, axis=-1)
    return float(np.mean(same))


def process_cover(
    img: Image.Image,
    mode: str = "dither",
    width: int = DEFAULT_WIDTH,
    height: int = DEFAULT_HEIGHT,
    max_bytes: int = DEFAULT_MAX_BYTES,
    palette: np.ndarray = EPD_PALETTE,
    serpentine: bool = True,
    use_lab: bool = True,
    strength: float = 0.85,
) -> CoverResult:
    """End-to-end reusable cover pipeline suitable for CLI or web services."""
    if mode not in ("dither", "nearest", "original"):
        raise ValueError(f"Unsupported mode: {mode!r}")

    t0 = time.perf_counter()
    fitted = fit_cover(img, width, height)
    fitted_arr = np.asarray(fitted, dtype=np.uint8)

    if mode == "dither":
        out_arr = quantize_floyd_steinberg(
            fitted_arr,
            palette,
            serpentine=serpentine,
            use_lab=use_lab,
            strength=strength,
        )
        expected_panel_rgb = out_arr
    elif mode == "nearest":
        out_arr = quantize_nearest(fitted_arr, palette)
        expected_panel_rgb = out_arr
    else:
        out_arr = fitted_arr
        expected_panel_rgb = quantize_nearest(fitted_arr, palette)

    out_img = Image.fromarray(out_arr, mode="RGB")
    jpeg_bytes, quality, subsampling = encode_jpeg_under_limit(
        out_img, max_bytes=max_bytes
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0

    fidelity = measure_roundtrip_fidelity(expected_panel_rgb, jpeg_bytes, palette)
    unique_colors = int(len(np.unique(out_arr.reshape(-1, 3), axis=0)))

    return CoverResult(
        mode=mode,
        width=width,
        height=height,
        jpeg_bytes=jpeg_bytes,
        quality=quality,
        subsampling=subsampling,
        unique_colors=unique_colors,
        roundtrip_fidelity=fidelity,
        elapsed_ms=elapsed_ms,
        rgb_array=out_arr,
    )


def process_cover_file(
    src_path: str | Path,
    mode: str = "dither",
    width: int = DEFAULT_WIDTH,
    height: int = DEFAULT_HEIGHT,
    max_bytes: int = DEFAULT_MAX_BYTES,
    palette: np.ndarray = EPD_PALETTE,
    serpentine: bool = True,
    use_lab: bool = True,
    strength: float = 0.85,
) -> CoverResult:
    """Convenience wrapper that opens an image file and runs `process_cover`."""
    with Image.open(src_path) as im:
        return process_cover(
            im,
            mode=mode,
            width=width,
            height=height,
            max_bytes=max_bytes,
            palette=palette,
            serpentine=serpentine,
            use_lab=use_lab,
            strength=strength,
        )


def _format_summary(label: str, res: CoverResult, out_path: Path) -> str:
    sub_name = "4:4:4" if res.subsampling == 0 else "4:2:0"
    kb = len(res.jpeg_bytes) / 1024.0
    return (
        f"[{label:8s}] {out_path.name} | {res.width}x{res.height} | "
        f"{len(res.jpeg_bytes):6d} B ({kb:5.1f} KiB) | q={res.quality:2d} ({sub_name}) | "
        f"colors={res.unique_colors:6d} | epd_fidelity={res.roundtrip_fidelity * 100:5.2f}% | "
        f"{res.elapsed_ms:6.1f} ms"
    )


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Preprocess a cover image into a 400x600 Spectra 6 JPEG (<= 128 KiB)."
    )
    parser.add_argument("input", type=Path, help="Input image path (JPG/PNG/WebP/etc.)")
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="Output JPEG path (default: <input_stem>_<mode>.jpg in current directory)",
    )
    parser.add_argument(
        "--mode",
        choices=("dither", "nearest", "original"),
        default="dither",
        help="Processing mode (default: dither)",
    )
    parser.add_argument(
        "--max-bytes",
        type=int,
        default=DEFAULT_MAX_BYTES,
        help=f"Maximum JPEG file size in bytes (default: {DEFAULT_MAX_BYTES})",
    )
    parser.add_argument(
        "--strength",
        type=float,
        default=0.85,
        help="Error diffusion damping factor in (0, 1] (default: 0.85)",
    )
    parser.add_argument(
        "--no-serpentine",
        action="store_true",
        help="Disable serpentine scanning (use unidirectional left-to-right scan)",
    )
    parser.add_argument(
        "--rgb-space",
        action="store_true",
        help="Use RGB space instead of CIE L*a*b* perceptual color space",
    )
    parser.add_argument(
        "--save-png",
        type=Path,
        default=None,
        help="Optional path to save lossless PNG preview before JPEG compression",
    )
    parser.add_argument(
        "--compare-dir",
        type=Path,
        default=None,
        help="Generate original, nearest, and dither JPEGs + lossless PNG into this directory",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    if not args.input.is_file():
        parser.error(f"Input file not found: {args.input}")

    dither_kwargs = dict(
        serpentine=not args.no_serpentine,
        use_lab=not args.rgb_space,
        strength=args.strength,
    )

    if args.compare_dir is not None:
        args.compare_dir.mkdir(parents=True, exist_ok=True)
        stem = args.input.stem
        for mode in ("original", "nearest", "dither"):
            res = process_cover_file(
                args.input, mode=mode, max_bytes=args.max_bytes, **dither_kwargs
            )
            jpg_path = args.compare_dir / f"{stem}_{mode}.jpg"
            jpg_path.write_bytes(res.jpeg_bytes)
            print(_format_summary(mode, res, jpg_path))
            if mode == "dither":
                png_path = args.compare_dir / f"{stem}_dither_lossless.png"
                Image.fromarray(res.rgb_array, mode="RGB").save(png_path)
        return 0

    res = process_cover_file(
        args.input, mode=args.mode, max_bytes=args.max_bytes, **dither_kwargs
    )
    out_path = args.output or Path(f"{args.input.stem}_{args.mode}.jpg")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(res.jpeg_bytes)
    print(_format_summary(args.mode, res, out_path))

    if args.save_png is not None:
        args.save_png.parent.mkdir(parents=True, exist_ok=True)
        Image.fromarray(res.rgb_array, mode="RGB").save(args.save_png)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
