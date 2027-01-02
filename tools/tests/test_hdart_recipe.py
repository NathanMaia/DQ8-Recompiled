"""The HD art recipe numbers are set in more than one place. The generator writes RECEITA_PACOTE
(tools/hdtex/receitas_comum.py, repeated in tools/hdtex/pacote_zip.py) into status.txt as recipe=<n>, and the game's
client reads it against kRecipe (src/ui/hdart_job.h): a finished pack with a lower number is outdated. kRecipe and
both RECEITA_PACOTE must be the same. RECEITA_MARCA is the mark the PNGs carry; both Python copies must agree on it.
The test reads the sources as text, so it needs no game data, no PIL and no GPU. The nine PNG layers of the
control variants (tools/hdtex/controles) are checked as files, and as paths that git does not ignore."""
import re
import shutil
import subprocess
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
RECEITAS_COMUM = ROOT / "tools" / "hdtex" / "receitas_comum.py"
TRABALHO = ROOT / "tools" / "hdtex" / "trabalho.py"
HDART_JOB_H = ROOT / "src" / "ui" / "hdart_job.h"
HDART_JOB_CPP = ROOT / "src" / "ui" / "hdart_job.cpp"
PACOTE_ZIP = ROOT / "tools" / "hdtex" / "pacote_zip.py"
CONTROLES = ROOT / "tools" / "hdtex" / "controles"
CAMADAS_CONTROLES = ("ps2-controls.png", "ps2-action.png", "ps2-flight.png",
                     "xbox-controls.png", "xbox-action.png", "xbox-flight.png",
                     "nintendo-controls.png", "nintendo-action.png", "nintendo-flight.png")


def read(path):
    return path.read_text(encoding="utf-8")


class RecipeNumberTests(unittest.TestCase):
    def plain_number(self, path, name):
        found = re.search(rf"^{name}\s*=\s*(\d+)\s*$", read(path), re.MULTILINE)
        self.assertIsNotNone(found, f"{name} is not a plain number in {path.name}")
        return int(found.group(1))

    def test_python_and_cpp_give_the_same_number(self):
        cpp = re.search(r"inline\s+constexpr\s+uint64_t\s+kRecipe\s*=\s*(\d+)\s*;", read(HDART_JOB_H))
        self.assertIsNotNone(cpp, "kRecipe is not a plain number in hdart_job.h")
        self.assertEqual(self.plain_number(RECEITAS_COMUM, "RECEITA_PACOTE"), int(cpp.group(1)))
        self.assertEqual(self.plain_number(PACOTE_ZIP, "RECEITA_PACOTE"), int(cpp.group(1)))

    def test_pack_script_repeats_the_recipe_and_the_marks(self):
        # pacote_zip.py is standard library only and does not import receitas_comum (it needs Pillow),
        # so it repeats the recipe numbers and the mark rules. This keeps the two copies equal.
        self.assertEqual(self.plain_number(RECEITAS_COMUM, "RECEITA_MARCA"),
                         self.plain_number(PACOTE_ZIP, "RECEITA_MARCA"))
        key = r'^MARCA_CHAVE = "([^"]+)"'
        self.assertEqual(re.search(key, read(RECEITAS_COMUM), re.MULTILINE).group(1),
                         re.search(key, read(PACOTE_ZIP), re.MULTILINE).group(1))
        for name in ("MARCA_GRUPOS", "MARCA_CHAVES"):
            sets = []
            for text in (read(RECEITAS_COMUM), read(PACOTE_ZIP)):
                line = re.search(rf"^{name} = frozenset\(\{{(.*)\}}\)\s*$", text, re.MULTILINE)
                self.assertIsNotNone(line, f"{name} is not a plain frozenset in one of the two files")
                sets.append(set(re.findall(r'"([^"]*)"', line.group(1))))
            self.assertEqual(sets[0], sets[1], name)

    def test_status_file_carries_the_number_under_the_key_the_client_reads(self):
        # trabalho.Trabalho reports recipe through its class attribute; the package generator keeps the default.
        self.assertIn('("recipe", str(self.recipe))', read(TRABALHO))
        self.assertRegex(read(TRABALHO), r"(?m)^    recipe = RECEITA_PACOTE\b")
        self.assertIn('key == "recipe"', read(HDART_JOB_CPP))


class ControlLayerTests(unittest.TestCase):
    """The layers are part of the repository. The payload takes what git sees, and tools/hdtex/**/*.png is
    ignored, so .gitignore must re-include controles/."""

    def test_the_nine_layers_are_in_the_folder(self):
        for nome in CAMADAS_CONTROLES:
            self.assertTrue((CONTROLES / nome).is_file(), nome)

    def test_git_does_not_ignore_the_layers(self):
        if shutil.which("git") is None or not (ROOT / ".git").exists():
            self.skipTest("needs a git checkout and git on PATH")
        for nome in CAMADAS_CONTROLES:
            caminho = (CONTROLES / nome).relative_to(ROOT).as_posix()
            # git check-ignore exits 0 when the path is ignored, 1 when it is not, 128 on an error.
            # --no-index checks the rules alone, so the answer stays the same after the layers are committed.
            resultado = subprocess.run(["git", "check-ignore", "-q", "--no-index", "--", caminho],
                                       cwd=ROOT, capture_output=True)
            self.assertEqual(resultado.returncode, 1, f"{caminho}: git check-ignore returned {resultado.returncode}")


if __name__ == "__main__":
    unittest.main()
