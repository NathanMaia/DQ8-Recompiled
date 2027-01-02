"""Builds the HD texture package on this machine, from the extracted game.

    python -I -X utf8 gerar_pacote.py --dados <Extracted_Usa> --saida <pacote>
        --upscaler <exe> --modelos <pasta> --id <n>

The package is the images listed in pacote.json, in three stages (Icons, Text and panels, Maps),
plus regioes.txt. The recipe modules (receitas_*.py) make the images; this module runs them in
order, counts them, and reports through <pacote>\\_trabalho\\status.txt (see trabalho.py).

Exit codes: 0 ready; 1 finished with failed images; 2 fatal error (its message is in status.txt);
3 another run already works on this package (nothing was touched); 4 cancelled by the client.

An image that is already complete is never made again: the recipes skip it.
"""

from __future__ import annotations

import argparse
import contextlib
import errno
import hashlib
import importlib
import json
import os
import shutil
import sys
import traceback
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True  # no __pycache__ inside the source tree
sys.path.insert(0, str(HERE))  # -I leaves the script's own folder off sys.path

try:
    from PIL import Image

    import hdtex_upscale as hu
    import receitas_comum
    import trabalho
except ImportError as error:  # no work folder yet, so no status to write
    print(f"error: the generator's modules do not load: {error}", file=sys.stderr, flush=True)
    raise SystemExit(2)

MANIFEST = HERE / "pacote.json"
REGIONS = HERE / "regioes.txt"
REPO = HERE.parents[1]  # the repository root: the folder that holds tools/ and thirdparty/
# The order recipes run in when they do not say otherwise. The sheets (folhas) are cut after the
# old panels (janelas) and after the icons and portraits (icones), which they paste. The control
# variants (receitas_controles) are composed over the finished maps, so they run right after
# receitas_mapas, in the same stage.
RECIPE_MODULES = (
    "receitas_basicas", "receitas_janelas", "receitas_mapas", "receitas_controles", "receitas_icones",
    "receitas_folhas",
)
# pacote.json's "etapa" values, in run order.
STAGE_NAMES = {1: "Icons", 2: "Text and panels", 3: "Maps"}
MB = 1024 * 1024
# Free space the run needs at its start: PACKAGE_SPACE less what is already made, and never less
# than MIN_FREE_START (see space_needed).
MIN_FREE_START = 128 * MB
PACKAGE_SPACE = 800 * MB
# Caches of receitas_janelas and receitas_folhas under the work folder: kept, so they count as made.
CACHE_SUBFOLDERS = ("janelas", "folhas")
# The models the recipes use. The run stops before any image when one of them is missing.
REQUIRED_MODELS = ("realesrgan-x4plus", "realesrgan-x4plus-anime")
# The models of thirdparty/ that receitas_icones uses, relative to REPO, with the SHA-256 each file
# must have. The fsmangav2 ones are in its README; the anime4k ones are not in its README: they are
# what converter_anime4k.py gives from the shader, whose SHA-256 is in that README (the converter is
# deterministic, and its output matched these files byte for byte). The run stops before any image
# when one is missing or differs.
THIRD_PARTY_MODELS = (
    ("thirdparty/fsmangav2/models/4x-FSMangaV2.param",
     "35330ececcea33b6c397a72548e788d5d53becee4734c50b7fada36e89f10a86"),
    ("thirdparty/fsmangav2/models/4x-FSMangaV2.bin",
     "7bbea58e471c93ff0ed853bf6862ec960ba8d7d3b76dd6a272678912a5dd049b"),
    ("thirdparty/anime4k/models/anime4k-x2-vl.param",
     "8f541ebc58a2193afdbfdaf851e536fe170eaedba4bf8dd7eda3be814462d36c"),
    ("thirdparty/anime4k/models/anime4k-x2-vl.bin",
     "e23821e77b1a0bd90e75dd23be9440b582fc18f41eac70d68568e266dd321bea"),
)
HASH_BLOCK = 1024 * 1024
# Work of an image whose recipe gives no weight (see weight_of). Weights are estimates in ms.
DEFAULT_WEIGHT = 100
# An unfinished image counts at most this share of its work until it is settled (see Run.advance).
PARTIAL_CAP = 0.95
PROBE_MODEL = hu.DEFAULT_MODEL
# Declarations a recipe module may use for the images it makes; see declaration_of().
DECLARATION_FUNCTIONS = ("atende", "serve", "pertence")
DECLARATION_NAMES = ("ITENS", "ATENDE", "ITEMS")

