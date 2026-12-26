import hashlib
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock


SPEC = importlib.util.spec_from_file_location(
    "source_check", Path(__file__).resolve().parents[1] / "check_source_distribution.py")
source_check = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(source_check)


class SourceDistributionTests(unittest.TestCase):
    def test_known_payload_names(self):
        for name in ("disc.ISO", "local/SLUS_212.07", "overlays/title.elf",
                     "tools/mvi/mvi_xor_key.bin", "frame.gs.zst", "vu.state",
                     "build/generated/source.cpp", "Assets_Usa/font.img",
                     "generated/FUN_00100000.cpp", "src/FUN_00100000.cpp",
                     "src/FUN_00145080_0x145080.cpp",
                     "private.pem", ".env", ".env.local"):
            with self.subTest(name=name):
                self.assertIsNotNone(source_check.path_violation(name))

    def test_source_and_metadata_names(self):
        for name in ("config/SLUS_212.07/hashes.json", "config/SLES_539.74/functions.csv",
                     "tools/mvi/mvi_decrypt.py", "tools/runtime/vu_math_main.cpp",
                     "src/gfx/shaders/gs.frag.hlsl", ".env.example"):
            with self.subTest(name=name):
                self.assertIsNone(source_check.path_violation(name))

    def test_tracked_files_and_secret_detection(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "safe.cpp").write_text("// authored fixture\n")
            (root / "hashes.json").write_text('{"sha256":"' + "a" * 64 + '"}\n')
            (root / "untracked.iso").write_bytes(b"synthetic")
            subprocess.run(["git", "-C", str(root), "add", "safe.cpp", "hashes.json"], check=True)
            subprocess.run(["git", "-C", str(root), "update-index", "--add", "--cacheinfo",
                            "160000," + "1" * 40 + ",thirdparty/authored-fixtures"], check=True)
            self.assertEqual(source_check.check_checkout(root), [])
            (root / "private.txt").write_text("-----BEGIN " + "PRIVATE KEY-----\nsynthetic\n")
            (root / "tracked.iso").write_bytes(b"synthetic")
            subprocess.run(["git", "-C", str(root), "add", "private.txt", "tracked.iso"], check=True)
            self.assertEqual(dict(source_check.check_checkout(root)), {
                "private.txt": "credential signature",
                "tracked.iso": "game binary, archive, or capture",
            })

    def test_archives_outside_the_allowlist_are_rejected(self):
        for name in ("tools/extra/bundle.zip", "tools/extra/bundle.tar.gz", "tools/extra/bundle.tgz",
                     "tools/extra/bundle.tar.xz", "tools/extra/bundle.7z", "models/weights.pth",
                     "tools/extra/bundle.tar", "tools/extra/bundle.tar.bz2", "tools/extra/bundle.tbz2",
                     "tools/extra/bundle.tar.zst", "tools/extra/bundle.tzst", "tools/extra/bundle.rar",
                     "tools/extra/bundle.txz"):
            with self.subTest(name=name):
                self.assertEqual(source_check.path_violation(name), "game binary, archive, or capture")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "bundle.zip").write_bytes(b"synthetic")
            subprocess.run(["git", "-C", str(root), "add", "bundle.zip"], check=True)
            self.assertEqual(source_check.check_checkout(root),
                             [("bundle.zip", "game binary, archive, or capture")])


PAYLOAD_PATH = "thirdparty/fsmangav2/models/4x-FSMangaV2.bin"
GAME_BINARY = "game binary, archive, or capture"
SYNTHETIC = b"synthetic model bytes\n"
SYNTHETIC_DIGEST = hashlib.sha256(SYNTHETIC).hexdigest()


class AllowedPayloadTests(unittest.TestCase):
    """Allowlist decisions on a throwaway repository with a synthetic blob and digest."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        self.allowed = mock.patch.dict(source_check.ALLOWED_PAYLOADS, {PAYLOAD_PATH: SYNTHETIC_DIGEST})
        self.allowed.start()

    def tearDown(self):
        self.allowed.stop()
        self._tmp.cleanup()

    def git(self, *args):
        # Fixed settings, not the machine's: no EOL conversion and no commit signing.
        subprocess.run(["git", "-C", str(self.root), "-c", "core.autocrlf=false",
                        "-c", "commit.gpgsign=false", *args], check=True)

    def stage(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        self.git("add", name)

    def test_exact_path_with_matching_hash_passes(self):
        self.stage(PAYLOAD_PATH, SYNTHETIC)
        self.assertEqual(source_check.check_checkout(self.root), [])

    def test_different_content_at_allowed_path_is_rejected(self):
        self.stage(PAYLOAD_PATH, b"different bytes\n")
        self.assertEqual(source_check.check_checkout(self.root), [(PAYLOAD_PATH, GAME_BINARY)])

    def test_same_content_at_other_path_is_rejected(self):
        other = "thirdparty/fsmangav2/models/copy.bin"
        self.stage(other, SYNTHETIC)
        self.assertEqual(source_check.check_checkout(self.root), [(other, GAME_BINARY)])

    def test_index_changed_while_committed_tree_is_correct_is_rejected(self):
        self.stage(PAYLOAD_PATH, SYNTHETIC)
        self.git("-c", "user.name=test", "-c", "user.email=test@example.invalid",
                 "commit", "-q", "-m", "fixture")
        self.stage(PAYLOAD_PATH, b"changed in the index\n")
        self.assertEqual(source_check.check_checkout(self.root), [(PAYLOAD_PATH, GAME_BINARY)])

    def test_disk_content_does_not_stand_in_for_the_indexed_blob(self):
        self.stage(PAYLOAD_PATH, b"wrong\n")
        (self.root / PAYLOAD_PATH).write_bytes(SYNTHETIC)  # on disk only, not staged
        self.assertEqual(source_check.check_checkout(self.root), [(PAYLOAD_PATH, GAME_BINARY)])

    def test_allowed_payload_with_a_key_signature_is_rejected(self):
        data = b"-----BEGIN " + b"PRIVATE KEY-----\nsynthetic\n"
        self.stage(PAYLOAD_PATH, data)
        with mock.patch.dict(source_check.ALLOWED_PAYLOADS,
                             {PAYLOAD_PATH: hashlib.sha256(data).hexdigest()}):
            self.assertEqual(source_check.check_checkout(self.root),
                             [(PAYLOAD_PATH, "credential signature")])


class AllowedPayloadFilesTests(unittest.TestCase):
    def test_each_allowed_entry_matches_its_file_in_this_checkout(self):
        repo = Path(__file__).resolve().parents[2]
        self.assertTrue(source_check.ALLOWED_PAYLOADS)
        for name, digest in source_check.ALLOWED_PAYLOADS.items():
            with self.subTest(name=name):
                path = repo / name
                self.assertTrue(path.is_file(), path)
                self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), digest)


if __name__ == "__main__":
    unittest.main()
