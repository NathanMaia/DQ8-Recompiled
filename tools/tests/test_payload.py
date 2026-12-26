import hashlib
import importlib.util
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock
import zipfile


SPEC = importlib.util.spec_from_file_location(
    "payload", Path(__file__).resolve().parents[1] / "launcher" / "payload.py")
payload = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(payload)


class PruneTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.out = Path(self.temp.name)

    def touch(self, name):
        path = self.out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
        return path

    def test_tcl_and_tk_leave_unix_python(self):
        tcl = self.touch("tools/python/lib/tcl8.6/init.tcl")
        thread = self.touch("tools/python/lib/thread2.8.9/pkgIndex.tcl")
        threading = self.touch("tools/python/lib/python3.12/threading.py")
        payload.prune(self.out, "linux-x86_64")
        self.assertFalse(tcl.exists())
        self.assertFalse(thread.exists())
        self.assertTrue(threading.exists())

    def test_windows_python_keeps_its_standard_library(self):
        # Lib\ as Windows' case-blind disks show it to lib/: the standard library.
        threading = self.touch("tools/python/lib/threading.py")
        tcl = self.touch("tools/python/tcl/tcl8.6/init.tcl")
        payload.prune(self.out, "windows-x86_64")
        self.assertTrue(threading.exists())
        self.assertFalse(tcl.exists())

    def test_windows_keeps_pillow_and_drops_pip(self):
        # The HD art generator imports Pillow from the Python's own site-packages.
        pillow = self.touch("tools/python/Lib/site-packages/PIL/__init__.py")
        dist_info = self.touch("tools/python/Lib/site-packages/pillow-13.0.0.dist-info/METADATA")
        pip = self.touch("tools/python/Lib/site-packages/pip/__init__.py")
        payload.prune(self.out, "windows-x86_64")
        self.assertTrue(pillow.exists())
        self.assertTrue(dist_info.exists())
        self.assertFalse(pip.exists())


class DecodesMoviesTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.cache = Path(self.temp.name) / "CMakeCache.txt"

    def write(self, *lines):
        self.cache.write_text("\n".join(("CMAKE_BUILD_TYPE:STRING=Release",) + lines) + "\n")

    def test_ffmpeg_on(self):
        self.write("PS2X_ENABLE_FFMPEG:BOOL=ON")
        self.assertTrue(payload.decodes_movies(self.cache))

    def test_ffmpeg_off(self):
        # What every Windows configure cached before it stopped probing pkg-config.
        self.write("PS2X_ENABLE_FFMPEG:BOOL=OFF")
        self.assertFalse(payload.decodes_movies(self.cache))

    def test_a_configure_without_the_runtime_has_no_decoder(self):
        self.write("DQ8_LINK_GENERATED:BOOL=OFF")
        self.assertFalse(payload.decodes_movies(self.cache))


class ExtractMembersTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.archive = self.root / "upscaler.zip"
        with zipfile.ZipFile(self.archive, "w") as zipped:
            for name in ["realesrgan-ncnn-vulkan.exe", "vcomp140.dll", "vcomp140d.dll",
                         "models/realesrgan-x4plus.bin", "models/realesr-animevideov3-x2.bin",
                         "onepiece_demo.mp4"]:
                zipped.writestr(name, b"stand-in")

    def test_only_the_named_members_are_copied(self):
        dest = self.root / "upscaler"
        payload.extract_members(self.archive, ["realesrgan-ncnn-vulkan.exe", "models/realesrgan-x4plus.bin"], dest)
        self.assertTrue((dest / "realesrgan-ncnn-vulkan.exe").is_file())
        self.assertTrue((dest / "models" / "realesrgan-x4plus.bin").is_file())
        self.assertFalse((dest / "vcomp140.dll").exists())
        self.assertFalse((dest / "models" / "realesr-animevideov3-x2.bin").exists())

    def test_a_missing_member_stops_the_payload(self):
        with self.assertRaises(SystemExit):
            payload.extract_members(self.archive, ["realesrgan-x4plus.exe"], self.root / "upscaler")

    def test_the_payload_ships_no_debug_runtime_or_demos(self):
        self.assertEqual(payload.UPSCALER_RUNTIME, ("vcomp140.dll",))
        shipped = list(payload.UPSCALER_FILES) + list(payload.UPSCALER_RUNTIME)
        self.assertNotIn("vcomp140d.dll", shipped)
        self.assertFalse(any("demo" in name or name.startswith("input") for name in shipped))

    def test_the_repository_keeps_no_microsoft_runtime(self):
        repo = Path(__file__).resolve().parents[2]
        for name in payload.UPSCALER_RUNTIME:
            with self.subTest(name=name):
                self.assertFalse((repo / "tools" / "upscaler" / name).exists())