EXIT_READY = 0
EXIT_FAILURES = 1
EXIT_FATAL = 2
EXIT_BUSY = 3
EXIT_CANCELLED = 4


class Fatal(Exception):
    """A fatal error: the run ends with exit code 2 and this message in status.txt."""


@dataclass
class Recipe:
    name: str
    module: object
    declares: Callable[[dict], bool] | None  # None: the module says what it makes nowhere
    after: tuple[str, ...]                   # modules that must run before this one


def warn(message: str) -> None:
    print(f"warning: {message}", flush=True)


def item_key(item: dict) -> tuple[str, str]:
    return item["grupo"], item["chave"]


def weight_of(item: dict, owners: dict[tuple[str, str], Recipe]) -> int:
    """Estimated work of an item in ms: the weight its recipe module gives it, peso(item).

    An item with no owner, or a module that gives no weight, counts DEFAULT_WEIGHT.
    """
    recipe = owners.get(item_key(item))
    weigh = getattr(recipe.module, "peso", None) if recipe is not None else None
    if not callable(weigh):
        return DEFAULT_WEIGHT
    return int(weigh(item))


def anchor(path: Path) -> str:
    return Path(os.path.abspath(path)).anchor or str(path)


def free_bytes(path: Path) -> int:
    """Free bytes on the volume of path. path may not exist yet: its nearest parent is asked."""
    where = Path(os.path.abspath(path))
    while not where.exists() and where.parent != where:
        where = where.parent
    return shutil.disk_usage(where).free


def is_disk_full(error: OSError) -> bool:
    return error.errno == errno.ENOSPC or getattr(error, "winerror", None) == 112


def tree_bytes(folder: Path) -> int:
    total = 0
    for root, _dirs, files in os.walk(folder):
        for name in files:
            with contextlib.suppress(OSError):
                total += os.path.getsize(os.path.join(root, name))
    return total


def generated_bytes(saida: Path, items: list[dict], cache: Path) -> int:
    """Bytes already made: the images of the manifest on disk, and the window and sheet caches.

    The run does not need that space again, so it is taken off the space the package needs.
    """
    total = 0
    for item in items:
        with contextlib.suppress(OSError):
            total += (saida / item["grupo"] / (item["chave"] + ".png")).stat().st_size
    for name in CACHE_SUBFOLDERS:
        total += tree_bytes(cache / name)
    return total


def space_needed(saida: Path, items: list[dict], cache: Path) -> int:
    """Free bytes the run needs at its start: PACKAGE_SPACE less what is made, at least MIN_FREE_START."""
    return max(MIN_FREE_START, PACKAGE_SPACE - generated_bytes(saida, items, cache))


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Build the HD texture package from the extracted game.")
    parser.add_argument("--dados", required=True, help="extracted game folder, with DATA.DAT and DATA.HD6")
    parser.add_argument("--saida", required=True, help="package folder")
    parser.add_argument("--upscaler", required=True, help="realesrgan-ncnn-vulkan executable")
    parser.add_argument("--modelos", required=True, help="models folder of the upscaler")
    parser.add_argument("--id", required=True, type=int, help="id of this run, chosen by the client")
    return parser.parse_args(argv)


