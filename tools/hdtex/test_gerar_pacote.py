"""Tests for gerar_pacote and trabalho: exit codes, the work folder, resumption, cancel and counts.

Synthetic data only: fake recipe modules write 1x1 PNGs, the upscaler probe is replaced, and
pacote.json is the list of 956 images. No game data and no GPU are needed. The process
tests run this file again as a driver (python -I -B test_gerar_pacote.py <args>), which installs
the fakes and calls gerar_pacote.main().
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import subprocess
import sys
import tempfile
import time
import types
import unittest
from collections import Counter
from pathlib import Path
from unittest import mock

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import gerar_pacote as gp  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
import receitas_comum as rc  # noqa: E402
import trabalho as tb  # noqa: E402

GB = 1024 ** 3
MB = 1024 ** 2
# Which fake module makes which groups, as the real recipe modules do (receitas_folhas makes none here).
FAKE_GROUPS = {
    "receitas_basicas": ("botoes", "moedas"),
    "receitas_janelas": ("paineis", "glifos"),
    "receitas_mapas": ("mapas", "mapaicones", "marcador"),
    "receitas_controles": ("mapas_xbox", "mapas_nintendo"),
    "receitas_icones": ("icones", "retratos"),
    "receitas_folhas": (),
}
EXPECTED_MAPAS_GROUPS = 223 + 17 + 1  # images of mapas, mapaicones and marcador


def fake_modules(shared: dict, wait: bool) -> dict[str, types.ModuleType]:
    """Fake recipe modules. Each writes a 1x1 PNG per image it has not finished, and emits every item."""

    def make(name: str, groups: tuple[str, ...]) -> types.ModuleType:
        module = types.ModuleType(name)
        module.GRUPOS = groups

        def run(items: list[dict], env) -> None:
            if wait:
                while not env.cancel.wait(0.05):
                    pass
                raise hu.Cancelled()
            for item in items:
                if env.done(item):
                    env.emit(item)
                    continue
                env.save(item, Image.new("RGBA", (1, 1), (255, 255, 255, 255)))
                if shared.get("log"):
                    with open(shared["log"], "a", encoding="utf-8") as handle:
                        handle.write(f"{item['grupo']}/{item['chave']}\n")
                env.emit(item)
                shared["made"] = shared.get("made", 0) + 1
                if shared.get("die_after") and shared["made"] >= shared["die_after"]:
                    os._exit(9)  # a hard kill in the middle of the run

        module.run = run
        return module

    return {name: make(name, groups) for name, groups in FAKE_GROUPS.items()}


def read_status(saida: Path) -> dict[str, str]:
    text = (saida / tb.WORK_FOLDER / tb.STATUS_FILE).read_text(encoding="utf-8")
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)


def count_pngs(saida: Path) -> int:
    return sum(1 for path in saida.glob("*/*.png"))


def make_models(folder: Path) -> None:
    """The model files the run checks for (empty: the upscaler itself is faked)."""
    folder.mkdir(parents=True, exist_ok=True)
    for name in gp.REQUIRED_MODELS:
        for extension in (".param", ".bin"):
            (folder / (name + extension)).write_bytes(b"")


def make_third_party(repo: Path) -> tuple[tuple[str, str], ...]:
    """Synthetic thirdparty model files under repo; returns their SHA-256 table (THIRD_PARTY_MODELS)."""
    table = []
    for index, (relative, _real_digest) in enumerate(gp.THIRD_PARTY_MODELS):
        content = f"synthetic model {index}".encode("ascii")
        (repo / relative).parent.mkdir(parents=True, exist_ok=True)
        (repo / relative).write_bytes(content)
        table.append((relative, hashlib.sha256(content).hexdigest()))
    return tuple(table)


def driver_main(argv: list[str]) -> int:
    """Runs gerar_pacote.main with the fakes; flags come from the environment (FAKE_FLAGS etc.)."""
    flags = set(filter(None, os.environ.get("FAKE_FLAGS", "").split(",")))
    log = os.environ.get("FAKE_LOG")
    shared = {"log": Path(log) if log else None, "die_after": int(os.environ.get("FAKE_DIE_AFTER", "0"))}
    gp.probe_upscaler = lambda *args, **kwargs: None
    if "disk_later" in flags:
        tb.DISK_SECONDS = 0.2
        started = time.monotonic()
        # Plenty of space for the start checks, then the volume runs short mid-run.
        gp.free_bytes = lambda path: 10 * GB if time.monotonic() - started < 5.0 else MB
    sys.modules.update(fake_modules(shared, wait="wait" in flags))
    return gp.main(argv)


class ManifestAndRecipeTests(unittest.TestCase):
    def test_manifest_has_956_images_in_three_stages(self) -> None:
        items = gp.load_manifest(gp.MANIFEST)
        self.assertEqual(len(items), 956)
        self.assertEqual(Counter(item["etapa"] for item in items), {1: 439, 2: 268, 3: 249})

    def test_manifest_with_wrong_total_is_fatal(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            path = Path(tmp) / "pacote.json"
            entry = {"grupo": "icones", "chave": "a", "etapa": 1, "tamanho": [32, 32]}
            path.write_text(json.dumps({"total": 3, "imagens": [entry, dict(entry, chave="b")]}),
                            encoding="utf-8")
            with self.assertRaises(gp.Fatal):
                gp.load_manifest(path)

    def test_declaration_forms(self) -> None:
        item = {"grupo": "icones", "chave": "k1"}
        by_function = types.SimpleNamespace(atende=lambda it: it["grupo"] == "icones")
        self.assertTrue(gp.declaration_of(by_function)(item))
        by_serve = types.SimpleNamespace(serve=lambda it: it["chave"] == "k1")
        self.assertTrue(gp.declaration_of(by_serve)(item))
        self.assertFalse(gp.declaration_of(by_serve)({"grupo": "icones", "chave": "k2"}))
        by_pertence = types.SimpleNamespace(pertence=lambda it: it["chave"] == "k1")
        self.assertTrue(gp.declaration_of(by_pertence)(item))
        by_list = types.SimpleNamespace(ITENS=[{"grupo": "icones", "chave": "k1"}])
        self.assertTrue(gp.declaration_of(by_list)(item))
        self.assertFalse(gp.declaration_of(by_list)({"grupo": "icones", "chave": "k2"}))
        by_bare_key = types.SimpleNamespace(ATENDE=["k1"])
        self.assertTrue(gp.declaration_of(by_bare_key)(item))
        by_group = types.SimpleNamespace(GRUPOS=("icones",))
        self.assertTrue(gp.declaration_of(by_group)(item))
        self.assertIsNone(gp.declaration_of(types.SimpleNamespace()))

    def test_recipe_dependencies_set_the_order(self) -> None:
        def recipe(name: str, after: tuple[str, ...] = ()) -> gp.Recipe:
            return gp.Recipe(name, object(), lambda item: False, after)

        # basicas must wait for mapas here, against the default order.
        recipes = [recipe("receitas_basicas", ("receitas_mapas",)), recipe("receitas_mapas"),
                   recipe("receitas_folhas", ("receitas_janelas",)), recipe("receitas_janelas")]
        names = [r.name for r in gp.order_recipes(recipes)]
        self.assertLess(names.index("receitas_mapas"), names.index("receitas_basicas"))
        self.assertLess(names.index("receitas_janelas"), names.index("receitas_folhas"))

    def test_first_module_in_order_owns_a_shared_image(self) -> None:
        item = {"grupo": "icones", "chave": "k1", "etapa": 1, "tamanho": [32, 32]}
        first = gp.Recipe("receitas_basicas", object(), lambda it: True, ())
        second = gp.Recipe("receitas_mapas", object(), lambda it: True, ())
        owners = gp.assign_owners([item], [first, second])
        self.assertIs(owners[("icones", "k1")], first)

    def test_receitas_icones_runs_before_folhas_in_the_default_order(self) -> None:
        order = list(gp.RECIPE_MODULES)
        self.assertLess(order.index("receitas_icones"), order.index("receitas_folhas"))
        names = [recipe.name for recipe in gp.order_recipes(gp.load_recipes())]
        self.assertEqual(names, order)  # no module sets DEPENDE, so the default order holds

    def test_each_item_of_the_manifest_has_exactly_one_owner(self) -> None:
        items = gp.load_manifest(gp.MANIFEST)
        recipes = gp.load_recipes()
        wrong = []
        for item in items:
            owners = [recipe.name for recipe in recipes if recipe.declares is not None and recipe.declares(item)]
            if len(owners) != 1:
                wrong.append((f"{item['grupo']}/{item['chave']}", owners))
        self.assertEqual(wrong, [])


class WorkFolderTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.package = Path(self._tmp.name) / "pacote"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def make(self, clock=None) -> tb.Trabalho:
        return tb.Trabalho(self.package, 42, free_space=lambda path: GB, clock=clock or (lambda: 0.0))

    def test_status_has_the_contract_keys_and_no_eta_at_start(self) -> None:
        text = self.make().render(0.0)
        keys = [line.split("=", 1)[0] for line in text.splitlines()]
        for key in ("version", "id", "pid", "state", "stage", "stage_index", "stage_count", "done", "total",
                    "units_done", "units_total", "elapsed_ms", "beat", "failed"):
            self.assertIn(key, keys)
        self.assertNotIn("eta_ms", keys)
        self.assertIn("state=starting", text.splitlines())
        self.assertIn(f"pid={os.getpid()}", text.splitlines())

    def test_eta_is_empty_until_this_run_makes_progress(self) -> None:
        now = [0.0]
        trab = self.make(clock=lambda: now[0])
        trab.total_units = 1000
        now[0] = 10.0
        self.assertIsNone(trab.eta_ms(10.0))
        self.assertNotIn("eta_ms", trab.render(10.0))

    def test_eta_starts_from_the_prior_then_follows_this_runs_speed(self) -> None:
        now = [0.0]
        trab = self.make(clock=lambda: now[0])
        trab.total_units = 1000
        trab.count(100)  # the first progress of this run
        # (elapsed + ETA_PRIOR) / (units_run + ETA_PRIOR) ms per unit; 900 units left
        self.assertEqual(trab.eta_ms(3.0), int(900 * 33000 / 30100))
        self.assertEqual(trab.eta_ms(10.0), int(900 * 40000 / 30100))

    def test_eta_at_the_first_progress_is_not_absurd(self) -> None:
        # The case that showed 3298 s for a run of about 465 s: a few seconds in, with little done.
        now = [0.0]
        trab = self.make(clock=lambda: now[0])
        trab.total_units = 583780
        now[0] = 3.0
        trab.advance(100)
        eta = trab.eta_ms(3.0)
        self.assertGreater(eta, 0.9 * 583680)
        self.assertLess(eta, 1.2 * 583680)

    def test_the_prior_fades_as_this_run_makes_more_progress(self) -> None:
        now = [0.0]
        trab = self.make(clock=lambda: now[0])
        trab.total_units = 2000000
        now[0] = 1000.0
        trab.count(1000000)  # 1 ms of real time per unit: the estimate is exactly the rest
        self.assertEqual(trab.eta_ms(1000.0), 1000000)

    def test_images_found_on_disk_are_not_work_of_this_run(self) -> None:
        now = [0.0]
        trab = self.make(clock=lambda: now[0])
        trab.total_units = 1000
        trab.count(500, fresh=False)
        now[0] = 10.0
        self.assertIsNone(trab.eta_ms(10.0))
        trab.count(100)  # first real progress: 400 units left
        self.assertEqual(trab.eta_ms(10.0), int(400 * 40000 / 30100))

    def test_cancel_request_shows_as_cancelling(self) -> None:
        trab = self.make()
        trab._state = "running"
        trab.cancel.set()
        self.assertIn("state=cancelling", trab.render(0.0).splitlines())

    def test_publish_retries_while_a_reader_holds_the_file(self) -> None:
        trab = self.make()
        real_replace = os.replace
        calls = []

        def flaky(source, target):
            calls.append(target)
            if len(calls) < 3:
                raise PermissionError("held by a reader")
            return real_replace(source, target)

        with mock.patch.object(tb, "REPLACE_WAIT_SECONDS", 0.0), mock.patch.object(tb.os, "replace", flaky):
            trab._publish("state=running\n")
        self.assertEqual(len(calls), 3)
        self.assertEqual((self.package / tb.WORK_FOLDER / tb.STATUS_FILE).read_text(encoding="utf-8"),
                         "state=running\n")

    def test_second_lock_on_the_same_folder_is_refused(self) -> None:
        path = self.package / tb.WORK_FOLDER / tb.LOCK_FILE
        first = tb.FolderLock(path)
        second = tb.FolderLock(path)
        self.assertTrue(first.acquire())
        self.assertFalse(second.acquire())
        first.release()
        self.assertTrue(second.acquire())
        second.release()

    def test_cancel_request_waiting_when_a_run_begins_is_respected(self) -> None:
        folder = self.package / tb.WORK_FOLDER
        folder.mkdir(parents=True)
        (folder / tb.CANCEL_FILE).write_text("", encoding="utf-8")
        trab = self.make()
        self.assertTrue(trab.acquire())
        trab.begin(total=853, total_units=1, stage_count=3, disk_path=self.package)
        self.assertTrue(trab.cancel.is_set())
        self.assertTrue((folder / tb.CANCEL_FILE).exists())  # finish() is what removes it
        trab.finish("cancelled")
        self.assertFalse((folder / tb.CANCEL_FILE).exists())


class RunTests(unittest.TestCase):
    """main() in this process, with fake recipes and no upscaler."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        root = Path(self._tmp.name)
        self.dados = root / "Extracted_Usa"
        self.dados.mkdir()
        for name in ("DATA.DAT", "DATA.HD6"):
            (self.dados / name).write_bytes(b"")
        self.upscaler = root / "realesrgan-ncnn-vulkan.exe"
        self.upscaler.write_bytes(b"")
        self.models = root / "models"
        make_models(self.models)
        self.saida = root / "pacote"
        self.log = root / "writes.log"
        self.repo = root / "repo"  # stands for the repository: its thirdparty models are synthetic
        table = make_third_party(self.repo)
        for patch in (mock.patch.object(gp, "REPO", self.repo),
                      mock.patch.object(gp, "THIRD_PARTY_MODELS", table)):
            patch.start()
            self.addCleanup(patch.stop)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def argv(self, run_id: int = 7) -> list[str]:
        return ["--dados", str(self.dados), "--saida", str(self.saida), "--upscaler", str(self.upscaler),
                "--modelos", str(self.models), "--id", str(run_id)]

    def run_main(self, *, modules: dict | None = None) -> tuple[int, str]:
        output = io.StringIO()
        patches = [mock.patch.object(gp, "probe_upscaler", lambda *a, **k: None)]
        if modules is not None:
            patches.append(mock.patch.dict(sys.modules, modules))
        for patch in patches:
            patch.start()
        try:
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                code = gp.main(self.argv())
        finally:
            for patch in reversed(patches):
                patch.stop()
        return code, output.getvalue()

    def test_full_run_makes_956_images_then_resumes_without_remaking(self) -> None:
        shared = {"log": self.log}
        code, _ = self.run_main(modules=fake_modules(shared, wait=False))
        self.assertEqual(code, gp.EXIT_READY)
        status = read_status(self.saida)
        self.assertEqual((status["state"], status["done"], status["total"], status["failed"]),
                         ("done", "956", "956", "0"))
        self.assertEqual(status["stage_count"], "3")
        self.assertEqual(count_pngs(self.saida), 956)
        self.assertEqual((self.saida / "regioes.txt").read_bytes(), gp.REGIONS.read_bytes())
        self.assertEqual(len(self.log.read_text(encoding="utf-8").splitlines()), 956)

        code, _ = self.run_main(modules=fake_modules({"log": self.log}, wait=False))
        self.assertEqual(code, gp.EXIT_READY)
        self.assertEqual(len(self.log.read_text(encoding="utf-8").splitlines()), 956)

    def test_a_work_folder_that_cannot_be_opened_is_fatal_not_failures(self) -> None:
        self.saida.write_bytes(b"a file where the package folder should be")
        code, _ = self.run_main()
        self.assertEqual(code, gp.EXIT_FATAL)

    def test_short_disk_at_start_is_fatal_with_a_message(self) -> None:
        with mock.patch.object(gp, "free_bytes", lambda path: 100 * MB):
            code, output = self.run_main()
        self.assertEqual(code, gp.EXIT_FATAL)
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn("Not enough disk space", status["error"])
        self.assertIn("800 MB", status["error"])

    def test_missing_game_data_is_fatal_with_a_message(self) -> None:
        (self.dados / "DATA.DAT").unlink()
        code, _ = self.run_main()
        self.assertEqual(code, gp.EXIT_FATAL)
        self.assertIn("DATA.DAT", read_status(self.saida)["error"])

    def test_missing_third_party_model_is_fatal_and_names_the_file(self) -> None:
        missing = self.repo / gp.THIRD_PARTY_MODELS[2][0]
        missing.unlink()
        code, _ = self.run_main(modules=fake_modules({"log": self.log}, wait=False))
        self.assertEqual(code, gp.EXIT_FATAL)
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn(str(missing), status["error"])
        self.assertIn("is missing", status["error"])
        self.assertFalse(self.log.exists())  # no image is made

    def test_corrupted_third_party_model_is_fatal_and_names_the_file(self) -> None:
        damaged = self.repo / gp.THIRD_PARTY_MODELS[0][0]
        damaged.write_bytes(b"damaged")
        code, _ = self.run_main(modules=fake_modules({"log": self.log}, wait=False))
        self.assertEqual(code, gp.EXIT_FATAL)
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn(str(damaged), status["error"])
        self.assertIn("is corrupted", status["error"])
        self.assertFalse(self.log.exists())  # no image is made

    def test_no_vulkan_is_fatal_with_a_message(self) -> None:
        def refused(*args, **kwargs):
            def upscale(src, dst):
                raise hu.UpscaleFailed("realesrgan reported a failure: vkAllocateMemory failed -2")
            return upscale

        output = io.StringIO()
        with mock.patch.object(gp.hu, "realesrgan_upscaler", refused), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            code = gp.main(self.argv())
        self.assertEqual(code, gp.EXIT_FATAL)
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn("Vulkan is not available", status["error"])

    def test_a_missing_recipe_module_fails_its_images_and_the_run_finishes(self) -> None:
        modules = fake_modules({"log": self.log}, wait=False)
        modules["receitas_mapas"] = None  # import fails: its images have no owner
        code, _ = self.run_main(modules=modules)
        self.assertEqual(code, gp.EXIT_FAILURES)
        status = read_status(self.saida)
        self.assertEqual((status["state"], status["done"], status["failed"]),
                         ("error", "956", str(EXPECTED_MAPAS_GROUPS)))
        self.assertIn(f"{EXPECTED_MAPAS_GROUPS} of 956 images could not be made:", status["error"])
        self.assertIn("Try again to make only the missing ones", status["error"])

    def test_cancel_waiting_at_start_makes_no_image(self) -> None:
        (self.saida / tb.WORK_FOLDER).mkdir(parents=True)
        (self.saida / tb.WORK_FOLDER / tb.CANCEL_FILE).write_text("", encoding="utf-8")
        code, _ = self.run_main(modules=fake_modules({"log": self.log}, wait=False))
        self.assertEqual(code, gp.EXIT_CANCELLED)
        self.assertEqual(read_status(self.saida)["state"], "cancelled")
        self.assertFalse(self.log.exists())

    def test_gpu_refusing_the_small_tile_ends_the_run_early(self) -> None:
        def refusing(*args, **kwargs):
            def upscale(src, dst):
                raise hu.UpscaleFailed("realesrgan reported a failure: vkAllocateMemory failed -2")
            return upscale

        calls: list[str] = []
        basics = types.ModuleType("receitas_basicas")
        basics.GRUPOS = FAKE_GROUPS["receitas_basicas"]

        def run(items, env):
            calls.append("receitas_basicas")
            env.upscaler("realesrgan-x4plus-anime", hu.RESERVE_PROFILE)(str(self.dados), str(self.saida))

        basics.run = run
        modules = fake_modules({"log": self.log}, wait=False)
        modules["receitas_basicas"] = basics
        with mock.patch.object(hu, "realesrgan_upscaler", refusing):
            code, _ = self.run_main(modules=modules)
        self.assertEqual(code, gp.EXIT_FATAL)
        self.assertEqual(calls, ["receitas_basicas"])  # the other recipes never ran
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn("The GPU could not run the upscaler, even with the small tile", status["error"])
        self.assertFalse(self.log.exists())


