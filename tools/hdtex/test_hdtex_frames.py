"""Tests for hdtex_frames. Synthetic captures and an injected bicubic upscaler only;
no game data and no realesrgan-ncnn-vulkan are needed."""

from __future__ import annotations

import os
import sys
import tempfile
import threading
import unittest
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import hdtex_frames as hf  # noqa: E402
import hdtex_upscale as hu  # noqa: E402

SEAM_TOLERANCE = 16  # levels, on top of the original step at a cell boundary


def bicubic_upscaler(src: str, dst: str) -> None:
    """Fake upscaler: plain bicubic FACTOR x, one call per folder."""
    for name in sorted(os.listdir(src)):
        with Image.open(os.path.join(src, name)) as im:
            rgb = im.convert("RGB")
        big = rgb.resize((rgb.width * 4, rgb.height * 4), Image.Resampling.BICUBIC)
        big.save(os.path.join(dst, name), format="PNG")


def solid(w: int, h: int, value: int) -> Image.Image:
    return Image.new("RGBA", (w, h), (value, value, value, 255))


def scratch_tmp(prefix: str) -> tempfile.TemporaryDirectory:
    """A temporary folder under HDTEX_TEST_TMP when that variable is set, else the system temp."""
    return tempfile.TemporaryDirectory(prefix=prefix, dir=os.environ.get("HDTEX_TEST_TMP") or None)


def cells_in(folder: str) -> list[str]:
    """Names in folder, sorted; [] when the folder does not exist."""
    return sorted(os.listdir(folder)) if os.path.isdir(folder) else []


def recording(calls: list[int]) -> hu.Upscaler:
    """Bicubic fake that records how many inputs each batch had (a batch with none is not called)."""
    def upscale(src: str, dst: str) -> None:
        calls.append(len(os.listdir(src)))
        bicubic_upscaler(src, dst)
    return upscale


