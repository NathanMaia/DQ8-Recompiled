import csv
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import setup  # noqa: E402

CONFIG = Path(__file__).resolve().parents[2] / "config" / "SLUS_212.07"

# A translated function's name ends up in its object file's path. Under a
# launcher's folder that path has little room left of Windows' 260 characters,
# and an overlay's folders leave less than the main program's.
MAX_NAME = {
    "functions.enriched.csv": 43,
    "functions_battle.csv": 38,
    "functions_casino.csv": 38,
    "functions_viewer.csv": 38,
    "functions_title.csv": 39,
    "functions_menu.csv": 40,
    "functions_shop.csv": 40,
}


class FunctionNameTests(unittest.TestCase):
    def test_names_fit_windows_paths(self):
        long_names = []
        for table, limit in MAX_NAME.items():
            with (CONFIG / table).open(encoding="utf-8", newline="") as handle:
                long_names += [f"{table}: {row['Name']}" for row in csv.DictReader(handle)
                               if len(row["Name"]) > limit]
        self.assertEqual(long_names, [])

    def test_stale_long_sources_are_removed(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder)
            stale = output / ("a" * setup.MAX_SOURCE_NAME + ".cpp")
            kept = output / "ps2___TransferControl_00102600_0x102600.cpp"
            stale.touch()
            kept.touch()
            setup.remove_overlong_sources(output)
            self.assertEqual(list(output.iterdir()), [kept])


if __name__ == "__main__":
    unittest.main()
