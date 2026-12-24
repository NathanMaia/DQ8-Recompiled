from pathlib import Path
import unittest


APPIMAGE_DIR = Path(__file__).resolve().parents[1] / "appimage"


def code_lines(text):
    """The lines of a script that are not comments, so a note cannot pass a check."""
    return [line for line in text.splitlines() if not line.lstrip().startswith("#")]


class AppImageAssetTests(unittest.TestCase):
    def test_apprun_is_plain_sh_launcher(self):
        # Read bytes so a CRLF line ending fails the shebang check.
        text = (APPIMAGE_DIR / "AppRun").read_bytes().decode("utf-8")
        self.assertTrue(text.startswith("#!/bin/sh\n"))
        self.assertNotIn("APPIMAGE", text)
        self.assertNotIn("LD_LIBRARY_PATH", text)
        self.assertIn('exec "$HERE/usr/bin/dq8-launcher" "$@"', "\n".join(code_lines(text)))

    def test_desktop_entry_keys(self):
        lines = (APPIMAGE_DIR / "dq8recomp.desktop").read_bytes().decode("utf-8").splitlines()
        self.assertEqual(lines[0], "[Desktop Entry]")
        for entry in ("Type=Application", "Name=DQ8Recomp", "Exec=dq8-launcher",
                      "Icon=dq8recomp", "Categories=Game;", "Terminal=false"):
            with self.subTest(entry=entry):
                self.assertIn(entry, lines)

    def test_build_script_verifies_checksum_without_appimagetool(self):
        text = (APPIMAGE_DIR / "build-appimage.sh").read_bytes().decode("utf-8")
        code = "\n".join(code_lines(text))
        self.assertIn("sha256sum -c", code)
        self.assertIn(r'grep -Eq "^squashfs-root/$entry\$"', code)
        self.assertNotIn("appimagetool", code)


if __name__ == "__main__":
    unittest.main()
