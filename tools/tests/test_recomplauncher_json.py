import functools
import json
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "recomplauncher.json"
UI_SETTINGS = ROOT / "src" / "ui" / "ui_settings.cpp"

SCHEMA_URL = "https://recomplauncher.com/schema/recomplauncher.json"
PROGRAMS = ["DQ8Recomp.AppImage", "dq8-launcher", "dq8-launcher.exe", "DQ8Recomp Launcher.app"]
ADVANCED_SETTINGS = {"smooth_2d", "present", "integer_scale", "remove_line_blend",
                     "area_downscale", "mute_in_background"}
PLAIN_SETTINGS = {"fullscreen", "scale", "aspect", "filter", "video_quality", "hd_movies",
                  "volume", "show_fps"}

SECTION_RE = re.compile(r'section == "(\w+)"')
KEY_RE = re.compile(r'key == "(\w+)"')
HANDLER_RE = re.compile(r"\b(parseBool|parseNumber|parseNamed|parseSmooth2d|parseVideoQuality)\(([^;]*)\);")
TABLE_RE = re.compile(r"constexpr Named<[^>]*> (\w+)\[\] = \{(.*?)\};", re.S)
STRING_RE = re.compile(r"= value;")


@functools.lru_cache(maxsize=None)
def manifest():
    return json.loads(MANIFEST.read_text(encoding="utf-8"))


def describe(name, arguments, tables):
    args = [part.strip() for part in arguments.split(",")]
    if name == "parseBool":
        return ("bool", None)
    if name == "parseNumber":
        low, high = (float(re.sub(r"[uf]$", "", part)) for part in args[-2:])
        return ("number", (low, high))
    table = {"parseNamed": args[0], "parseSmooth2d": "kSmooth2dModes",
             "parseVideoQuality": "kVideoQualities"}[name]
    return ("named", tables[table])


@functools.lru_cache(maxsize=None)
def parser_keys():
    """(section, key) -> how apply() in ui_settings.cpp reads it, or None if it isn't read."""
    text = UI_SETTINGS.read_text(encoding="utf-8")
    tables = {name: re.findall(r'"([^"]*)"', block) for name, block in TABLE_RE.findall(text)}
    body = text[text.index("void apply(Settings &s"):]
    body = body[:body.index("} // namespace")]
    events = sorted(
        [(m.start(), m.end(), "section", m.group(1)) for m in SECTION_RE.finditer(body)]
        + [(m.start(), m.end(), "key", m.group(1)) for m in KEY_RE.finditer(body)])
    keys = {}
    section = ""
    for index, (_, end, kind, name) in enumerate(events):
        if kind == "section":
            section = name
            continue
        stop = events[index + 1][0] if index + 1 < len(events) else len(body)
        handler = HANDLER_RE.search(body, end, stop)
        if handler:
            keys[(section, name)] = describe(handler.group(1), handler.group(2), tables)
        elif STRING_RE.search(body, end, stop):
            keys[(section, name)] = ("string", None)  # stored as written, e.g. hd_movies_dir
        else:
            keys[(section, name)] = None
    return keys


def setting_keys(setting):
    if "slider" in setting:
        return [setting["slider"]["key"]]
    return sorted({key for choice in setting["choices"] for key in choice.get("set", {})})


