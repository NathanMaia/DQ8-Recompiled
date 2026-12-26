"""The HD art recipe number is set in two places. The generator writes RECEITA_MARCA (tools/hdtex/receitas_comum.py)
into status.txt as recipe=<n>, and the game's client reads it against kRecipe (src/ui/hdart_job.h): a finished pack
with a lower number is outdated. The two numbers must be the same. The test reads the sources as text, so it needs
no game data, no PIL and no GPU."""
import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
RECEITAS_COMUM = ROOT / "tools" / "hdtex" / "receitas_comum.py"
TRABALHO = ROOT / "tools" / "hdtex" / "trabalho.py"
HDART_JOB_H = ROOT / "src" / "ui" / "hdart_job.h"
HDART_JOB_CPP = ROOT / "src" / "ui" / "hdart_job.cpp"
PACOTE_ZIP = ROOT / "tools" / "hdtex" / "pacote_zip.py"


def read(path):
    return path.read_text(encoding="utf-8")


class RecipeNumberTests(unittest.TestCase):
    def test_python_and_cpp_give_the_same_number(self):
        python = re.search(r"^RECEITA_MARCA\s*=\s*(\d+)\s*$", read(RECEITAS_COMUM), re.MULTILINE)
        cpp = re.search(r"inline\s+constexpr\s+uint64_t\s+kRecipe\s*=\s*(\d+)\s*;", read(HDART_JOB_H))
        self.assertIsNotNone(python, "RECEITA_MARCA is not a plain number in receitas_comum.py")
        self.assertIsNotNone(cpp, "kRecipe is not a plain number in hdart_job.h")
        self.assertEqual(int(python.group(1)), int(cpp.group(1)))

    def test_pack_script_repeats_the_recipe_and_the_marks(self):
        # pacote_zip.py is standard library only and does not import receitas_comum (it needs Pillow),
        # so it repeats the recipe number and the mark rules. This keeps the two copies equal.
        pattern = r"^RECEITA_MARCA\s*=\s*(\d+)\s*$"
        python = re.search(pattern, read(RECEITAS_COMUM), re.MULTILINE)
        script = re.search(pattern, read(PACOTE_ZIP), re.MULTILINE)
        self.assertIsNotNone(script, "RECEITA_MARCA is not a plain number in pacote_zip.py")
        self.assertEqual(int(python.group(1)), int(script.group(1)))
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
        self.assertIn('("recipe", str(RECEITA_MARCA))', read(TRABALHO))
        self.assertIn('key == "recipe"', read(HDART_JOB_CPP))


if __name__ == "__main__":
    unittest.main()
