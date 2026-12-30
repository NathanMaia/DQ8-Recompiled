import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CMAKE = shutil.which("cmake")
GIT = shutil.which("git")
DEV = "0.0.0-dev"
# Runs dq8_read_version on the folder given as -DSOURCE and prints the result as "DQ8VERSION [<value>]".
SCRIPT = """\
include(cmake/Dq8Version.cmake)
dq8_read_version(DQ8_VERSION "${SOURCE}")
message(STATUS "DQ8VERSION [${DQ8_VERSION}]")
"""
# Relative paths throughout, as the cmake on PATH may be Cygwin's.
# A git executable that does not exist: the module then runs as if git were not installed.
NO_GIT = "-DGIT_EXECUTABLE=no-such-git"


class VersionCase(unittest.TestCase):
    def setUp(self):
        if CMAKE is None:
            if "CI" in os.environ:
                self.fail("cmake is not on PATH, and CI is set: the version module is not checked")
            self.skipTest("cmake is not on PATH")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "cmake").mkdir()
        shutil.copy2(REPO / "cmake" / "Dq8Version.cmake", self.root / "cmake" / "Dq8Version.cmake")
        (self.root / "run.cmake").write_text(SCRIPT, encoding="utf-8")
        self.tree = self.root / "tree"
        self.tree.mkdir()

    def write_version(self, text):
        (self.tree / "VERSION").write_bytes(text.encode("utf-8"))

    def read_version(self, *options):
        result = subprocess.run(
            [CMAKE, *options, "-DSOURCE=tree", "-P", "run.cmake"],
            cwd=self.root, capture_output=True, encoding="utf-8", errors="replace")
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        match = re.search(r"DQ8VERSION \[([^\n]*)\]", output)
        self.assertIsNotNone(match, output)
        return match.group(1)


class VersionFileTests(VersionCase):
    def test_the_first_line_of_the_version_file_is_the_version(self):
        for text, expected in [
            ("1.2.3-rc.1+build.5\n", "1.2.3-rc.1+build.5"),
            ("2.0.0\r\nignored line\n", "2.0.0"),
            ("1.2.3", "1.2.3"),
        ]:
            with self.subTest(text=text):
                self.write_version(text)
                self.assertEqual(self.read_version(NO_GIT), expected)

    def test_an_invalid_version_file_is_skipped(self):
        # The folder is no git repository, so the fallback is the dev placeholder.
        for text in ["", "\n1.2.3\n", "1.2 3\n", "v1/2\n"]:
            with self.subTest(text=text):
                self.write_version(text)
                self.assertEqual(self.read_version(NO_GIT), DEV)

    def test_no_version_file_and_no_git_gives_the_dev_placeholder(self):
        self.assertEqual(self.read_version(NO_GIT), DEV)


class GitVersionTests(VersionCase):
    def setUp(self):
        super().setUp()
        if GIT is None:
            if "CI" in os.environ:
                self.fail("git is not on PATH, and CI is set: the git describe fallback is not checked")
            self.skipTest("git is not on PATH")
        self.git("init", "-q")
        (self.tree / "file.txt").write_text("content\n", encoding="utf-8")
        self.git("add", "file.txt")
        self.git("commit", "-q", "-m", "initial")
        self.git("tag", "v1.2.3")

    def git(self, *args):
        subprocess.run(
            [GIT, "-c", "commit.gpgsign=false", "-c", "user.name=dq8-test",
             "-c", "user.email=dq8-test@example.invalid", *args],
            cwd=self.tree, check=True, capture_output=True)

    def test_git_describe_is_used_without_a_version_file(self):
        self.assertEqual(self.read_version(), "v1.2.3")

    def test_an_invalid_version_file_falls_back_to_git(self):
        self.write_version("2.0 beta\n")
        self.assertEqual(self.read_version(), "v1.2.3")

    def test_the_version_file_wins_inside_a_git_repo(self):
        self.write_version("2.0.0-custom\n")
        self.assertEqual(self.read_version(), "2.0.0-custom")


if __name__ == "__main__":
    unittest.main()
