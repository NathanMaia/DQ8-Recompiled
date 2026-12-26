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


def read(path):
    return path.read_text(encoding="utf-8")


class RecipeNumberTests(unittest.TestCase):
    def test_python_and_cpp_give_the_same_number(self):
        python = re.search(r"^RECEITA_MARCA\s*=\s*(\d+)\s*$", read(RECEITAS_COMUM), re.MULTILINE)
        cpp = re.search(r"inline\s+constexpr\s+uint64_t\s+kRecipe\s*=\s*(\d+)\s*;", read(HDART_JOB_H))
        self.assertIsNotNone(python, "RECEITA_MARCA is not a plain number in receitas_comum.py")
        self.assertIsNotNone(cpp, "kRecipe is not a plain number in hdart_job.h")
        self.assertEqual(int(python.group(1)), int(cpp.group(1)))

    def test_status_file_carries_the_number_under_the_key_the_client_reads(self):
        self.assertIn('("recipe", str(RECEITA_MARCA))', read(TRABALHO))
        self.assertIn('key == "recipe"', read(HDART_JOB_CPP))


if __name__ == "__main__":
    unittest.main()