class WeightTests(unittest.TestCase):
    """The weights the progress bar counts with: estimates in ms, given by each recipe module."""

    def test_pesos_dos_mapas_ficam_entre_75_e_90_por_cento(self) -> None:
        items = gp.load_manifest(gp.MANIFEST)
        owners = gp.assign_owners(items, gp.order_recipes(gp.load_recipes()))
        weights = {gp.item_key(item): gp.weight_of(item, owners) for item in items}
        dos_mapas = 0
        for item in items:
            recipe = owners.get(gp.item_key(item))
            if recipe is not None and recipe.name == "receitas_mapas":
                dos_mapas += weights[gp.item_key(item)]
        share = dos_mapas / sum(weights.values())
        self.assertGreaterEqual(share, 0.75)
        self.assertLessEqual(share, 0.90)

    def test_os_pesos_somam_o_tempo_estimado_da_geracao(self) -> None:
        # Reference: 671 s, the sum of the weights of the current modules, with receitas_icones
        # (434 x 103 ms = 44.7 s), the 78 images added after the approved 853 and the 17 full screens
        # at the weight of planos (17 x 2.64 s = 44.9 s). It was 626 s without the full screens, 610 s
        # with the 853 images, and 588 s measured on a full generation (2026-12-25), before
        # receitas_icones took the icones and retratos; the 5% band is unchanged. The 8 control variants
        # (receitas_controles, 3.7 s in all, measured) came after that: the sum is 674 s, in the band.
        items = gp.load_manifest(gp.MANIFEST)
        owners = gp.assign_owners(items, gp.order_recipes(gp.load_recipes()))
        total_s = sum(gp.weight_of(item, owners) for item in items) / 1000
        self.assertGreater(total_s, 0.95 * 671)
        self.assertLess(total_s, 1.05 * 671)

    def test_os_icones_pesam_o_que_receitas_icones_declara(self) -> None:
        items = gp.load_manifest(gp.MANIFEST)
        owners = gp.assign_owners(items, gp.order_recipes(gp.load_recipes()))
        icones = [item for item in items
                  if owners.get(gp.item_key(item)) is not None
                  and owners[gp.item_key(item)].name == "receitas_icones"]
        self.assertEqual(len(icones), 434)  # icones 359 + retratos 75
        self.assertEqual({gp.weight_of(item, owners) for item in icones}, {103})

    def test_sem_dono_ou_sem_peso_conta_o_padrao(self) -> None:
        item = {"grupo": "icones", "chave": "k1", "etapa": 1, "tamanho": [32, 32]}
        sem_peso = gp.Recipe("sem_peso", types.SimpleNamespace(), lambda it: True, ())
        com_peso = gp.Recipe("com_peso", types.SimpleNamespace(peso=lambda it: 480), lambda it: True, ())
        self.assertEqual(gp.weight_of(item, {}), gp.DEFAULT_WEIGHT)
        self.assertEqual(gp.weight_of(item, {("icones", "k1"): sem_peso}), gp.DEFAULT_WEIGHT)
        self.assertEqual(gp.weight_of(item, {("icones", "k1"): com_peso}), 480)


