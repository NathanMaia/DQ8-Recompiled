import hashlib
import importlib.util
import io
import os
from pathlib import Path, PurePosixPath
import stat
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

    def test_the_executable_member_gets_mode_755_and_the_others_do_not(self):
        dest = self.root / "upscaler"
        with mock.patch.object(payload.os, "chmod") as chmod:
            payload.extract_members(self.archive, ["realesrgan-ncnn-vulkan.exe", "models/realesrgan-x4plus.bin"],
                                    dest, executable=("realesrgan-ncnn-vulkan.exe",))
        chmod.assert_called_once_with(dest / "realesrgan-ncnn-vulkan.exe", 0o755)

    @unittest.skipUnless(os.name == "posix", "Windows keeps no Unix mode on disk")
    def test_the_executable_member_is_executable_on_disk(self):
        dest = self.root / "upscaler"
        payload.extract_members(self.archive, ["realesrgan-ncnn-vulkan.exe"], dest,
                                executable=("realesrgan-ncnn-vulkan.exe",))
        self.assertEqual(stat.S_IMODE((dest / "realesrgan-ncnn-vulkan.exe").stat().st_mode), 0o755)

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


# Each payload's notices, with the upscaler version it names: Windows and Linux have HD art, macOS has none.
TARGETS_WITH_NOTICES = (("windows-x86_64", "0.2.5.0"), ("linux-x86_64", "0.2.5.0"), ("macos-arm64", None))


class NoticesTests(unittest.TestCase):
    def test_windows_names_pillow_and_not_ffmpeg(self):
        text = payload.notices("v1", "windows-x86_64", "0.2.5.0")
        self.assertIn(f"Pillow {payload.PILLOW['windows-x86_64'][0]}", text)
        self.assertNotIn("FFmpeg", text)

    def test_linux_names_pillow_the_upscaler_and_ffmpeg(self):
        text = " ".join(payload.notices("v1", "linux-x86_64", "0.2.5.0").split())
        self.assertIn(f"Pillow {payload.PILLOW['linux-x86_64'][0]} MIT-CMU", text)
        self.assertIn("Real-ESRGAN-ncnn-vulkan 0.2.5.0 MIT", text)
        self.assertIn("FFmpeg", text)

    def test_a_payload_without_hd_art_names_neither_pillow_nor_the_upscaler(self):
        for target in ("linux-arm64", "macos-arm64"):
            with self.subTest(target=target):
                text = payload.notices("v1", target, None)
                self.assertNotIn("Pillow", text)
                self.assertNotIn("Real-ESRGAN-ncnn-vulkan", text)

    def test_the_models_in_source_name_their_licenses_on_every_platform(self):
        # source/ carries two models that are not under the GPL, so every release says so.
        for target, upscaler in TARGETS_WITH_NOTICES:
            text = " ".join(payload.notices("v1", target, upscaler).split())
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
        for target, upscaler in TARGETS_WITH_NOTICES:
            text = " ".join(payload.notices("v1", target, upscaler).split())
            self.assertIn("source/thirdparty/fsmangav2/Real-ESRGAN-LICENSE.txt", text)

    def test_the_liberation_fonts_are_credited_on_every_platform_with_their_license_in_the_repository(self):
        repo = Path(__file__).resolve().parents[2]
        self.assertIn(b"SIL OPEN FONT LICENSE", (repo / "thirdparty" / "liberation-fonts" / "LICENSE").read_bytes())
        for target, upscaler in TARGETS_WITH_NOTICES:
            text = " ".join(payload.notices("v1", target, upscaler).split())
            self.assertIn("Liberation 2.1.5 SIL Open Font License 1.1", text)
            self.assertIn("thirdparty/liberation-fonts", text)