def make_capture(root: str, textures: dict[str, tuple[Image.Image, str]],
                 draws: list[tuple[str, int, int, int, int, int, int, int, int]]) -> str:
    """A capture folder: tex/<id>.png, textures.tsv and draws.tsv, in the layout of the game."""
    folder = os.path.join(root, "captura")
    os.makedirs(os.path.join(folder, "tex"), exist_ok=True)
    rows = ["id\tw\th\ttpsm\tpng"]
    for tex_id, (image, psm) in textures.items():
        path = os.path.join(folder, "tex", tex_id + ".png")
        image.save(path, format="PNG")
        rows.append(f"{tex_id}\t{image.width}\t{image.height}\t{psm}\t{path}")
    with open(os.path.join(folder, "textures.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(rows) + "\n")
    lines = ["prim\ttex_id\tu0\tv0\tu1\tv1\tsx0\tsy0\tsx1\tsy1"]
    for tex_id, u0, v0, u1, v1, sx0, sy0, sx1, sy1 in draws:
        lines.append(f"sprite\t{tex_id}\t{u0}\t{v0}\t{u1}\t{v1}\t{sx0}\t{sy0}\t{sx1}\t{sy1}")
    with open(os.path.join(folder, "draws.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    return folder


def make_regions(root: str, text: str) -> str:
    path = os.path.join(root, "regioes.txt")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return path


def write_regions(root: str, name: str, text: str) -> str:
    """regioes.txt in the sub-folder `name` of root, so one test can hold several of them."""
    os.makedirs(os.path.join(root, name), exist_ok=True)
    return make_regions(os.path.join(root, name), text)


class CellRuleTests(unittest.TestCase):
    def test_whole_cell_and_parcial_part(self) -> None:
        regions = [hu.Region("g", 64, 64, 0, 0, 64, 64, 32, 32, "nearest", True),
                   hu.Region("h", 64, 64, 0, 0, 64, 64, 32, 32, "nearest", False)]
        whole = hf.cells_of((0, 0, 32, 32), 64, 64, True, regions)
        self.assertEqual({(r.group, c) for r, c in whole}, {("g", (0, 0, 32, 32)), ("h", (0, 0, 32, 32))})
        part = hf.cells_of((0, 0, 31, 32), 64, 64, True, regions)
        self.assertEqual([(r.group, c) for r, c in part], [("g", (0, 0, 32, 32))])
        self.assertEqual(hf.cells_of((0, 0, 31, 32), 64, 64, False, regions), [])
        self.assertEqual(hf.cells_of((0, 0, 31, 32), 128, 64, True, regions), [])


class ContextTests(unittest.TestCase):
    def test_clamp_pad_repeats_the_edge_texels(self) -> None:
        cell = Image.new("RGBA", (2, 2))
        cell.putdata([(1, 1, 1, 255), (2, 2, 2, 255), (3, 3, 3, 255), (4, 4, 4, 255)])
        out = hf.clamp_pad(cell, 1, 1)
        self.assertEqual(out.size, (4, 4))
        self.assertEqual(out.getpixel((0, 1))[0], 1)
        self.assertEqual(out.getpixel((3, 2))[0], 4)
        self.assertEqual(out.getpixel((0, 0))[0], 1)

    def test_periodic_pad_wraps_around_the_tile(self) -> None:
        cell = Image.new("RGBA", (4, 4))
        cell.putdata([(x * 10, 0, 0, 255) for _ in range(4) for x in range(4)])
        out = hf.periodic_pad(cell, 2, 2)
        self.assertEqual(out.size, (8, 8))
        self.assertEqual(out.getpixel((0, 3))[0], 20)  # x = -2 wraps to 2
        self.assertEqual(out.getpixel((7, 3))[0], 10)  # x = 5 wraps to 1
        self.assertEqual(out.getpixel((2, 3))[0], 0)

    def test_mosaic_context_holds_the_drawn_neighbours(self) -> None:
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (64, 64))
            for y in range(64):
                for x in range(64):
                    tex.putpixel((x, y), (10 if x < 32 and y < 32 else 60 if y < 32 else 120 if x < 32 else 200,
                                          0, 0, 255))
            folder = make_capture(root, {"t": (tex, "T8")}, [
                ("t", 0, 0, 32, 32, 0, 0, 32, 32),
                ("t", 32, 0, 64, 32, 32, 0, 64, 32),
                ("t", 0, 32, 32, 64, 0, 32, 32, 64),
                ("t", 32, 32, 64, 64, 32, 32, 64, 64),
            ])
            regions = make_regions(root, "version 1\npaineis 64 64 0 0 64 64 32 32 nearest\n")
            cap = hf.load_capture(folder, lambda m: self.fail(m))
            parsed = [r for lst in hu.parse_regions(regions).values() for r in lst]
            frames = hf.collect_frames([cap], parsed, frozenset({"paineis"}), lambda m: self.fail(m))
            self.assertEqual(len(frames), 4)
            a_key = hf.cell_key(tex.crop((0, 0, 32, 32)))
            frame = next(f for f in frames if f.key == a_key)
            self.assertEqual((frame.w, frame.h, frame.mx, frame.my), (32, 32, 32, 32))
            self.assertEqual(frame.image.size, (96, 96))
            self.assertEqual(frame.image.getpixel((37, 37))[0], 10)   # the cell itself
            self.assertEqual(frame.image.getpixel((69, 37))[0], 60)   # right neighbour
            self.assertEqual(frame.image.getpixel((37, 69))[0], 120)  # lower neighbour
            self.assertEqual(frame.image.getpixel((69, 69))[0], 200)  # diagonal neighbour
            self.assertEqual(frame.image.getpixel((5, 40))[0], 10)    # no neighbour: edge repeats

    def test_repeated_background_margin_is_periodic(self) -> None:
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (32, 32))
            tex.putdata([(x * 8, 0, 0, 255) for _ in range(32) for x in range(32)])
            folder = make_capture(root, {"bg": (tex, "T8")}, [
                ("bg", 0, 0, 32, 32, 0, 0, 32, 32),
                ("bg", 0, 0, 32, 32, 32, 0, 64, 32),
            ])
            regions = make_regions(root, "version 1\nbg 32 32 0 0 32 32 32 32 linear\n")
            cap = hf.load_capture(folder, lambda m: self.fail(m))
            parsed = [r for lst in hu.parse_regions(regions).values() for r in lst]
            frames = hf.collect_frames([cap], parsed, frozenset({"bg"}), lambda m: self.fail(m))
            # Both draws of the repeated tile give the same periodic context: one frame.
            self.assertEqual(len(frames), 1)
            for frame in frames:
                self.assertEqual(frame.image.getpixel((32, 40))[0], 0)  # the cell's first texel
                # Just left of the cell the periodic tile gives its last column (248), not its
                # edge (0); the same holds at the right end of the canvas.
                self.assertEqual(frame.image.getpixel((31, 40))[0], 248)
                self.assertEqual(frame.image.getpixel((95, 40))[0], 248)


class PipelineTests(unittest.TestCase):
    def test_cells_have_the_package_size_and_one_file_per_key(self) -> None:
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (64, 32))
            tex.paste(solid(32, 32, 40), (0, 0))
            tex.paste(solid(32, 32, 200), (32, 0))
            folder = make_capture(root, {"t": (tex, "T8")}, [
                ("t", 0, 0, 32, 32, 0, 0, 32, 32),
                ("t", 32, 0, 64, 32, 32, 0, 64, 32),
                ("t", 0, 0, 32, 32, 0, 0, 32, 32),   # the same cell drawn again
            ])
            regions = make_regions(root, "version 1\npaineis 64 32 0 0 64 32 32 32 nearest\n")
            saida = os.path.join(root, "saida")
            work = os.path.join(root, "work")
            summary = hf.run([folder], regions, saida, work, bicubic_upscaler, frozenset({"paineis"}),
                             warn=lambda m: self.fail(m))
            self.assertEqual(summary["missing"], 0)
            self.assertEqual(summary["cells"], 2)
            files = sorted(os.listdir(os.path.join(saida, "paineis")))
            self.assertEqual(len(files), 2)
            for name in files:
                with Image.open(os.path.join(saida, "paineis", name)) as im:
                    self.assertEqual(im.size, (136, 136))
                    self.assertEqual(im.mode, "RGBA")

    def test_step_between_neighbour_cells_stays_within_the_original_step(self) -> None:
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (64, 32))
            for y in range(32):
                for x in range(64):
                    tex.putpixel((x, y), (40 + 2 * y if x < 32 else 200 - 2 * y, 0, 0, 255))
            folder = make_capture(root, {"t": (tex, "T8")}, [
                ("t", 0, 0, 32, 32, 0, 0, 32, 32),
                ("t", 32, 0, 64, 32, 32, 0, 64, 32),
            ])
            regions = make_regions(root, "version 1\npaineis 64 32 0 0 64 32 32 32 nearest\n")
            saida = os.path.join(root, "saida")
            hf.run([folder], regions, saida, os.path.join(root, "work"), bicubic_upscaler,
                   frozenset({"paineis"}), warn=lambda m: self.fail(m))
            left = Image.open(os.path.join(saida, "paineis", hf.cell_key(tex.crop((0, 0, 32, 32))) + ".png"))
            right = Image.open(os.path.join(saida, "paineis", hf.cell_key(tex.crop((32, 0, 64, 32))) + ".png"))
            worst = 0
            for y in range(32):
                original = abs((40 + 2 * y) - (200 - 2 * y))
                hd_row = 4 + 4 * y  # the first interior row of the cell in the package PNG
                a = left.getpixel((4 + 4 * 32 - 1, hd_row))[0]  # last interior column of the left cell
                b = right.getpixel((4, hd_row))[0]              # first interior column of the right cell
                worst = max(worst, abs(a - b) - original)
            self.assertLessEqual(worst, SEAM_TOLERANCE)

    def test_second_run_in_the_same_work_is_not_stale(self) -> None:
        # Two captures of the same size and different content, one work folder: each run must
        # upscale its own contexts, not reuse the outputs the first run left there.
        with scratch_tmp("hdtexf_") as root:
            regions = write_regions(root, "r", "version 1\npaineis 32 32 0 0 32 32 32 32 nearest\n")
            work = os.path.join(root, "work")
            centres = []
            for run_no, value in ((1, 40), (2, 200)):
                tex = solid(32, 32, value)
                folder = make_capture(os.path.join(root, f"c{run_no}"), {"t": (tex, "T8")},
                                      [("t", 0, 0, 32, 32, 0, 0, 32, 32)])
                saida = os.path.join(root, f"saida{run_no}")
                summary = hf.run([folder], regions, saida, work, bicubic_upscaler,
                                 frozenset({"paineis"}), warn=lambda m: self.fail(m))
                self.assertEqual(summary["missing"], 0)
                with Image.open(os.path.join(saida, "paineis", hf.cell_key(tex) + ".png")) as im:
                    centres.append(im.convert("RGBA").getpixel((68, 68))[0])
            self.assertTrue(all(abs(got - want) <= 2 for got, want in zip(centres, (40, 200))),
                            centres)

    def test_whole_cell_of_another_group_blocks_the_parcial_part(self) -> None:
        # The sprite reads the whole 16 x 16 cell of group w and part of the parcial 32 x 32 cell
        # of group p. Built alone, p gives nothing: the whole cell of w takes the sprite.
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (32, 32))
            tex.putdata([(x * 7, y * 7, 0, 255) for y in range(32) for x in range(32)])
            folder = make_capture(os.path.join(root, "c"), {"t": (tex, "T8")},
                                  [("t", 0, 0, 16, 16, 0, 0, 16, 16)])
            both = write_regions(root, "both", "version 1\n"
                                 "p 32 32 0 0 32 32 32 32 nearest parcial\n"
                                 "w 32 32 0 0 16 16 16 16 nearest\n")
            only_p = write_regions(root, "only_p", "version 1\n"
                                   "p 32 32 0 0 32 32 32 32 nearest parcial\n")
            blocked = os.path.join(root, "blocked")
            summary = hf.run([folder], both, blocked, os.path.join(root, "w1"), bicubic_upscaler,
                             frozenset({"p"}), warn=lambda m: self.fail(m))
            self.assertEqual(summary["cells"], 0)
            self.assertFalse(os.path.exists(os.path.join(blocked, "p")))
            whole = os.path.join(root, "whole")
            summary = hf.run([folder], both, whole, os.path.join(root, "w2"), bicubic_upscaler,
                             frozenset({"w"}), warn=lambda m: self.fail(m))
            self.assertEqual(summary["cells"], 1)
            drawn = os.path.join(root, "drawn")
            summary = hf.run([folder], only_p, drawn, os.path.join(root, "w3"), bicubic_upscaler,
                             frozenset({"p"}), warn=lambda m: self.fail(m))
            self.assertEqual(summary["cells"], 1)

    def test_pacote_leaves_out_a_key_of_another_group(self) -> None:
        with scratch_tmp("hdtexf_") as root:
            tex = Image.new("RGBA", (64, 32))
            tex.paste(solid(32, 32, 40), (0, 0))
            tex.paste(solid(32, 32, 200), (32, 0))
            folder = make_capture(os.path.join(root, "c"), {"t": (tex, "T8")}, [
                ("t", 0, 0, 32, 32, 0, 0, 32, 32),
                ("t", 32, 0, 64, 32, 32, 0, 64, 32),
            ])
            regions = write_regions(root, "r", "version 1\npaineis 64 32 0 0 64 32 32 32 nearest\n")
            key_a = hf.cell_key(tex.crop((0, 0, 32, 32)))
            key_b = hf.cell_key(tex.crop((32, 0, 64, 32)))
            pacote = os.path.join(root, "pacote")
            os.makedirs(os.path.join(pacote, "icones"))
            solid(8, 8, 1).save(os.path.join(pacote, "icones", key_a + ".png"), format="PNG")
            saida = os.path.join(root, "saida")
            summary = hf.run([folder], regions, saida, os.path.join(root, "w1"), bicubic_upscaler,
                             frozenset({"paineis"}), warn=lambda m: self.fail(m), pacote=pacote)
            self.assertEqual(summary["kept"], 1)
            self.assertEqual(summary["cells"], 1)
            self.assertEqual(os.listdir(os.path.join(saida, "paineis")), [key_b + ".png"])
            plain = os.path.join(root, "plain")
            summary = hf.run([folder], regions, plain, os.path.join(root, "w2"), bicubic_upscaler,
                             frozenset({"paineis"}), warn=lambda m: self.fail(m))
            self.assertEqual(summary["cells"], 2)