class RunProgressTests(unittest.TestCase):
    """Progress inside an unfinished image: counted up to PARTIAL_CAP, never twice, never backwards."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.now = [0.0]
        self.trab = tb.Trabalho(Path(self._tmp.name) / "pacote", 1, free_space=lambda path: GB,
                                clock=lambda: self.now[0])

    def tearDown(self) -> None:
        self._tmp.cleanup()

    @staticmethod
    def item(key: str) -> dict:
        return {"grupo": "icones", "chave": key, "etapa": 1, "tamanho": [16, 16]}

    def test_avanco_parcial_conta_ate_o_teto_e_so_cresce(self) -> None:
        a = self.item("a")
        run = gp.Run(self.trab, {("icones", "a"): 1000})
        run.advance([a], 0.5)
        self.assertEqual(self.trab.units_done, 500)
        run.advance([a], 0.3)  # a report that goes back adds nothing
        self.assertEqual(self.trab.units_done, 500)
        run.advance([a], 0.6)
        self.assertEqual(self.trab.units_done, 600)
        run.advance([a], 1.0)  # capped at PARTIAL_CAP
        self.assertEqual(self.trab.units_done, int(1000 * gp.PARTIAL_CAP))
        run.advance([a], 1.0)  # repeated: nothing more
        self.assertEqual(self.trab.units_done, int(1000 * gp.PARTIAL_CAP))
        self.assertEqual(self.trab.done, 0)  # nothing is finished yet

    def test_assentar_conta_so_o_que_falta(self) -> None:
        a = self.item("a")
        run = gp.Run(self.trab, {("icones", "a"): 1000})
        run.advance([a], 0.7)
        run.settle(a)
        self.assertEqual((self.trab.done, self.trab.units_done, self.trab.units_run), (1, 1000, 1000))
        run.advance([a], 0.9)  # settled: nothing moves any more
        self.assertEqual(self.trab.units_done, 1000)

    def test_imagem_ja_pronta_nao_recebe_avanco(self) -> None:
        a = self.item("a")
        run = gp.Run(self.trab, {("icones", "a"): 1000})
        run.adopt(a)
        run.advance([a], 0.5)
        self.assertEqual((self.trab.units_done, self.trab.units_run), (1000, 0))

    def test_falha_durante_a_parada_nao_conta_como_erro(self) -> None:
        a = self.item("a")
        run = gp.Run(self.trab, {("icones", "a"): 1000})
        self.trab.abort("The GPU could not run the upscaler")
        run.settle(a, "realesrgan stopped")
        self.assertEqual(run.failures, [])
        self.assertEqual(self.trab.failed, 0)

    def test_progresso_do_env_mapeia_a_etapa_de_upscale(self) -> None:
        chamadas: list[tuple[int, float]] = []
        env = rc.Env(game=Path("g"), out=Path("o"), work=Path("w"), upscaler_exe=Path("x.exe"),
                     models=Path("m"),
                     on_advance=lambda items, fraction: chamadas.append((len(items), round(fraction, 6))))
        progresso = env.progress([self.item("a"), self.item("b")])
        progresso("prepare", 1, 2)  # not the upscale stage: no count
        progresso("upscale", 1, 2)
        progresso("upscale", 2, 2)
        progresso("upscale", 0, 0)  # no images: nothing to count
        self.assertEqual(chamadas, [(2, 0.45), (2, 0.9)])


class EnvAbortTests(unittest.TestCase):
    """Env.upscaler ends the run when the GPU cannot take the work at all."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        root = Path(self._tmp.name)
        self.avisos: list[str] = []
        self.env = rc.Env(game=root, out=root / "out", work=root / "work", upscaler_exe=root / "x.exe",
                          models=root / "models", on_abort=self.avisos.append)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    @staticmethod
    def upscaler_that(error: Exception):
        def factory(*args, **kwargs):
            def upscale(src, dst):
                raise error
            return upscale
        return factory

    def test_reserva_recusada_aborta_com_o_motivo(self) -> None:
        recusa = hu.UpscaleFailed("realesrgan reported a failure: vkAllocateMemory failed -2")
        with mock.patch.object(hu, "realesrgan_upscaler", self.upscaler_that(recusa)):
            with self.assertRaises(hu.UpscaleFailed):
                self.env.upscaler("realesrgan-x4plus", hu.RESERVE_PROFILE)("src", "dst")
        self.assertEqual(len(self.avisos), 1)
        self.assertIn("even with the small tile", self.avisos[0])
        self.assertIn("vkAllocateMemory failed -2", self.avisos[0])
        self.assertIn("Close other programs", self.avisos[0])

    def test_principal_recusada_nao_aborta(self) -> None:
        recusa = hu.UpscaleFailed("realesrgan reported a failure: vkAllocateMemory failed -2")
        with mock.patch.object(hu, "realesrgan_upscaler", self.upscaler_that(recusa)):
            with self.assertRaises(hu.UpscaleFailed):
                self.env.upscaler("realesrgan-x4plus", hu.MAIN_PROFILE)("src", "dst")
        self.assertEqual(self.avisos, [])

    def test_falha_ao_iniciar_aborta_e_relanca(self) -> None:
        erro = OSError("not a valid Win32 application")
        with mock.patch.object(hu, "realesrgan_upscaler", self.upscaler_that(erro)):
            with self.assertRaises(OSError):
                self.env.upscaler("realesrgan-x4plus", hu.MAIN_PROFILE)("src", "dst")
        self.assertEqual(len(self.avisos), 1)
        self.assertIn("could not be started", self.avisos[0])