class PinTests(unittest.TestCase):
    def test_every_download_is_pinned_by_a_full_sha256(self):
        digests = [digest for _, digest in payload.PYTHON.values()]
        digests += [payload.WINDOWS_PYTHON[2], payload.SDL3[2], payload.SDL3_COPY[1], payload.FFMPEG[2]]
        digests += [digest for _, _, digest in payload.PILLOW.values()]
        digests += [digest for _, _, digest in payload.UPSCALER.values()]
        digests += list(payload.UPSCALER_FILES.values())
        for _, _, pins in payload.WHEELS.values():
            digests += [digest for _, digest in pins.values()]
        for digest in digests:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_windows_fetches_the_cp312_wheel_and_the_release_zip(self):
        self.assertTrue(payload.PILLOW["windows-x86_64"][1].endswith("-cp312-cp312-win_amd64.whl"))
        self.assertTrue(payload.UPSCALER["windows-x86_64"][1].endswith("/realesrgan-ncnn-vulkan-20220424-windows.zip"))

    def test_linux_x86_64_fetches_the_pillow_wheel_and_the_ubuntu_zip_at_their_checked_pins(self):
        # The URLs and SHA-256 values were checked against PyPI's metadata and the release's zip.
        self.assertEqual(payload.PYPI + payload.PILLOW["linux-x86_64"][1],
                         "https://files.pythonhosted.org/packages/e6/99/"
                         "fdf65cc539e266ab93546c261bdf98411fe165c6e4e13f9dbf597097192b/"
                         "pillow-13.0.0-cp312-cp312-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl")
        self.assertEqual(payload.PILLOW["linux-x86_64"][2],
                         "42d63be3af4f9b951b199b0a9d23365d37ab14687e6d77b74940432c8515c4ca")
        self.assertEqual(payload.UPSCALER["linux-x86_64"][1],
                         "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/"
                         "realesrgan-ncnn-vulkan-20220424-ubuntu.zip")
        self.assertEqual(payload.UPSCALER["linux-x86_64"][2],
                         "e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96")

    def test_linux_arm64_fetches_the_aarch64_pillow_wheel_at_its_checked_pin(self):
        # The URL and SHA-256 are PyPI's metadata for Pillow 13.0.0; the wheel itself was not downloaded.
        self.assertEqual(payload.PYPI + payload.PILLOW["linux-arm64"][1],
                         "https://files.pythonhosted.org/packages/3b/bb/"
                         "9e30e8ed18c20800ee327a12107d5249ad8dc444867b3adfcc21654e3c71/"
                         "pillow-13.0.0-cp312-cp312-manylinux_2_27_aarch64.manylinux_2_28_aarch64.whl")
        self.assertEqual(payload.PILLOW["linux-arm64"][2],
                         "8bf295fe459343bc6093c8e5e0df60bfa189e0fcb775a22e2c2488fdeccc6c0d")
        self.assertEqual(payload.PILLOW["linux-arm64"][0], payload.PILLOW["linux-x86_64"][0])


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

    def test_the_animevideo_x3_model_is_pinned_and_copied_with_the_others(self):
        for name in ["models/realesr-animevideov3-x3.bin", "models/realesr-animevideov3-x3.param"]:
            with self.subTest(name=name):
                self.assertIn(name, payload.UPSCALER_FILES)
                self.assertIn(name, payload.UPSCALER_MODELS)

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

    def test_the_test_docker_example_and_studio_trees_are_left_out(self):
        for name in ["thirdparty/simde/test/cmake-packaging/CMakeLists.txt", "thirdparty/simde/docker/Dockerfile",
                     "thirdparty/imgui/examples/README.txt", "thirdparty/imgui/examples/libs/glfw/include/GLFW/glfw3.h",
                     "thirdparty/PS2Recomp/ps2xStudio/CMakeLists.txt"]:
            self.assertTrue(payload.left_out_of_player_source(name), name)

    def test_the_trees_are_matched_by_path_parts_not_by_text(self):
        for name in ["thirdparty/simde/testing.h", "thirdparty/simde/dockerfile_notes.txt",
                     "thirdparty/imgui/examples_extra.txt", "thirdparty/PS2Recomp/ps2xStudioNotes.md"]:
            self.assertFalse(payload.left_out_of_player_source(name), name)

    def test_what_the_build_reads_from_the_submodules_stays(self):
        for name in ["thirdparty/simde/simde/arm/neon.h", "thirdparty/imgui/imgui.cpp",
                     "thirdparty/imgui/backends/imgui_impl_sdl3.cpp", "thirdparty/imgui/misc/fonts/Roboto-Medium.ttf",
                     "thirdparty/imgui/docs/FONTS.md", "thirdparty/PS2Recomp/ps2xAnalyzer/CMakeLists.txt"]:
            self.assertFalse(payload.left_out_of_player_source(name), name)

    def test_ps2xtest_is_left_out_and_the_build_does_not_need_it(self):
        # tools/runtime/CMakeLists.txt lists its sources: the root adds it only when this file is there.
        check = "thirdparty/PS2Recomp/ps2xTest/src/ee_fiber_tests.cpp"
        self.assertTrue(payload.left_out_of_player_source(check))
        root = (Path(__file__).resolve().parents[2] / "CMakeLists.txt").read_text(encoding="utf-8")
        guard = root.index('if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/' + check + '")')
        # Between the if and its else, so that it is not added without the file.
        self.assertIn("add_subdirectory(tools/runtime", root[guard:root.index("else()", guard)])
        self.assertEqual(root.count("add_subdirectory(tools/runtime"), 1)

    def test_license_files_in_the_left_out_trees_stay(self):
        self.assertFalse(payload.left_out_of_player_source("thirdparty/imgui/examples/libs/glfw/COPYING.txt"))
        self.assertTrue(payload.left_out_of_player_source("thirdparty/imgui/examples/README.txt"))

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


