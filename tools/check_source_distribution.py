#!/usr/bin/env python3
"""Reject known local-only payloads and common credentials in tracked files.

Checks the current checkout, not Git history or the contents of submodules.
This is a small accidental-inclusion guard, not a license or secret audit.
"""

from __future__ import annotations

import argparse
import hashlib
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys


PAYLOAD_SUFFIXES = (
    ".iso", ".cso", ".chd", ".elf", ".bin", ".dat", ".hd6", ".mvi",
    ".pss", ".gs", ".gs.xz", ".gs.zst", ".raw32", ".state", ".ps2",
    ".p2s", ".mwo3", ".sav", ".zip", ".tar.gz", ".tgz", ".tar.xz", ".7z", ".pth",
    ".tar", ".tar.bz2", ".tbz2", ".tar.zst", ".tzst", ".rar", ".txz",
)
PRIVATE_DIRECTORIES = {"build", "generated", "gsdumps", "captures", "memcards", "assets", "extracted"}
# Redistributed third-party model weights, source archives, and the upscaler weights that match
# PAYLOAD_SUFFIXES. Exact path -> SHA-256 of the blob staged in the index. Any other path, or
# other content, stays rejected.
ALLOWED_PAYLOADS = {
    "thirdparty/fsmangav2/models/4x-FSMangaV2.bin":
        "7bbea58e471c93ff0ed853bf6862ec960ba8d7d3b76dd6a272678912a5dd049b",
    "thirdparty/anime4k/models/anime4k-x2-vl.bin":
        "e23821e77b1a0bd90e75dd23be9440b582fc18f41eac70d68568e266dd321bea",
    "tools/upscaler/models/realesrgan-x4plus.bin":
        "713ee713b0353afaa27976f0563a64a5043bd70b9bd8936c2e26e25ebcdbcddf",
    "tools/upscaler/models/realesrgan-x4plus-anime.bin":
        "fe01c269cfd10cdef8e018ab66ebe750cf79c7af4d1f9c16c737e1295229bacc",
    "tools/upscaler/models/realesr-animevideov3-x3.bin":
        "548a36f9c3f4ab8da56cd3b13badf23968bee207b396dad14d04b830e5f2ab2d",
    "thirdparty/archives/sse2neon-1.9.1.tar.gz":
        "6b70e7cb8c5ce4641002b85deaafe97efdf9ade9b49884edeaf678b35f0e132f",
    "thirdparty/archives/toml11-4.4.0.tar.gz":
        "815bfe6792aa11a13a133b86e7f0f45edc5d71eb78f5fb6686c49c7f792b9049",
    "thirdparty/archives/ELFIO-3.12.tar.gz":
        "e4ebc9ce3d6916461bc3e7765bb45e6210f0a9b93978bf91e59b05388c024489",
    "thirdparty/archives/fmt-12.1.0.tar.gz":
        "ea7de4299689e12b6dddd392f9896f08fb0777ac7168897a244a6d6085043fea",
    "thirdparty/archives/libdwarf-2.2.0.tar.gz":
        "379bc309a86a713ca0227c95e4f7f79e5c463200741e315feaa804b43a33d2d9",
    "thirdparty/archives/rabbitizer-1.14.3.tar.gz":
        "cda4b90f68914e86f6d134c3edec944be09f8ba1327358fa217e99a0fb2e3e26",
    "thirdparty/archives/nlohmann-json-3.11.3.tar.gz":
        "0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406",
    "thirdparty/archives/raylib-5.5-trimmed.tar.gz":
        "cdf31993117492585a61e1095ccc870ad1183626c327c5be731074fa9d4a85d6",
    "thirdparty/archives/glslang-15.4.0.tar.gz":
        "b16c78e7604b9be9f546ee35ad8b6db6f39bbbbfb19e8d038b6fe2ea5bba4ff4",
    "thirdparty/archives/SPIRV-Cross-vulkan-sdk-1.4.321.0.tar.gz":
        "6037555620c27105bf1d4068a6eeb4b0d7953630d556a1ca9799dfe06fd2fb68",
    "thirdparty/archives/SDL3-3.4.16-trimmed.tar.gz":
        "d613bac91d02b98b5a89b083cd6463f69757634aa1a8cdd4f754058dff5bfd76",
}
SECRET = re.compile(
    rb"-----BEGIN (?:[A-Z0-9]+ )?PRIVATE KEY-----"
    rb"|gh[pousr]_[A-Za-z0-9]{36,}"
    rb"|github_pat_[A-Za-z0-9_]{60,}"
    rb"|AKIA[0-9A-Z]{16}"
)


def path_violation(name: str) -> str | None:
    path = PurePosixPath(name.lower())
    if any(part in PRIVATE_DIRECTORIES or part.startswith(("assets_", "extracted_"))
           for part in path.parts):
        return "local game/build directory"
    if path.name.endswith(PAYLOAD_SUFFIXES) or re.fullmatch(r"s[lcp][a-z]{2}_\d{3}\.\d{2}", path.name):
        return "game binary, archive, or capture"
    if re.fullmatch(r"(?:fun|sub|recomp_func)_[0-9a-f]+(?:_0x[0-9a-f]+)?\.cpp", path.name):
        return "generated game function"
    if (path.name.endswith((".key", ".pem", ".p12", ".pfx"))
            or path.name in {"id_rsa", "id_ed25519", "credentials.json"}
            or (path.name.startswith(".env") and path.name not in {".env.example", ".env.template"})):
        return "key or credential file"
    return None


def allowed_payload(root: Path, name: str, object_id: str) -> bool:
    """True when name is an exact ALLOWED_PAYLOADS key and its indexed blob has the recorded hash."""
    digest = ALLOWED_PAYLOADS.get(name)
    if digest is None:
        return False
    blob = subprocess.check_output(["git", "-C", str(root), "cat-file", "blob", object_id])
    return hashlib.sha256(blob).hexdigest() == digest


def check_checkout(root: Path) -> list[tuple[str, str]]:
    tracked = subprocess.check_output(["git", "-C", str(root), "ls-files", "--stage", "-z"])
    failures = []
    for entry in tracked.split(b"\0"):
        if not entry:
            continue
        metadata, encoded_name = entry.split(b"\t", 1)
        if metadata.startswith(b"160000 "):
            continue  # Submodule fixtures are owned and reviewed upstream.
        name = encoded_name.decode("utf-8", errors="surrogateescape")
        reason = path_violation(name)
        if reason is not None and allowed_payload(root, name, metadata.split()[1].decode("ascii")):
            reason = None
        file = root / name
        if reason is None and file.is_file() and not file.is_symlink():
            if SECRET.search(file.read_bytes()):
                reason = "credential signature"
        if reason:
            failures.append((name, reason))
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    failures = check_checkout(args.root)
    for name, reason in failures:
        print(f"source distribution: {name}: {reason}", file=sys.stderr)
    if failures:
        return 1
    print("source distribution: tracked files passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