class SpaceAndModelTests(unittest.TestCase):
    """The space a new run needs, less what is made; the models the run must find."""

    def test_espaco_desconta_o_que_ja_foi_gerado(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp)
            items = gp.load_manifest(gp.MANIFEST)
            pronta = items[0]
            saida = root / "pacote"
            (saida / pronta["grupo"]).mkdir(parents=True)
            (saida / pronta["grupo"] / (pronta["chave"] + ".png")).write_bytes(b"x" * 1000)
            cache = root / "cache"
            (cache / "janelas").mkdir(parents=True)
            (cache / "janelas" / "a.png").write_bytes(b"y" * 500)
            self.assertEqual(gp.generated_bytes(saida, items, cache), 1500)
            self.assertEqual(gp.space_needed(saida, items, cache), 800 * MB - 1500)

    def test_pacote_novo_pede_800_mb(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp)
            needed = gp.space_needed(root / "pacote", gp.load_manifest(gp.MANIFEST), root / "cache")
            self.assertEqual(needed, 800 * MB)

    def test_pacote_quase_pronto_pede_o_minimo(self) -> None:
        with mock.patch.object(gp, "generated_bytes", return_value=900 * MB):
            self.assertEqual(gp.space_needed(Path("saida"), [], Path("cache")), 128 * MB)

    def test_modelo_ausente_e_fatal(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp)
            dados = root / "dados"
            dados.mkdir()
            for name in ("DATA.DAT", "DATA.HD6"):
                (dados / name).write_bytes(b"")
            upscaler = root / "realesrgan-ncnn-vulkan.exe"
            upscaler.write_bytes(b"")
            models = root / "models"
            make_models(models)
            gp.check_inputs(dados, upscaler, models)  # complete: no error
            (models / "realesrgan-x4plus-anime.bin").unlink()
            with self.assertRaises(gp.Fatal) as caught:
                gp.check_inputs(dados, upscaler, models)
            self.assertIn("realesrgan-x4plus-anime.bin", str(caught.exception))


