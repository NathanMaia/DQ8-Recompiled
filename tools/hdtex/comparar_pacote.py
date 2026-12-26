"""Compares a generated package with the approved one, image by image.

    python -I -X utf8 comparar_pacote.py --gerado <pacote> --aprovado <pasta aprovada> [--pacote pacote.json]

Both folders hold <grupo>/<chave>.png and regioes.txt. The approved images compared are those
of the approved folder less the "excluidas" of pacote.json (the sepia panels and the coin that
the approved package leaves out). For each image the mean and the largest difference of RGB and
of alpha are taken, on the 0..255 scale; each group reports the average of the means and the
largest of the maxima. An image is an exception when its mean RGB difference is above
RGB_MEAN_LIMIT or its mean alpha difference is above ALPHA_MEAN_LIMIT. Missing or extra images,
different sizes and a different regioes.txt also fail the comparison.

Exit codes: 0 equal within the limits; 1 differences found; 2 input cannot be read.
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass, field
from pathlib import Path

from PIL import Image, ImageChops, ImageStat

HERE = Path(__file__).resolve().parent
MANIFEST = HERE / "pacote.json"
REGIONS_NAME = "regioes.txt"
# Limits on the mean difference of an image, 0..255 scale. Above either one, the image is an exception.
RGB_MEAN_LIMIT = 1.0
ALPHA_MEAN_LIMIT = 0.5
# Lines printed for each list of problems, so a large difference does not flood the screen.
LIST_LIMIT = 40


@dataclass(frozen=True)
class Difference:
    rgb_mean: float
    rgb_max: int
    alpha_mean: float
    alpha_max: int


@dataclass
class Report:
    compared: int = 0
    missing: list[str] = field(default_factory=list)     # approved, not generated
    extra: list[str] = field(default_factory=list)       # generated, not approved
    sizes: list[str] = field(default_factory=list)       # same key, different size
    regions_differ: bool = False
    groups: dict[str, list[Difference]] = field(default_factory=dict)
    exceptions: list[tuple[str, Difference, str]] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return not (self.missing or self.extra or self.sizes or self.regions_differ or self.exceptions)


def list_images(folder: Path) -> dict[str, Path]:
    """The PNGs of <folder>/<grupo>/, keyed by 'grupo/chave'."""
    if not folder.is_dir():
        raise ValueError(f"not a folder: {folder}")
    images: dict[str, Path] = {}
    for group in sorted(folder.iterdir()):
        if not group.is_dir():
            continue
        for path in sorted(group.iterdir()):
            if path.is_file() and path.suffix.lower() == ".png":
                images[f"{group.name}/{path.stem}"] = path
    return images


def excluded_keys(manifest: Path) -> frozenset[str]:
    """The 'grupo/chave' keys that pacote.json leaves out of the approved package."""
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ValueError(f"the package list cannot be read: {error}") from None
    return frozenset(f"{entry['grupo']}/{entry['chave']}" for entry in data.get("excluidas", []))


def image_size(path: Path) -> tuple[int, int]:
    with Image.open(path) as image:
        return image.size


def difference(generated: Path, approved: Path) -> Difference:
    """Mean and largest difference per channel group, over RGBA. Both images must be the same size."""
    with Image.open(generated) as first, Image.open(approved) as second:
        diff = ImageChops.difference(first.convert("RGBA"), second.convert("RGBA"))
    stat = ImageStat.Stat(diff)
    means = stat.mean
    extrema = stat.extrema
    return Difference(
        rgb_mean=sum(means[:3]) / 3,
        rgb_max=max(extrema[band][1] for band in range(3)),
        alpha_mean=means[3],
        alpha_max=extrema[3][1],
    )


def exception_reason(found: Difference) -> str:
    """Why an image is an exception, or an empty string when it is within the limits."""
    reasons = []
    if found.rgb_mean > RGB_MEAN_LIMIT:
        reasons.append(f"RGB mean above {RGB_MEAN_LIMIT}")
    if found.alpha_mean > ALPHA_MEAN_LIMIT:
        reasons.append(f"alpha mean above {ALPHA_MEAN_LIMIT}")
    return "; ".join(reasons)


def same_file(first: Path, second: Path) -> bool:
    if not (first.is_file() and second.is_file()):
        return False
    return first.read_bytes() == second.read_bytes()


def compare(generated_dir: Path, approved_dir: Path, excluded: frozenset[str]) -> Report:
    generated = list_images(generated_dir)
    approved = {key: path for key, path in list_images(approved_dir).items() if key not in excluded}
    report = Report()
    report.missing = sorted(set(approved) - set(generated))
    report.extra = sorted(set(generated) - set(approved))
    report.regions_differ = not same_file(generated_dir / REGIONS_NAME, approved_dir / REGIONS_NAME)
    for key in sorted(set(approved) & set(generated)):
        size_generated = image_size(generated[key])
        size_approved = image_size(approved[key])
        if size_generated != size_approved:
            report.sizes.append(f"{key}: {size_generated[0]}x{size_generated[1]} "
                                f"instead of {size_approved[0]}x{size_approved[1]}")
            continue
        found = difference(generated[key], approved[key])
        report.compared += 1
        report.groups.setdefault(key.split("/", 1)[0], []).append(found)
        reason = exception_reason(found)
        if reason:
            report.exceptions.append((key, found, reason))
    return report


def _list(title: str, lines: list[str]) -> None:
    if not lines:
        return
    print(f"{title} ({len(lines)}):")
    for line in lines[:LIST_LIMIT]:
        print(f"  {line}")
    if len(lines) > LIST_LIMIT:
        print(f"  ... and {len(lines) - LIST_LIMIT} more")


def print_report(report: Report) -> None:
    print(f"compared {report.compared} images")
    print(f"{'group':<14}{'images':>7}{'RGB mean':>11}{'RGB max':>9}{'alpha mean':>12}{'alpha max':>11}")
    for group in sorted(report.groups):
        rows = report.groups[group]
        print(f"{group:<14}{len(rows):>7}"
              f"{sum(row.rgb_mean for row in rows) / len(rows):>11.3f}"
              f"{max(row.rgb_max for row in rows):>9}"
              f"{sum(row.alpha_mean for row in rows) / len(rows):>12.3f}"
              f"{max(row.alpha_max for row in rows):>11}")
    _list("missing from the generated package", report.missing)
    _list("extra in the generated package", report.extra)
    _list("different sizes", report.sizes)
    if report.regions_differ:
        print(f"{REGIONS_NAME} differs from the approved one, or one of them is missing")
    _list(f"exceptions (RGB mean limit {RGB_MEAN_LIMIT}, alpha mean limit {ALPHA_MEAN_LIMIT})",
          [f"{key}: RGB mean {found.rgb_mean:.3f} max {found.rgb_max}, "
           f"alpha mean {found.alpha_mean:.3f} max {found.alpha_max} ({reason})"
           for key, found, reason in report.exceptions])
    print("result: equal within the limits" if report.ok else "result: DIFFERENT")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Compare a generated HD package with the approved one.")
    parser.add_argument("--gerado", required=True, help="generated package folder")
    parser.add_argument("--aprovado", required=True, help="approved package folder")
    parser.add_argument("--pacote", default=str(MANIFEST), help="pacote.json, for the excluded images")
    args = parser.parse_args(argv)
    try:
        excluded = excluded_keys(Path(args.pacote))
        report = compare(Path(args.gerado), Path(args.aprovado), excluded)
    except (OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print_report(report)
    return 0 if report.ok else 1


if __name__ == "__main__":
    sys.exit(main())