class NoticesTests(unittest.TestCase):
    def test_windows_names_pillow_and_not_ffmpeg(self):
        text = payload.notices("v1", "windows-x86_64")
        self.assertIn(f"Pillow {payload.PILLOW[0]}", text)
        self.assertNotIn("FFmpeg", text)

    def test_other_platforms_do_not_name_pillow(self):
        self.assertNotIn("Pillow", payload.notices("v1", "linux-x86_64"))

    def test_the_models_in_source_name_their_licenses_on_every_platform(self):
        # source/ carries two models that are not under the GPL, so every release says so.
        for target in ("windows-x86_64", "linux-x86_64", "macos-arm64"):
            text = " ".join(payload.notices("v1", target).split())
            self.assertIn("thirdparty/fsmangav2", text)
            self.assertIn("CC BY-NC-SA 4.0", text)
            self.assertIn("not under DQ8Recomp's GPL 3", text)
            self.assertIn("thirdparty/anime4k", text)
            self.assertIn("MIT License", text)

    def test_the_fsmangav2_bsd_text_is_in_source_and_named_on_every_platform(self):
        # copy_source takes the checkout's tracked files on every platform, so the
        # notice can name this file under source/.
        repo = Path(__file__).resolve().parents[2]
        self.assertTrue((repo / "thirdparty" / "fsmangav2" / "Real-ESRGAN-LICENSE.txt").is_file())
        for target in ("windows-x86_64", "linux-x86_64", "macos-arm64"):
            text = " ".join(payload.notices("v1", target).split())
            self.assertIn("source/thirdparty/fsmangav2/Real-ESRGAN-LICENSE.txt", text)


class PinTests(unittest.TestCase):
    def test_every_download_is_pinned_by_a_full_sha256(self):
        digests = [digest for _, digest in payload.PYTHON.values()]
        digests += [payload.WINDOWS_PYTHON[2], payload.SDL3[2], payload.SDL3_COPY[1], payload.FFMPEG[2],
                    payload.PILLOW[2], payload.UPSCALER[2]]
        digests += list(payload.UPSCALER_FILES.values())
        for _, _, pins in payload.WHEELS.values():
            digests += [digest for _, digest in pins.values()]
        for digest in digests:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_windows_fetches_the_cp312_wheel_and_the_release_zip(self):
        self.assertTrue(payload.PILLOW[1].endswith("-cp312-cp312-win_amd64.whl"))
        self.assertTrue(payload.UPSCALER[1].endswith("/realesrgan-ncnn-vulkan-20220424-windows.zip"))


class FetchTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.archives = self.root / "archives"
        self.cache = self.root / "cache"
        self.archives.mkdir()
        self.url = "https://example.invalid/SDL3-3.4.16.tar.gz"
        self.pinned = b"pinned bytes"
        self.sha = hashlib.sha256(self.pinned).hexdigest()

    def test_the_checkouts_archive_is_used_without_a_download(self):
        (self.archives / "SDL3-3.4.16.tar.gz").write_bytes(self.pinned)
        with mock.patch.object(payload.urllib.request, "urlopen", side_effect=AssertionError("downloaded")):
            found = payload.fetch(self.url, self.sha, self.cache, self.archives)
        self.assertEqual(found, self.archives / "SDL3-3.4.16.tar.gz")

    def test_an_archive_with_other_bytes_is_passed_over(self):
        (self.archives / "SDL3-3.4.16.tar.gz").write_bytes(b"changed")
        self.cache.mkdir()
        (self.cache / "SDL3-3.4.16.tar.gz").write_bytes(self.pinned)
        with mock.patch.object(payload.urllib.request, "urlopen", side_effect=AssertionError("downloaded")):
            found = payload.fetch(self.url, self.sha, self.cache, self.archives)
        self.assertEqual(found, self.cache / "SDL3-3.4.16.tar.gz")

    def test_without_an_archive_the_download_is_pinned_and_cached(self):
        with mock.patch.object(payload.urllib.request, "urlopen", return_value=io.BytesIO(self.pinned)) as opened:
            found = payload.fetch(self.url, self.sha, self.cache, self.archives)
        opened.assert_called_once_with(self.url)
        self.assertEqual(found, self.cache / "SDL3-3.4.16.tar.gz")
        self.assertEqual(found.read_bytes(), self.pinned)

    def test_a_copy_with_the_pinned_bytes_is_used_without_a_download(self):
        trimmed = b"trimmed bytes"
        copy = ("SDL3-3.4.16-trimmed.tar.gz", hashlib.sha256(trimmed).hexdigest())
        (self.archives / copy[0]).write_bytes(trimmed)
        with mock.patch.object(payload.urllib.request, "urlopen", side_effect=AssertionError("downloaded")):
            found = payload.fetch(self.url, self.sha, self.cache, self.archives, copy)
        self.assertEqual(found, self.archives / copy[0])

    def test_a_copy_with_other_bytes_falls_back_to_the_official_url(self):
        copy = ("SDL3-3.4.16-trimmed.tar.gz", hashlib.sha256(b"trimmed bytes").hexdigest())
        (self.archives / copy[0]).write_bytes(b"changed")
        with mock.patch.object(payload.urllib.request, "urlopen", return_value=io.BytesIO(self.pinned)) as opened:
            found = payload.fetch(self.url, self.sha, self.cache, self.archives, copy)
        opened.assert_called_once_with(self.url)
        self.assertEqual(found, self.cache / "SDL3-3.4.16.tar.gz")
        self.assertEqual(found.read_bytes(), self.pinned)


class UpscalerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.checkout = self.root / "checkout"
        self.dest = self.root / "payload"
        self.contents = {name: f"{name} stand-in".encode() for name in payload.UPSCALER_FILES}
        for name, data in self.contents.items():
            (self.checkout / name).parent.mkdir(parents=True, exist_ok=True)
            (self.checkout / name).write_bytes(data)
        self.pins = {name: hashlib.sha256(data).hexdigest() for name, data in self.contents.items()}

    def test_the_pins_are_the_files_the_repository_keeps(self):
        repo = Path(__file__).resolve().parents[2]
        for name, digest in payload.UPSCALER_FILES.items():
            with self.subTest(name=name):
                data = (repo / "tools" / "upscaler" / name).read_bytes()
                self.assertEqual(hashlib.sha256(data).hexdigest(), digest)

    def test_a_complete_checkout_supplies_the_upscaler(self):
        self.assertTrue(payload.copy_upscaler(self.checkout, self.dest, self.pins))
        for name, data in self.contents.items():
            self.assertEqual((self.dest / name).read_bytes(), data)

    def test_a_checkout_missing_a_file_copies_nothing(self):
        (self.checkout / "models" / "realesrgan-x4plus.bin").unlink()
        self.assertFalse(payload.copy_upscaler(self.checkout, self.dest, self.pins))
        self.assertFalse(self.dest.exists())

    def test_a_changed_file_stops_the_payload(self):
        (self.checkout / "realesrgan-ncnn-vulkan.exe").write_bytes(b"other")
        with self.assertRaises(SystemExit):
            payload.copy_upscaler(self.checkout, self.dest, self.pins)
        self.assertFalse(self.dest.exists())


class PlayerSourceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_the_archives_and_the_upscaler_are_left_out(self):
        for name in ["thirdparty/archives/SDL3-3.4.16-trimmed.tar.gz", "tools/upscaler/realesrgan-ncnn-vulkan.exe",
                     "tools/upscaler/models/realesrgan-x4plus.bin"]:
            self.assertTrue(payload.left_out_of_player_source(name), name)
        for name in ["thirdparty/archives/index.json", "thirdparty/archives/README.md",
                     "tools/upscalerX/notes.txt", "tools/hdtex/gerar_pacote.py", "cmake/Dq8Archives.cmake",
                     "thirdparty/fsmangav2/models/4x-FSMangaV2.bin", "thirdparty/anime4k/models/anime4k-x2-vl.bin"]:
            self.assertFalse(payload.left_out_of_player_source(name), name)

    def test_the_copy_keeps_the_index_and_drops_the_archives(self):
        repo, dest = self.root / "repo", self.root / "dest"
        files = {"thirdparty/archives/index.json": "{}", "thirdparty/archives/README.md": "archives",
                 "thirdparty/archives/SDL3-3.4.16-trimmed.tar.gz": "archive",
                 "tools/upscaler/realesrgan-ncnn-vulkan.exe": "exe", "cmake/Dq8Archives.cmake": "module",
                 "src/main.cpp": "int main() {}"}
        for name, text in files.items():
            (repo / name).parent.mkdir(parents=True, exist_ok=True)
            (repo / name).write_text(text)
        subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(repo), "add", "-A"], check=True)
        payload.copy_source(repo, dest, "v1")
        self.assertTrue((dest / "thirdparty" / "archives" / "index.json").is_file())
        self.assertTrue((dest / "thirdparty" / "archives" / "README.md").is_file())
        self.assertTrue((dest / "cmake" / "Dq8Archives.cmake").is_file())
        self.assertTrue((dest / "src" / "main.cpp").is_file())
        self.assertFalse((dest / "thirdparty" / "archives" / "SDL3-3.4.16-trimmed.tar.gz").exists())
        self.assertFalse((dest / "tools" / "upscaler").exists())
        self.assertEqual((dest / "VERSION").read_text(), "v1\n")


class RecompilerArgsTests(unittest.TestCase):
    def test_the_archives_module_is_included_before_the_project(self):
        source = Path("checkout") / "DQ8"
        args = payload.recompiler_args(source, "linux-x86_64")
        self.assertIn("-DCMAKE_PROJECT_INCLUDE_BEFORE=" + (source / "cmake" / "Dq8Archives.cmake").as_posix(), args)
        self.assertIn("-DCMAKE_PROJECT_PS2Recomp_INCLUDE=" + (source / "cmake" / "Dq8Recompiler.cmake").as_posix(),
                      args)


class ConfigureTests(unittest.TestCase):
    """The configures that check_pruned and harvest_fetch run, with cmake replaced by a recorder."""
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.out = self.root / "payload"
        for tree in ("source", "fetch", "deps"):
            (self.out / tree).mkdir(parents=True)
            (self.out / tree / "file.txt").write_text("stand-in")
        self.work = self.root / "work"
        self.work.mkdir()
        self.tools = {"cmake": "cmake", "pkgconf": Path("pkgconf"), "python": Path("python")}
        self.calls = []
        patch = mock.patch.object(payload, "run", side_effect=self.record)
        patch.start()
        self.addCleanup(patch.stop)

    def record(self, args, cwd=None, env=None):
        """Keeps each command. A configure also leaves the files that harvest_fetch and decodes_movies read."""
        args = [str(arg) for arg in args]
        self.calls.append(args)
        if "-B" in args:
            build = Path(args[args.index("-B") + 1])
            for name in ("glslang-src", "raylib-src"):
                (build / "_deps" / name).mkdir(parents=True, exist_ok=True)
            (build / "CMakeCache.txt").write_text("PS2X_ENABLE_FFMPEG:BOOL=ON\n")

    def configures(self):
        return [call for call in self.calls if "-S" in call and "-B" in call]

    def test_check_pruned_configures_offline(self):
        payload.check_pruned(self.out, self.work, ["glslang-src"], self.tools, {}, "linux-x86_64")
        configures = self.configures()
        self.assertEqual(len(configures), 2)
        for call in configures:
            self.assertIn("-DFETCHCONTENT_FULLY_DISCONNECTED=ON", call)
            self.assertIn("-DCMAKE_POLICY_DEFAULT_CMP0170=NEW", call)

    def test_harvest_fetch_configures_online(self):
        payload.harvest_fetch(self.out / "source", self.work, self.out / "fetch", self.tools, self.out / "deps",
                              {}, "linux-x86_64", self.root / "archives")
        configures = self.configures()
        self.assertEqual(len(configures), 2)
        for call in configures:
            self.assertNotIn("-DFETCHCONTENT_FULLY_DISCONNECTED=ON", call)
            self.assertNotIn("-DCMAKE_POLICY_DEFAULT_CMP0170=NEW", call)


class UpscalerLicenseTests(unittest.TestCase):
    def test_every_license_file_is_shipped(self):
        folder = Path(payload.__file__).resolve().parent / "upscaler-licenses"
        self.assertEqual(sorted(payload.UPSCALER_LICENSES), sorted(p.name for p in folder.iterdir()))

if __name__ == "__main__":
    unittest.main()
