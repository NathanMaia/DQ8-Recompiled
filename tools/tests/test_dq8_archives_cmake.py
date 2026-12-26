import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CMAKE = shutil.which("cmake")
NINJA = shutil.which("ninja")
# Stands in for CMake's FetchContent module. Each FetchContent_Declare call prints its
# arguments as "DQ8ARG <index> [<value>]", so the test can read what was declared.
FAKE_FETCHCONTENT = """\
function(FetchContent_Declare)
    math(EXPR last "${ARGC} - 1")
    foreach(i RANGE ${last})
        message(STATUS "DQ8ARG ${i} [${ARGV${i}}]")
    endforeach()
endfunction()
"""
# Relative paths throughout, as the cmake on PATH may be Cygwin's.
SCRIPT = "include(cmake/Dq8Archives.cmake)\n"
# The packages of the test index. Each repository is an address that cannot be reached, so
# a clone attempt fails instead of quietly succeeding.
PACKAGES = ["a", "b", "toml11", "sdl3"]
WITH_ARCHIVE = {"a", "sdl3"}


def archive_bytes(name):
    """A .tar.gz with one top folder, as a source release has, holding a CMakeLists.txt."""
    buffer = io.BytesIO()
    members = {
        f"{name}-1.0/CMakeLists.txt": f"cmake_minimum_required(VERSION 3.16)\nproject({name} NONE)\n".encode(),
        f"{name}-1.0/marker.txt": b"unpacked\n",
    }
    with tarfile.open(fileobj=buffer, mode="w:gz") as tar:
        for member, data in members.items():
            info = tarfile.TarInfo(member)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


class ArchivesTestCase(unittest.TestCase):
    def setUp(self):
        if CMAKE is None:
            if "CI" in os.environ:
                self.fail("cmake is not on PATH, and CI is set: the archives module is not checked")
            self.skipTest("cmake is not on PATH")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "cmake").mkdir()
        shutil.copy2(REPO / "cmake" / "Dq8Archives.cmake", self.root / "cmake" / "Dq8Archives.cmake")
        (self.root / "fake").mkdir()
        (self.root / "fake" / "FetchContent.cmake").write_text(FAKE_FETCHCONTENT, encoding="utf-8")
        (self.root / "run.cmake").write_text(SCRIPT, encoding="utf-8")
        self.archives = self.root / "thirdparty" / "archives"
        self.archives.mkdir(parents=True)
        for name in WITH_ARCHIVE:
            (self.archives / f"{name}.tar.gz").write_bytes(archive_bytes(name))
        self.write_index()

    def write_index(self, sha256_of_a=None):
        packages = []
        for name in PACKAGES:
            file = self.archives / f"{name}.tar.gz"
            digest = hashlib.sha256(file.read_bytes()).hexdigest() if name in WITH_ARCHIVE else "0" * 64
            packages.append({
                "name": name, "version": "1.0", "file": file.name, "sha256": digest,
                "url": f"https://invalid.invalid/{file.name}", "git": f"https://invalid.invalid/{name}.git",
                "tag": f"tag-{name}", "license": "MIT",
            })
        for entry in packages:
            if entry["name"] == "a" and sha256_of_a is not None:
                entry["sha256"] = sha256_of_a
        (self.archives / "index.json").write_text(json.dumps({"packages": packages}, indent=1), encoding="utf-8")

    def cmake(self, args):
        return subprocess.run([CMAKE, *args], cwd=self.root, capture_output=True, encoding="utf-8", errors="replace")

    def sha256(self, name):
        return hashlib.sha256((self.archives / f"{name}.tar.gz").read_bytes()).hexdigest()


class DeclarationTests(ArchivesTestCase):
    def declarations(self):
        """The FetchContent_Declare calls of the module: {package: {option: value}}, a bare option as ""."""
        result = self.cmake(["-DCMAKE_MODULE_PATH=fake", "-P", "run.cmake"])
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        calls = []
        for number, value in re.findall(r"DQ8ARG (\d+) \[([^\n]*)\]", output):
            if number == "0":
                calls.append([])
            calls[-1].append(value)
        declared = {}
        for name, *options in calls:
            self.assertNotIn(name, declared, f"{name} is declared twice")
            self.assertEqual(len(options) % 2, 0, options)
            declared[name] = dict(zip(options[0::2], options[1::2]))
        return declared

    def test_a_present_archive_is_unpacked_and_hashed(self):
        option = self.declarations()["a"]
        self.assertTrue(option["URL"].endswith("thirdparty/archives/a.tar.gz"), option["URL"])
        self.assertEqual(option["URL_HASH"], "SHA256=" + self.sha256("a"))
        self.assertNotIn("GIT_REPOSITORY", option)

    def test_a_missing_archive_is_cloned_at_the_index_tag(self):
        self.assertEqual(self.declarations()["b"], {
            "GIT_REPOSITORY": "https://invalid.invalid/b.git", "GIT_TAG": "tag-b", "GIT_SHALLOW": "TRUE"})

    def test_toml11_without_an_archive_is_cloned_without_submodules(self):
        self.assertEqual(self.declarations()["toml11"], {
            "GIT_REPOSITORY": "https://invalid.invalid/toml11.git", "GIT_TAG": "tag-toml11",
            "GIT_SHALLOW": "TRUE", "GIT_SUBMODULES": "",
        })

    def test_every_package_but_sdl3_is_declared_once(self):
        self.assertEqual(set(self.declarations()), {"a", "b", "toml11"})


class PopulateTests(ArchivesTestCase):
    def configure_project(self):
        """Configures a project that populates package a, from its archive."""
        (self.root / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\nproject(t NONE)\n"
            "include(cmake/Dq8Archives.cmake)\nFetchContent_MakeAvailable(a)\n", encoding="utf-8")
        args = ["-S", ".", "-B", "build"]
        if NINJA:
            args += ["-G", "Ninja"]
        return self.cmake(args)

    def test_the_right_hash_unpacks_the_archive(self):
        result = self.configure_project()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.root / "build" / "_deps" / "a-src" / "marker.txt").is_file())

    def test_a_wrong_hash_stops_the_configure(self):
        self.write_index(sha256_of_a="0" * 64)
        result = self.configure_project()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not match expected value", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