class RecompLauncherManifestTests(unittest.TestCase):
    def assertValidValue(self, kind, value):
        name, detail = kind
        if name == "bool":
            self.assertIn(value, ("0", "1"))
        elif name == "number":
            low, high = detail
            self.assertRegex(value, r"^\d+(\.\d+)?$")
            self.assertTrue(low <= float(value) <= high, f"{value} not in [{low}, {high}]")
        elif name == "string":
            self.assertIsInstance(value, str)
        else:
            self.assertIn(value, detail)

    def test_format_schema_and_no_repo_or_dumps(self):
        data = manifest()
        self.assertEqual(data["$schema"], SCHEMA_URL)
        self.assertIs(type(data["format"]), int)
        self.assertEqual(data["format"], 1)
        self.assertNotIn("repo", data)
        self.assertNotIn("dumps", data)
        for item in data["inputs"]:
            self.assertNotIn("dumps", item)

    def test_game_input(self):
        inputs = manifest()["inputs"]
        self.assertEqual([item["id"] for item in inputs], ["game"])
        game = inputs[0]
        self.assertEqual(game["formats"], [{"type": "file", "extensions": ["iso"]}])
        self.assertEqual(game["check"], {"iso9660": "SLUS_212.07"})
        self.assertIn("SLUS-21207", game["label"])

    def test_start_and_prepare_use_the_same_program(self):
        data = manifest()
        self.assertEqual(data["start"]["program"], PROGRAMS)
        self.assertEqual(data["prepare"]["program"], data["start"]["program"])
        self.assertEqual(data["start"]["args"], ["--play", "--disc={input:game}", "--workspace={data}"])
        self.assertEqual(data["prepare"]["args"], ["--prepare", "--disc={input:game}", "--workspace={data}"])
        self.assertEqual(data["start"]["env"], {"DQ8_HD_MOVIES_DIR": "{data}/mods/movies"})

    def test_prepare_done_path(self):
        done = manifest()["prepare"]["done"]
        self.assertTrue(done)
        for path in done:
            with self.subTest(path=path):
                self.assertTrue(path.startswith("{data}/DQ8Recomp-source"))
                self.assertTrue(path.endswith("build/game/launcher-built.txt"))

    def test_start_prepare_saves_and_config_stay_as_released(self):
        # These stay as the released manifest has them, though the folders below moved. The Quiver ignores "folders"
        # and "saves" and uses the paths its own catalog fixes, and RecompLauncher matches saves by their position in
        # this list: a change here would send a player's saves somewhere else. The start's DQ8_HD_MOVIES_DIR stays
        # too, so the game also looks in the old mods/movies folder, where a player's own movies are, beside the ones
        # it makes in Extracted_Usa/mods/movies (the PS2Recomp MPEG stub reads both).
        data = manifest()
        self.assertEqual(data["start"], {
            "program": PROGRAMS,
            "args": ["--play", "--disc={input:game}", "--workspace={data}"],
            "env": {"DQ8_HD_MOVIES_DIR": "{data}/mods/movies"}})
        self.assertEqual(data["prepare"], {
            "program": PROGRAMS,
            "args": ["--prepare", "--disc={input:game}", "--workspace={data}"],
            "done": ["{data}/DQ8Recomp-source/build/game/launcher-built.txt"]})
        self.assertEqual(data["saves"], ["{data}/Extracted_Usa/mc0", "{data}/Extracted_Usa/mc1"])
        self.assertEqual(data["config"], [
            {"id": "main", "format": "ini", "file": [{"path": "{data}/settings.ini"}]}])

    def test_folders_follow_the_launcher_layout(self):
        # The mods folder is the game's data folder's: the movies, and the HD art pack's textures, both under
        # Extracted_Usa. The logs are the workspace's logs folder, where the launcher writes them with a payload.
        self.assertEqual(manifest()["folders"], {"mods": [{"path": "{data}/Extracted_Usa/mods"}],
                                                 "logs": [{"path": "{data}/logs"}]})

    def test_actions_and_exit_codes(self):
        data = manifest()
        for action in data["actions"]:
            if "open" in action:
                self.assertIn(action["open"], data["folders"])
        self.assertIn("40", data["exit_codes"])

    def test_system_is_minimum_only(self):
        system = manifest()["system"]
        self.assertEqual(set(system), {"minimum"})
        self.assertEqual(set(system["minimum"]), {"os", "storage"})

    def test_config_is_main_ini(self):
        self.assertEqual(manifest()["config"], [
            {"id": "main", "format": "ini", "file": [{"path": "{data}/settings.ini"}]}])

    def test_settings_ids_are_unique_and_point_at_config(self):
        settings = manifest()["settings"]
        ids = [setting["id"] for setting in settings]
        self.assertEqual(len(ids), len(set(ids)))
        for setting in settings:
            with self.subTest(setting=setting["id"]):
                self.assertTrue("choices" in setting or "slider" in setting)
                self.assertIn(setting.get("in", "main"), {"main", "args"})

    def test_settings_keys_exist_in_parser(self):
        parsed = parser_keys()
        for setting in manifest()["settings"]:
            for key in setting_keys(setting):
                with self.subTest(setting=setting["id"], key=key):
                    section, name = key.split("/")
                    self.assertIn((section, name), parsed)
                    self.assertIsNotNone(parsed[(section, name)], "key has no handler in apply()")

    def test_settings_values_and_defaults_are_valid(self):
        parsed = parser_keys()
        for setting in manifest()["settings"]:
            with self.subTest(setting=setting["id"]):
                keys = setting_keys(setting)
                self.assertEqual(len(keys), 1)
                key = keys[0]
                kind = parsed[tuple(key.split("/"))]
                self.assertIsNotNone(kind, "key has no handler in apply()")
                self.assertEqual(set(setting.get("defaults", {})), {key})
                if "slider" in setting:
                    slider = setting["slider"]
                    self.assertEqual(kind[0], "number")
                    self.assertGreater(slider["step"], 0)
                    self.assertLessEqual(slider["min"], slider["max"])
                    self.assertTrue(kind[1][0] <= slider["min"] and slider["max"] <= kind[1][1])
                    self.assertValidValue(kind, setting["defaults"][key])
                    self.assertTrue(slider["min"] <= float(setting["defaults"][key]) <= slider["max"])
                    continue
                values = [choice["set"][key] for choice in setting["choices"]]
                self.assertGreaterEqual(len(values), 2)
                for value in values:
                    self.assertValidValue(kind, value)
                self.assertIn(setting["defaults"][key], values)

    def test_advanced_settings(self):
        settings = manifest()["settings"]
        advanced = {setting["id"] for setting in settings if setting.get("advanced")}
        self.assertEqual(advanced, ADVANCED_SETTINGS)
        self.assertEqual({setting["id"] for setting in settings} - advanced, PLAIN_SETTINGS)

    def test_scale_choices_past_one_are_experimental(self):
        scale = next(setting for setting in manifest()["settings"] if setting["id"] == "scale")
        for choice in scale["choices"]:
            if int(choice["set"]["display/scale"]) > 1:
                with self.subTest(label=choice["label"]):
                    self.assertIn("experimental", choice["label"].lower())

    def test_volume_slider(self):
        volume = next(setting for setting in manifest()["settings"] if setting["id"] == "volume")
        self.assertEqual(volume["slider"], {"key": "sound/volume", "min": 0, "max": 100,
                                            "step": 5, "format": "%d"})
        self.assertEqual(volume["defaults"], {"sound/volume": "100"})


if __name__ == "__main__":
    unittest.main()