def load_manifest(path: Path) -> list[dict]:
    """The images of pacote.json. Each has grupo, chave, etapa and tamanho; keys are unique."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise Fatal(f"The package list {path.name} cannot be read: {error}") from None
    items = data.get("imagens") if isinstance(data, dict) else None
    if not isinstance(items, list) or not items:
        raise Fatal(f"The package list {path.name} has no images.")
    if data.get("total", len(items)) != len(items):
        raise Fatal(f"The package list {path.name} has {len(items)} images but says {data.get('total')}.")
    seen: set[tuple[str, str]] = set()
    for item in items:
        try:
            key = item_key(item)
            valid = (isinstance(key[0], str) and isinstance(key[1], str)
                     and item["etapa"] in STAGE_NAMES and len(item["tamanho"]) == 2)
        except (KeyError, TypeError):
            valid = False
        if not valid:
            raise Fatal(f"The package list {path.name} has an entry without grupo, chave, etapa or tamanho.")
        if key in seen:
            raise Fatal(f"The package list {path.name} repeats the image {key[0]}/{key[1]}.")
        seen.add(key)
    return items


def check_inputs(dados: Path, upscaler: Path, models: Path) -> None:
    if not dados.is_dir():
        raise Fatal(f"The game data folder is missing: {dados}")
    for name in ("DATA.DAT", "DATA.HD6"):
        if not (dados / name).is_file():
            raise Fatal(f"The game data is missing {name}: {dados} must hold the extracted game "
                        "(DATA.DAT and DATA.HD6).")
    if not upscaler.is_file():
        raise Fatal(f"The upscaler is missing: {upscaler}")
    if not models.is_dir():
        raise Fatal(f"The upscaler's models folder is missing: {models}")
    for name in REQUIRED_MODELS:
        for extension in (".param", ".bin"):
            if not (models / (name + extension)).is_file():
                raise Fatal(f"The upscaler's model {name}{extension} is missing from {models}. "
                            "The package needs both models; reinstall the upscaler files.")


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(HASH_BLOCK), b""):
            digest.update(block)
    return digest.hexdigest()


def check_third_party_models(root: Path) -> None:
    """Each model of THIRD_PARTY_MODELS must be under root with its SHA-256; else Fatal names its path."""
    for relative, expected in THIRD_PARTY_MODELS:
        path = root / relative
        if not path.is_file():
            raise Fatal(f"The model file {path} is missing. The package needs it: restore it from the "
                        "repository (thirdparty/).")
        if sha256_of(path) != expected:
            raise Fatal(f"The model file {path} is corrupted: its SHA-256 is not the one of the "
                        "repository. Restore it from the repository (thirdparty/).")


def probe_upscaler(exe: Path, models: Path, work: Path, cancel) -> None:
    """Runs the upscaler once on a 4x4 image. It must start on the GPU and write its output."""
    folder = work / "probe"
    shutil.rmtree(folder, ignore_errors=True)
    source, target = folder / "in", folder / "out"
    source.mkdir(parents=True)
    target.mkdir()
    Image.new("RGBA", (4, 4), (128, 96, 64, 255)).save(source / "probe.png")
    upscaler = hu.realesrgan_upscaler(str(exe), PROBE_MODEL, str(models), cancel=cancel)
    try:
        upscaler(str(source), str(target))
    except hu.UpscaleFailed as error:
        raise Fatal(f"Vulkan is not available: the upscaler could not run on the GPU. {error} "
                    "The package needs a GPU with Vulkan drivers.") from None
    if not (target / "probe.png").is_file():
        raise Fatal("Vulkan is not available: the upscaler wrote nothing for a 4x4 test image.")
    shutil.rmtree(folder, ignore_errors=True)


def _pairs_and_keys(entries) -> tuple[set, set]:
    pairs: set[tuple[str, str]] = set()
    keys: set[str] = set()
    for entry in entries:
        if isinstance(entry, dict):
            if "grupo" in entry and "chave" in entry:
                pairs.add((entry["grupo"], entry["chave"]))
            elif "chave" in entry:
                keys.add(entry["chave"])
        elif isinstance(entry, (tuple, list)) and len(entry) == 2:
            pairs.add((entry[0], entry[1]))
        elif isinstance(entry, str):
            keys.add(entry)
    return pairs, keys


def declaration_of(module: object) -> Callable[[dict], bool] | None:
    """Which images a recipe module makes, read the first way the module declares them:
    a function atende, serve or pertence(item) -> bool; a collection ITENS, ATENDE or ITEMS of images
    (dicts with grupo and chave, (grupo, chave) pairs, or bare chaves); or GRUPOS, the groups it
    makes whole. None when the module declares nothing.
    """
    for name in DECLARATION_FUNCTIONS:
        function = getattr(module, name, None)
        if callable(function):
            return lambda item, function=function: bool(function(item))
    for name in DECLARATION_NAMES:
        entries = getattr(module, name, None)
        if entries is not None:
            pairs, keys = _pairs_and_keys(entries)
            return lambda item, pairs=pairs, keys=keys: item_key(item) in pairs or item["chave"] in keys
    groups = getattr(module, "GRUPOS", None)
    if groups is not None:
        names = frozenset(groups)
        return lambda item: item["grupo"] in names
    return None


def load_recipes() -> list[Recipe]:
    """Imports the recipe modules that exist. One that does not load is reported and left out."""
    recipes = []
    for name in RECIPE_MODULES:
        try:
            module = importlib.import_module(name)
        except Exception as error:  # a missing or broken module must not stop the others
            warn(f"recipe module {name} is not usable ({type(error).__name__}: {error}); "
                 "its images will fail")
            continue
        declares = declaration_of(module)
        if declares is None:
            warn(f"recipe module {name} declares no images")
        after = tuple(getattr(module, "DEPENDE", ()) or ())
        recipes.append(Recipe(name, module, declares, after))
    return recipes


def order_recipes(recipes: list[Recipe]) -> list[Recipe]:
    """Run order: the default order, but a module runs after the modules it DEPENDE on."""
    rank = {name: index for index, name in enumerate(RECIPE_MODULES)}
    pending = sorted(recipes, key=lambda recipe: rank.get(recipe.name, len(rank)))
    names = {recipe.name for recipe in recipes}
    ordered: list[Recipe] = []
    while pending:
        placed = {recipe.name for recipe in ordered}
        ready = [recipe for recipe in pending
                 if all(dep in placed or dep not in names for dep in recipe.after)]
        if not ready:
            warn("recipe modules depend on each other in a loop; they run in their default order")
            ordered.extend(pending)
            break
        chosen = ready[0]
        ordered.append(chosen)
        pending = [recipe for recipe in pending if recipe is not chosen]
    return ordered


def assign_owners(items: list[dict], recipes: list[Recipe]) -> dict[tuple[str, str], Recipe]:
    """The recipe that makes each image. An image declared by two modules goes to the first."""
    owners: dict[tuple[str, str], Recipe] = {}
    shared = 0
    for recipe in recipes:
        if recipe.declares is None:
            continue
        try:
            for item in items:
                if recipe.declares(item):
                    if item_key(item) in owners:
                        shared += 1
                    else:
                        owners[item_key(item)] = recipe
        except Exception as error:
            warn(f"recipe module {recipe.name} failed while declaring its images: {error}")
    if shared:
        warn(f"{shared} images are declared by more than one recipe module; the first one makes them")
    return owners


class Run:
    """The images of one run: which are settled, which failed, what the counts already hold, and how
    far the unfinished ones are."""

    def __init__(self, trab: trabalho.Trabalho, weights: dict[tuple[str, str], int]) -> None:
        self.trab = trab
        self.weights = weights                         # estimated work of each image, in ms
        self.pre_done: set[tuple[str, str]] = set()    # complete on disk before this run
        self.reported: set[tuple[str, str]] = set()    # emitted or failed by a recipe
        self.counted: set[tuple[str, str]] = set()     # already in the progress counts
        self.partial: dict[tuple[str, str], int] = {}  # work of unfinished images already counted
        self.failures: list[str] = []

    def adopt(self, item: dict) -> None:
        """An image that was complete before this run: counted, not made."""
        key = item_key(item)
        self.pre_done.add(key)
        self.counted.add(key)
        self.trab.count(self.weights[key], fresh=False)

    def advance(self, items: list[dict], fraction: float) -> None:
        """The unfinished items are this far made (0..1). Their work counts up to PARTIAL_CAP now and
        the rest when each one settles. The count only grows, so a repeated report adds nothing."""
        share = min(max(fraction, 0.0), PARTIAL_CAP)
        for item in items:
            key = item_key(item)
            if key in self.counted:
                continue
            target = int(self.weights[key] * share)
            before = self.partial.get(key, 0)
            if target > before:
                self.partial[key] = target
                self.trab.advance(target - before)

    def settle(self, item: dict, failure: str | None = None) -> None:
        """A recipe's answer for an image: made or skipped (failure None), or failed with a reason."""
        key = item_key(item)
        if key in self.reported:
            return
        self.reported.add(key)
        if key not in self.counted:
            self.counted.add(key)
            self.trab.count(self.weights[key] - self.partial.pop(key, 0))
        if failure is not None:
            self.trab.check_disk()
            if self.trab.reason():
                return  # the run is stopping: this failure follows from that, it is not a bad image
            self.failures.append(f"{key[0]}/{key[1]}: {failure}")
            self.trab.count_failure()
            print(f"error: {key[0]}/{key[1]}: {failure}", flush=True)