class ResumeAndProgressTests(unittest.TestCase):
    """keep_work, tag, progress, cancel and fallback of hdtex_frames.run."""

    def setUp(self) -> None:
        self._tmp = scratch_tmp("hdtexf_resume_")
        self.root = self._tmp.name
        self.regions = write_regions(self.root, "r", "version 1\npaineis 64 32 0 0 64 32 32 32 nearest\n")
        self.work = os.path.join(self.root, "work")
        self.saida = os.path.join(self.root, "saida")
        self.paineis = os.path.join(self.saida, "paineis")
        self.cap1 = self.capture("c1", 40, 200)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def capture(self, name: str, left: int, right: int) -> str:
        """A capture of two drawn cells, each a 32 x 32 solid colour (two contexts)."""
        tex = Image.new("RGBA", (64, 32))
        tex.paste(solid(32, 32, left), (0, 0))
        tex.paste(solid(32, 32, right), (32, 0))
        return make_capture(os.path.join(self.root, name), {"t": (tex, "T8")}, [
            ("t", 0, 0, 32, 32, 0, 0, 32, 32),
            ("t", 32, 0, 64, 32, 32, 0, 64, 32),
        ])

    def run_frames(self, captures: list[str], upscaler: hu.Upscaler, **kwargs) -> dict:
        return hf.run(captures, self.regions, self.saida, self.work, upscaler,
                      frozenset({"paineis"}), warn=lambda m: self.fail(m), **kwargs)

    def test_keep_work_reuses_finished_outputs_and_upscales_only_new_contexts(self) -> None:
        calls: list[int] = []
        first = self.run_frames([self.cap1], recording(calls), keep_work=True, tag="m1")
        self.assertEqual(calls, [2])
        self.assertEqual(first["cells"], 2)
        second = self.run_frames([self.cap1], recording(calls), keep_work=True, tag="m1")
        self.assertEqual(calls, [2])  # nothing new: no batch at all
        self.assertEqual(second["cells"], 2)
        third = self.run_frames([self.cap1, self.capture("c2", 90, 120)], recording(calls),
                                keep_work=True, tag="m1")
        self.assertEqual(calls, [2, 2])
        self.assertEqual(third["cells"], 4)

    def test_another_tag_does_not_reuse_outputs(self) -> None:
        calls: list[int] = []
        self.run_frames([self.cap1], recording(calls), keep_work=True, tag="m1")
        self.run_frames([self.cap1], recording(calls), keep_work=True, tag="m2")
        self.assertEqual(calls, [2, 2])

    def test_without_keep_work_the_previous_work_is_deleted(self) -> None:
        calls: list[int] = []
        self.run_frames([self.cap1], recording(calls))
        leftover = os.path.join(self.work, "ups", "paineis", "leftover.png")
        with open(leftover, "wb") as f:
            f.write(b"old")
        self.run_frames([self.cap1], recording(calls))
        self.assertFalse(os.path.exists(leftover))
        self.assertEqual(calls, [2, 2])

    def test_keep_work_needs_a_tag(self) -> None:
        with self.assertRaises(ValueError):
            self.run_frames([self.cap1], bicubic_upscaler, keep_work=True)

    def test_keep_work_removes_contexts_no_longer_used(self) -> None:
        self.run_frames([self.cap1, self.capture("c2", 90, 120)], bicubic_upscaler,
                        keep_work=True, tag="m1")
        ups = os.path.join(self.work, "ups", "paineis")
        self.assertEqual(len(os.listdir(ups)), 4)
        self.run_frames([self.cap1], bicubic_upscaler, keep_work=True, tag="m1")
        self.assertEqual(len(os.listdir(ups)), 2)

    def test_cancel_writes_no_cells_and_a_resumed_run_redoes_only_the_rest(self) -> None:
        cancel = threading.Event()

        def stop_after_first(stage: str, done: int, total: int) -> None:
            if stage == "upscale" and done == 1:
                cancel.set()

        with self.assertRaises(hu.Cancelled):
            self.run_frames([self.cap1], bicubic_upscaler, keep_work=True, tag="m1",
                            progress=stop_after_first, cancel=cancel)
        self.assertEqual(cells_in(self.paineis), [])
        calls: list[int] = []
        resumed = self.run_frames([self.cap1], recording(calls), keep_work=True, tag="m1")
        self.assertEqual(calls, [1])
        self.assertEqual(resumed["cells"], 2)

    def test_progress_reports_prepare_upscale_and_cut(self) -> None:
        events: list[tuple[str, int, int]] = []
        self.run_frames([self.cap1], bicubic_upscaler,
                        progress=lambda s, d, t: events.append((s, d, t)))
        self.assertEqual({stage for stage, _, _ in events}, {"prepare", "upscale", "cut"})
        self.assertIn(("upscale", 2, 2), events)
        self.assertEqual(events[-1], ("cut", 2, 2))

    def test_fallback_takes_a_batch_the_main_upscaler_refuses(self) -> None:
        def refused(src: str, dst: str) -> None:
            raise hu.UpscaleFailed("vkAllocateMemory failed -2")

        summary = self.run_frames([self.cap1], refused, fallback=bicubic_upscaler)
        self.assertEqual(summary["upscale_errors"], [])
        self.assertEqual(summary["cells"], 2)


class CancelTests(unittest.TestCase):
    """collect_frames stops at its next sprite once the cancel event is set."""

    def test_collect_frames_para_com_cancelamento(self):
        cancel = threading.Event()
        cancel.set()
        cap = hf.Capture("x", [hf.Sprite("t", (0, 0, 4, 4), 0.0, 0.0, True)], {})
        with self.assertRaises(hu.Cancelled):
            hf.collect_frames([cap], [], frozenset({"paineis"}), lambda m: None, cancel=cancel)

    def test_collect_frames_sem_cancelamento_nao_muda(self):
        cap = hf.Capture("x", [], {})
        self.assertEqual(hf.collect_frames([cap], [], frozenset({"paineis"}), lambda m: None), [])


if __name__ == "__main__":
    unittest.main()