class SourceReleaseListTests(unittest.TestCase):
    def test_the_source_release_lists_the_five_trees_the_player_copy_prunes(self):
        # release.yml packs git ls-files --recurse-submodules with nothing left out, so these
        # trees are in the GPL source while they are tracked and checked out.
        repo = Path(__file__).resolve().parents[2]
        listing = subprocess.run(["git", "-C", str(repo), "ls-files", "--recurse-submodules", "-z"],
                                 check=True, capture_output=True).stdout.decode().split("\0")
        for tree in ["thirdparty/simde/test", "thirdparty/simde/docker", "thirdparty/imgui/examples",
                     "thirdparty/PS2Recomp/ps2xTest", "thirdparty/PS2Recomp/ps2xStudio"]:
            parts = PurePosixPath(tree).parts
            self.assertTrue(any(PurePosixPath(name).parts[:len(parts)] == parts for name in listing if name), tree)


    def test_the_workflow_packs_that_list_and_not_the_player_copy(self):
        repo = Path(__file__).resolve().parents[2]
        workflow = (repo / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
        start = workflow.index("- name: Add the source and FFmpeg's")
        step = workflow[start:workflow.index("- uses:", start)]
        self.assertIn("git ls-files --recurse-submodules -z | tar", step)
        self.assertNotIn("payload/source", step)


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

class HdArtTests(unittest.TestCase):
    """add_hd_art on stand-ins: a zip for the upscaler, a wheel for Pillow, and a checkout whose
    models carry stand-in pins. The downloads are recorded, never fetched."""
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.repo = self.root / "repo"
        self.tools = self.root / "out" / "tools"
        self.licenses = self.root / "out" / "licenses"
        model = self.repo / "tools" / "upscaler" / "models" / "realesrgan-x4plus.bin"
        model.parent.mkdir(parents=True)
        model.write_bytes(b"model")
        patch = mock.patch.object(payload, "UPSCALER_MODELS",
                                  {"models/realesrgan-x4plus.bin": hashlib.sha256(b"model").hexdigest()})
        patch.start()
        self.addCleanup(patch.stop)
        self.upscaler_zip = self.root / "upscaler.zip"
        with zipfile.ZipFile(self.upscaler_zip, "w") as zipped:
            zipped.writestr("realesrgan-ncnn-vulkan", b"binary")
            zipped.writestr("vcomp140.dll", b"runtime")
        self.wheel = self.root / "pillow.whl"
        with zipfile.ZipFile(self.wheel, "w") as zipped:
            zipped.writestr("PIL/__init__.py", b"")
            zipped.writestr("pillow.libs/libjpeg-stand-in.so", b"library")
            zipped.writestr("pillow-13.0.0.dist-info/METADATA", b"Metadata-Version: 2.1\n")
            zipped.writestr("pillow-13.0.0.dist-info/licenses/LICENSE", b"Pillow license")
        self.requests = []

    def download(self, url, sha256):
        """Stands in for payload.fetch: returns the stand-in for the URL and records the request."""
        self.requests.append((url, sha256))
        return self.upscaler_zip if url.endswith(".zip") else self.wheel

    def test_site_packages_is_where_each_python_keeps_its_packages(self):
        tools = Path("out") / "tools"
        self.assertEqual(payload.site_packages("windows-x86_64", tools), tools / "python" / "Lib" / "site-packages")
        self.assertEqual(payload.site_packages("linux-x86_64", tools),
                         tools / "python" / "lib" / "python3.12" / "site-packages")

    def test_linux_x86_64_gets_the_pinned_binary_the_checkouts_models_and_pillow(self):
        version = payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download)
        self.assertEqual(version, "0.2.5.0")
        self.assertEqual(self.requests, [
            (payload.UPSCALER["linux-x86_64"][1], payload.UPSCALER["linux-x86_64"][2]),
            (payload.PYPI + payload.PILLOW["linux-x86_64"][1], payload.PILLOW["linux-x86_64"][2]),
        ])
        upscaler = self.tools / "upscaler"
        self.assertEqual((upscaler / "realesrgan-ncnn-vulkan").read_bytes(), b"binary")
        self.assertEqual((upscaler / "models" / "realesrgan-x4plus.bin").read_bytes(), b"model")
        self.assertFalse((upscaler / "vcomp140.dll").exists())
        site = payload.site_packages("linux-x86_64", self.tools)
        self.assertTrue((site / "PIL" / "__init__.py").is_file())
        self.assertTrue((site / "pillow.libs" / "libjpeg-stand-in.so").is_file())
        self.assertTrue((self.licenses / "Pillow" / "LICENSE").is_file())
        self.assertTrue((self.licenses / "Real-ESRGAN" / "ncnn-LICENSE.txt").is_file())

    def test_the_linux_binary_gets_mode_755(self):
        with mock.patch.object(payload.os, "chmod", wraps=os.chmod) as chmod:
            payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download)
        chmod.assert_any_call(self.tools / "upscaler" / "realesrgan-ncnn-vulkan", 0o755)

    @unittest.skipUnless(os.name == "posix", "Windows keeps no Unix mode on disk")
    def test_the_linux_binary_is_executable_on_disk(self):
        payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download)
        mode = stat.S_IMODE((self.tools / "upscaler" / "realesrgan-ncnn-vulkan").stat().st_mode)
        self.assertEqual(mode, 0o755)

    def test_windows_keeps_pillow_in_lib_site_packages_and_takes_its_runtime_from_the_release(self):
        with mock.patch.object(payload, "UPSCALER_FILES", {}), \
                mock.patch.object(payload, "UPSCALER_RUNTIME", ("vcomp140.dll",)):
            version = payload.add_hd_art("windows-x86_64", self.repo, self.tools, self.licenses, self.download)
        self.assertEqual(version, "0.2.5.0")
        self.assertTrue((self.tools / "python" / "Lib" / "site-packages" / "PIL" / "__init__.py").is_file())
        self.assertEqual((self.tools / "upscaler" / "vcomp140.dll").read_bytes(), b"runtime")
        self.assertEqual([url for url, _ in self.requests],
                         [payload.UPSCALER["windows-x86_64"][1], payload.PYPI + payload.PILLOW["windows-x86_64"][1]])

    def test_upscaler_dir_replaces_the_pinned_binary_and_keeps_the_checkouts_models(self):
        built = self.root / "built"
        built.mkdir()
        (built / "realesrgan-ncnn-vulkan").write_bytes(b"built here")
        with mock.patch.object(payload.os, "chmod", wraps=os.chmod) as chmod:
            version = payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download, built)
        self.assertEqual(version, "built from source")
        binary = self.tools / "upscaler" / "realesrgan-ncnn-vulkan"
        self.assertEqual(binary.read_bytes(), b"built here")
        chmod.assert_any_call(binary, 0o755)
        self.assertTrue((self.tools / "upscaler" / "models" / "realesrgan-x4plus.bin").is_file())
        self.assertEqual([url for url, _ in self.requests], [payload.PYPI + payload.PILLOW["linux-x86_64"][1]])

    def test_upscaler_dir_without_the_binary_stops_before_any_download(self):
        with self.assertRaises(SystemExit):
            payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download,
                               self.root / "empty")
        self.assertEqual(self.requests, [])

    def test_upscaler_dir_is_for_linux_only(self):
        for target in ("windows-x86_64", "macos-arm64"):
            with self.subTest(target=target), self.assertRaises(SystemExit):
                payload.add_hd_art(target, self.repo, self.tools, self.licenses, self.download, self.root)
        self.assertEqual(self.requests, [])

    def test_a_built_upscaler_needs_a_pillow_pinned_for_its_platform(self):
        built = self.root / "built"
        built.mkdir()
        (built / "realesrgan-ncnn-vulkan").write_bytes(b"built here")
        with mock.patch.dict(payload.PILLOW):
            del payload.PILLOW["linux-arm64"]
            with self.assertRaisesRegex(SystemExit, "Pillow pinned for linux-arm64"):
                payload.add_hd_art("linux-arm64", self.repo, self.tools, self.licenses, self.download, built)
        self.assertEqual(self.requests, [])
        self.assertFalse((self.tools / "upscaler").exists())

    def test_linux_arm64_with_a_built_upscaler_gets_its_binary_the_checkouts_models_and_pillow(self):
        built = self.root / "built"
        built.mkdir()
        (built / "realesrgan-ncnn-vulkan").write_bytes(b"built here")
        with mock.patch.object(payload.os, "chmod", wraps=os.chmod) as chmod:
            version = payload.add_hd_art("linux-arm64", self.repo, self.tools, self.licenses, self.download, built)
        self.assertEqual(version, "built from source")
        self.assertEqual([url for url, _ in self.requests], [payload.PYPI + payload.PILLOW["linux-arm64"][1]])
        binary = self.tools / "upscaler" / "realesrgan-ncnn-vulkan"
        self.assertEqual(binary.read_bytes(), b"built here")
        chmod.assert_any_call(binary, 0o755)
        self.assertTrue((self.tools / "upscaler" / "models" / "realesrgan-x4plus.bin").is_file())
        site = payload.site_packages("linux-arm64", self.tools)
        self.assertTrue((site / "PIL" / "__init__.py").is_file())
        self.assertTrue((self.licenses / "Pillow" / "LICENSE").is_file())

    def test_a_platform_without_a_pinned_upscaler_gets_no_hd_art(self):
        for target in ("linux-arm64", "macos-arm64"):
            with self.subTest(target=target):
                self.assertIsNone(payload.add_hd_art(target, self.repo, self.tools, self.licenses, self.download))
        self.assertEqual(self.requests, [])
        self.assertFalse((self.tools / "upscaler").exists())
        self.assertFalse((self.licenses / "Pillow").exists())

    def test_a_checkout_without_its_models_stops_before_any_download(self):
        (self.repo / "tools" / "upscaler" / "models" / "realesrgan-x4plus.bin").unlink()
        with self.assertRaises(SystemExit):
            payload.add_hd_art("linux-x86_64", self.repo, self.tools, self.licenses, self.download)
        self.assertEqual(self.requests, [])

    def test_the_import_check_names_pillow_only_where_the_payload_has_the_hd_art(self):
        self.assertIn("PIL.Image", payload.import_check_modules(True))
        self.assertNotIn("PIL", payload.import_check_modules(False))
        self.assertIn("threading", payload.import_check_modules(False))


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.out = Path(self.temp.name) / "payload"
        tools = self.out / "tools"
        self.tools = {"python": tools / "python" / "bin" / "python3", "cmake_bin": tools / "cmake" / "bin",
                      "ninja_bin": tools / "ninja" / "bin", "pkgconf": tools / "pkgconf" / "bin" / "pkgconf"}
        self.recompiler = tools / "ps2recomp" / "ps2_recomp"

    def test_a_payload_without_hd_art_names_no_upscaler_and_no_pillow(self):
        manifest = payload.payload_manifest("v1", "linux-arm64", self.out, self.tools, self.recompiler,
                                            ["glslang-src"], None)
        self.assertNotIn("upscaler", manifest["paths"])
        self.assertNotIn("Pillow", manifest["versions"])
        self.assertNotIn("Real-ESRGAN-ncnn-vulkan", manifest["versions"])
        self.assertEqual(manifest["versions"]["FFmpeg"], payload.FFMPEG[0])
        self.assertEqual(manifest["fetched"], ["glslang-src"])

    def test_a_payload_with_hd_art_names_the_upscaler_and_pillow(self):
        manifest = payload.payload_manifest("v1", "linux-x86_64", self.out, self.tools, self.recompiler, [],
                                            "0.2.5.0")
        self.assertEqual(manifest["paths"]["upscaler"], "tools/upscaler/realesrgan-ncnn-vulkan")
        self.assertEqual(manifest["versions"]["Pillow"], payload.PILLOW["linux-x86_64"][0])
        self.assertEqual(manifest["versions"]["Real-ESRGAN-ncnn-vulkan"], "0.2.5.0")

    def test_a_built_linux_arm64_upscaler_is_named_with_its_pillow(self):
        manifest = payload.payload_manifest("v1", "linux-arm64", self.out, self.tools, self.recompiler, [],
                                            "built from source")
        self.assertEqual(manifest["paths"]["upscaler"], "tools/upscaler/realesrgan-ncnn-vulkan")
        self.assertEqual(manifest["versions"]["Pillow"], payload.PILLOW["linux-arm64"][0])
        self.assertEqual(manifest["versions"]["Real-ESRGAN-ncnn-vulkan"], "built from source")

    def test_windows_names_its_upscaler_exe_and_no_ffmpeg(self):
        manifest = payload.payload_manifest("v1", "windows-x86_64", self.out, self.tools,
                                            self.recompiler.with_suffix(".exe"), [], "0.2.5.0")
        self.assertEqual(manifest["paths"]["upscaler"], "tools/upscaler/realesrgan-ncnn-vulkan.exe")
        self.assertNotIn("FFmpeg", manifest["versions"])


if __name__ == "__main__":
    unittest.main()