class ThirdPartyModelTests(unittest.TestCase):
    def test_os_modelos_do_thirdparty_conferem_com_o_sha256_registrado(self) -> None:
        gp.check_third_party_models(gp.REPO)  # the shipped files: no Fatal


class ProcessTests(unittest.TestCase):
    """The real command line, and the driver, as separate processes."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        root = Path(self._tmp.name)
        self.dados = root / "Extracted_Usa"
        self.dados.mkdir()
        for name in ("DATA.DAT", "DATA.HD6"):
            (self.dados / name).write_bytes(b"")
        self.upscaler = root / "realesrgan-ncnn-vulkan.exe"
        self.upscaler.write_bytes(b"")
        self.models = root / "models"
        make_models(self.models)
        self.saida = root / "pacote"
        self.root = root

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def args(self, run_id: int = 7) -> list[str]:
        return ["--dados", str(self.dados), "--saida", str(self.saida), "--upscaler", str(self.upscaler),
                "--modelos", str(self.models), "--id", str(run_id)]

    def driver(self, flags: str = "", die_after: int = 0, log: Path | None = None):
        """Starts the driver process. Returns (process, the file its output goes to)."""
        env = dict(os.environ, FAKE_FLAGS=flags, FAKE_DIE_AFTER=str(die_after))
        if log is not None:
            env["FAKE_LOG"] = str(log)
        output = open(self.root / f"run_{time.monotonic_ns()}.log", "w", encoding="utf-8")
        command = [sys.executable, "-I", "-B", "-X", "utf8", str(Path(__file__).resolve()), "--driver",
                   *self.args()]
        process = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=output,
                                   stderr=subprocess.STDOUT)
        return process, output

    def test_second_command_line_exits_3_and_leaves_the_status_alone(self) -> None:
        folder = self.saida / tb.WORK_FOLDER
        folder.mkdir(parents=True)
        status = folder / tb.STATUS_FILE
        status.write_text("version=1\nid=1\nstate=running\n", encoding="utf-8")
        holder = tb.FolderLock(folder / tb.LOCK_FILE)
        self.assertTrue(holder.acquire())
        try:
            result = subprocess.run(
                [sys.executable, "-I", "-B", "-X", "utf8", str(HERE / "gerar_pacote.py"), *self.args(2)],
                env=dict(os.environ), stdin=subprocess.DEVNULL, capture_output=True, timeout=120)
        finally:
            holder.release()
        self.assertEqual(result.returncode, gp.EXIT_BUSY)
        self.assertEqual(status.read_text(encoding="utf-8"), "version=1\nid=1\nstate=running\n")

    def test_hard_kill_then_restart_does_not_make_finished_images_again(self) -> None:
        first_log = self.root / "first.log"
        second_log = self.root / "second.log"
        killed, output = self.driver(die_after=300, log=first_log)
        try:
            self.assertEqual(killed.wait(timeout=300), 9)
        finally:
            output.close()
        self.assertEqual(len(first_log.read_text(encoding="utf-8").splitlines()), 300)
        lock = tb.FolderLock(self.saida / tb.WORK_FOLDER / tb.LOCK_FILE)
        self.assertTrue(lock.acquire(), "the killed run must not keep the lock")
        lock.release()

        restart, output = self.driver(log=second_log)
        try:
            self.assertEqual(restart.wait(timeout=300), gp.EXIT_READY)
        finally:
            output.close()
        self.assertEqual(len(second_log.read_text(encoding="utf-8").splitlines()), 956 - 300)
        self.assertEqual(count_pngs(self.saida), 956)
        status = read_status(self.saida)
        self.assertEqual((status["state"], status["done"], status["total"]), ("done", "956", "956"))

    def test_cancel_is_answered_within_three_seconds(self) -> None:
        process, output = self.driver(flags="wait")
        try:
            status_path = self.saida / tb.WORK_FOLDER / tb.STATUS_FILE
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                if status_path.exists() and "state=running" in status_path.read_text(encoding="utf-8"):
                    break
                time.sleep(0.1)
            else:
                self.fail("the run never reached running")
            requested = time.monotonic()
            (self.saida / tb.WORK_FOLDER / tb.CANCEL_FILE).write_text("", encoding="utf-8")
            code = process.wait(timeout=30)
            answered = time.monotonic() - requested
        finally:
            output.close()
        self.assertEqual(code, gp.EXIT_CANCELLED)
        self.assertLessEqual(answered, 3.0)
        self.assertEqual(read_status(self.saida)["state"], "cancelled")

    def test_disk_that_fills_during_the_run_stops_it_with_a_message(self) -> None:
        process, output = self.driver(flags="wait,disk_later")
        try:
            code = process.wait(timeout=60)
        finally:
            output.close()
        self.assertEqual(code, gp.EXIT_FATAL)
        status = read_status(self.saida)
        self.assertEqual(status["state"], "error")
        self.assertIn("Disk full", status["error"])


if __name__ == "__main__":
    if sys.argv[1:2] == ["--driver"]:
        sys.exit(driver_main(sys.argv[2:]))
    unittest.main()