def _run_recipe(recipe: Recipe, mine: list[dict], env: receitas_comum.Env, run: Run) -> None:
    """Runs one module on its images. A module that breaks costs its images, not the run."""
    trouble = None
    try:
        recipe.module.run(mine, env)
    except hu.Cancelled:
        raise
    except OSError as error:
        if is_disk_full(error):
            raise Fatal(f"Disk full while the images were written: {error}. Free some space and start "
                        "again; the images already written are kept.") from error
        trouble = f"{recipe.name} stopped: {error}"
        traceback.print_exc()
    except Exception as error:
        trouble = f"{recipe.name} stopped: {type(error).__name__}: {error}"
        traceback.print_exc()
    for item in mine:
        key = item_key(item)
        if key in run.reported:
            continue
        if key in run.pre_done:
            run.settle(item)
        else:
            run.settle(item, trouble or f"{recipe.name} did not make this image")


def _generate(args: argparse.Namespace, saida: Path, trab: trabalho.Trabalho) -> tuple[int, str]:
    """Makes the package. Returns the exit code and, when images failed, the message for status.txt."""
    dados = Path(os.path.abspath(args.dados))
    upscaler = Path(os.path.abspath(args.upscaler))
    models = Path(os.path.abspath(args.modelos))
    items = load_manifest(MANIFEST)
    recipes = order_recipes(load_recipes())
    owners = assign_owners(items, recipes)
    weights = {item_key(item): weight_of(item, owners) for item in items}
    trab.begin(total=len(items), total_units=sum(weights.values()),
               stage_count=len(STAGE_NAMES), disk_path=saida)
    if trab.cancel.is_set():  # a cancel request was already waiting
        raise hu.Cancelled()
    check_inputs(dados, upscaler, models)
    check_third_party_models(REPO)
    cache = trab.folder / trabalho.CACHE_DIR
    needed = space_needed(saida, items, cache)
    free = free_bytes(saida)
    if free < needed:
        raise Fatal(f"Not enough disk space on {anchor(saida)}: {free // MB} MB free; "
                    f"at least {needed // MB} MB are needed.")
    hu.copy_regions(str(REGIONS), str(saida))
    probe_upscaler(upscaler, models, cache, trab.cancel)

    run = Run(trab, weights)
    env = receitas_comum.Env(
        game=dados, out=saida, work=cache, upscaler_exe=upscaler, models=models,
        emit=run.settle,
        fail=lambda item, message: run.settle(item, message),
        on_advance=run.advance,
        on_abort=trab.abort,
        cancel=trab.cancel,
    )
    for item in items:
        if env.done(item):
            run.adopt(item)

    trab.set_running()
    for stage, name in STAGE_NAMES.items():
        stage_items = [item for item in items if item["etapa"] == stage]
        trab.set_stage(name, stage)
        print(f"stage {stage} of {len(STAGE_NAMES)}: {name}, {len(stage_items)} images", flush=True)
        for recipe in recipes:
            mine = [item for item in stage_items
                    if owners.get(item_key(item)) is recipe and item_key(item) not in run.reported]
            if mine:
                _run_recipe(recipe, mine, env, run)
            if trab.reason():  # an abort or a full disk: the rest cannot be made
                raise hu.Cancelled()
        for item in stage_items:
            key = item_key(item)
            if key in run.reported:
                continue
            if key in run.pre_done:
                run.settle(item)
            else:
                run.settle(item, "no recipe module makes this image")
    print(f"finished: {trab.done} images counted, {len(run.failures)} failed", flush=True)
    if run.failures:
        return EXIT_FAILURES, (f"{len(run.failures)} of {len(items)} images could not be made: "
                               f"{run.failures[0]}. See gerador.log. Try again to make only the missing ones.")
    return EXIT_READY, ""


def _fatal(trab: trabalho.Trabalho, message: str) -> int:
    print(f"error: {message}", file=sys.stderr, flush=True)
    trab.finish("error", message)
    return EXIT_FATAL


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    saida = Path(os.path.abspath(args.saida))
    trab = trabalho.Trabalho(saida, args.id, free_space=free_bytes)
    try:
        owned = trab.acquire()
    except OSError as error:  # no work folder, so no status can be written either
        print(f"error: the work folder of {saida} cannot be opened: {error}", file=sys.stderr, flush=True)
        return EXIT_FATAL
    if not owned:
        # Another run owns this package. Its status is not touched.
        print(f"error: another run already works on {saida}; this run stopped and changed nothing.",
              file=sys.stderr, flush=True)
        return EXIT_BUSY
    try:
        code, message = _generate(args, saida, trab)
    except hu.Cancelled:
        if trab.reason():
            return _fatal(trab, trab.reason())
        print("cancelled", flush=True)
        trab.finish("cancelled")
        return EXIT_CANCELLED
    except Fatal as error:
        return _fatal(trab, str(error))
    except OSError as error:
        if is_disk_full(error):
            return _fatal(trab, f"Disk full: {error}. Free some space and start again; "
                                "the images already written are kept.")
        return _fatal(trab, f"{type(error).__name__}: {error}")
    except Exception as error:
        traceback.print_exc()
        return _fatal(trab, f"Unexpected error: {type(error).__name__}: {error}. See gerador.log.")
    trab.finish("error" if code == EXIT_FAILURES else "done", message)
    return code


if __name__ == "__main__":
    sys.exit(main())
