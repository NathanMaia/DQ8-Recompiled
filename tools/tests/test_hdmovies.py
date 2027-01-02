"""Tests of the HD movies generator (tools/hdmovies): the key, the manifest and the user's files, the pace and
the status fields, the blocks, the arguments and the work folder. They need no game data and no GPU; the
ones that use Pillow are skipped when it is missing. The real runs (END, E904/904_A1, the stop and the
kill) are done outside the suite, against a copy of the game data (see the M2 report)."""

import contextlib
import io
import random
import re
import shutil
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
for folder in ("hdmovies", "hdtex", "mvi"):
    sys.path.insert(0, str(ROOT / "tools" / folder))

import chave  # noqa: E402
import mvi_decrypt  # noqa: E402
import pasta_filmes  # noqa: E402

try:
    import blocos  # noqa: E402
    import gerar_filmes  # noqa: E402
    import hdtex_upscale as hu  # noqa: E402
    import trabalho  # noqa: E402
    HAVE_PILLOW = True
except ImportError:  # Pillow missing: the block and generator tests are skipped
    HAVE_PILLOW = False

MB = 1024 * 1024


def make_mvi(path: Path, key: bytes, plain: bytes) -> None:
    """Writes a movie the way the game stores one: the plain body XOR the key, then 4 trailing bytes."""
    body = bytes(byte ^ key[index % len(key)] for index, byte in enumerate(plain))
    path.write_bytes(body + b"\x00\x00\x00\x00")


class KeyTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        rng = random.Random(7)
        self.key = rng.randbytes(chave.KEY_SIZE)
        self.other = rng.randbytes(chave.KEY_SIZE)
        self.rng = rng
        self.body = 5 * chave.BLOCK  # 40 key-sized blocks, so the candidates all fit

    def tearDown(self):
        self._tmp.cleanup()

    def padded(self, key: bytes) -> bytes:
        """A plain movie that starts with the pack header and ends in a block of 0xFF, as the game's do."""
        return chave.MAGIC + self.rng.randbytes(self.body - len(chave.MAGIC) - chave.KEY_SIZE) + b"\xff" * chave.KEY_SIZE

    def test_the_key_is_found_from_the_padding(self):
        path = self.root / "A.MVI"
        make_mvi(path, self.key, self.padded(self.key))
        elected = chave.elect_key([path])
        self.assertTrue(elected == self.key, "the elected key differs from the one the movie was made with")

    def test_a_movie_without_padding_gives_no_key(self):
        path = self.root / "B.MVI"
        make_mvi(path, self.key, chave.MAGIC + self.rng.randbytes(self.body - len(chave.MAGIC)))
        self.assertIsNone(chave.key_of_file(path))

    def test_the_key_most_movies_agree_on_wins(self):
        paths = []
        for index, key in enumerate((self.key, self.key, self.other, self.key)):
            path = self.root / f"M{index}.MVI"
            make_mvi(path, key, self.padded(key))
            paths.append(path)
        self.assertTrue(chave.elect_key(paths) == self.key)

    def test_a_tie_between_keys_is_refused(self):
        first, second = self.root / "T1.MVI", self.root / "T2.MVI"
        make_mvi(first, self.key, self.padded(self.key))
        make_mvi(second, self.other, self.padded(self.other))
        with self.assertRaises(chave.KeyNotFound):
            chave.elect_key([first, second])

    def test_no_movie_gives_no_key(self):
        with self.assertRaises(chave.KeyNotFound):
            chave.elect_key([])

    def test_starts_with_pack_checks_the_key(self):
        path = self.root / "S.MVI"
        make_mvi(path, self.key, self.padded(self.key))
        self.assertTrue(chave.starts_with_pack(path, self.key))
        self.assertFalse(chave.starts_with_pack(path, self.other))

    def test_decrypting_in_pieces_gives_the_same_bytes_as_the_whole(self):
        path = self.root / "P.MVI"
        plain = self.padded(self.key)
        make_mvi(path, self.key, plain)
        whole = mvi_decrypt.decrypt_bytes(path.read_bytes(), self.key)
        self.assertTrue(whole == plain[:self.body])
        for piece in (chave.BLOCK, 2 * chave.BLOCK, chave.PIECE):
            joined = b"".join(chave.decrypt_pieces(path, self.key, piece=piece))
            self.assertTrue(joined == whole, f"pieces of {piece} bytes differ from the whole")

    def test_only_movie_lengths_are_accepted(self):
        self.assertEqual(chave.body_length(chave.TRAILER + 2 * chave.BLOCK), 2 * chave.BLOCK)
        self.assertIsNone(chave.body_length(chave.TRAILER + 5))
        self.assertIsNone(chave.body_length(chave.TRAILER))


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.saida = Path(self._tmp.name) / "movies"

    def tearDown(self):
        self._tmp.cleanup()

    def test_the_manifest_round_trips(self):
        manifest = pasta_filmes.Manifest(ms_per_frame=171, movies={
            "P01": pasta_filmes.Entry(1, 104857600, 598000),
            "E904/904_A1": pasta_filmes.Entry(1, 5000, 9000),
        })
        pasta_filmes.write_manifest(self.saida, manifest)
        text = (self.saida / pasta_filmes.MANIFEST_FILE).read_text(encoding="utf-8")
        self.assertIn("version=1\nms_per_frame=171\n", text)
        self.assertIn("movie.P01=1 104857600 598000\n", text)
        back = pasta_filmes.read_manifest(self.saida)
        self.assertEqual(back.ms_per_frame, 171)
        self.assertEqual(back.movies["E904/904_A1"], pasta_filmes.Entry(1, 5000, 9000))

    def test_a_manifest_of_another_version_counts_as_lost(self):
        self.saida.mkdir(parents=True)
        (self.saida / pasta_filmes.MANIFEST_FILE).write_text("version=2\nmovie.P01=1 5 5\n", encoding="utf-8")
        self.assertEqual(pasta_filmes.read_manifest(self.saida).movies, {})

    def test_a_missing_manifest_is_empty(self):
        self.assertEqual(pasta_filmes.read_manifest(self.saida).movies, {})

    def test_every_extension_is_found_whatever_the_case(self):
        self.saida.mkdir(parents=True)
        for extension in pasta_filmes.EXTENSIONS:
            video = self.saida / "E904" / f"904_A1{extension.upper()}"
            video.parent.mkdir(parents=True, exist_ok=True)
            video.write_bytes(b"x")
            self.assertEqual(pasta_filmes.existing_video(self.saida, "E904/904_A1"), video)
            video.unlink()

    def test_a_bare_name_at_the_root_counts_for_a_folder_movie(self):
        self.saida.mkdir(parents=True)
        video = self.saida / "904_A1.avi"
        video.write_bytes(b"x")
        self.assertEqual(pasta_filmes.existing_video(self.saida, "E904/904_A1"), video)

    def test_a_video_in_another_folder_does_not_count(self):
        (self.saida / "X").mkdir(parents=True)
        (self.saida / "X" / "P01.mp4").write_bytes(b"x")
        self.assertIsNone(pasta_filmes.existing_video(self.saida, "P01"))

    def test_a_movie_is_the_generators_only_while_listed_with_its_size(self):
        self.saida.mkdir(parents=True)
        video = self.saida / "P01.mp4"
        video.write_bytes(b"x" * 10)
        manifest = pasta_filmes.Manifest(movies={"P01": pasta_filmes.Entry(1, 10, 5)})
        self.assertEqual(pasta_filmes.presence(self.saida, "P01", manifest), pasta_filmes.MADE)
        manifest.movies["P01"] = pasta_filmes.Entry(1, 11, 5)  # the file changed size: not ours any more
        self.assertEqual(pasta_filmes.presence(self.saida, "P01", manifest), pasta_filmes.USERS)
        self.assertEqual(pasta_filmes.presence(self.saida, "P01", pasta_filmes.Manifest()), pasta_filmes.USERS)

    def test_a_video_never_listed_is_the_users(self):
        self.saida.mkdir(parents=True)
        (self.saida / "P01.MKV").write_bytes(b"x")
        self.assertEqual(pasta_filmes.presence(self.saida, "P01", pasta_filmes.Manifest()), pasta_filmes.USERS)

    def test_a_missing_video_is_missing(self):
        self.assertEqual(pasta_filmes.presence(self.saida, "P01", pasta_filmes.Manifest()), pasta_filmes.MISSING)


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class PaceAndStatusTests(unittest.TestCase):
    class Clock:
        def __init__(self):
            self.now = 0.0

        def __call__(self):
            return self.now

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.package = Path(self._tmp.name) / "movies"
        self.clock = self.Clock()
        self.trab = gerar_filmes.TrabalhoFilmes(
            self.package, 9, free_space=lambda path: 10 ** 12,
            movies=[("P01", 600), ("END", 370)], ms_per_frame=173, bytes_per_frame=29500, clock=self.clock)
        self.trab.begin(total=2, total_units=970, stage_count=2, disk_path=self.package)

    def tearDown(self):
        self.trab.finish("done")
        self._tmp.cleanup()

    def status(self):
        text = self.trab.render(self.clock.now)
        return dict(line.split("=", 1) for line in text.splitlines())

    def test_the_eta_counts_down_from_the_reference_pace(self):
        self.trab.start_movie("P01", 600)
        # 970 frames left at the reference 173 ms. The floor is the work after the block in progress
        # (the first 300 frames of P01): 670 frames at 173 ms.
        self.assertEqual(self.trab.eta_ms(0.0), 970 * 173)
        self.assertEqual(self.trab.eta_ms(10.0), 970 * 173 - 10000)
        self.assertEqual(self.trab.eta_ms(200.0), (970 - 300) * 173)  # no block yet: held at the floor

    def test_a_block_moves_the_pace_and_the_mark(self):
        self.trab.start_movie("P01", 600)
        self.clock.now = 60.0
        ms = self.trab.block_done(300)
        self.assertEqual(ms, 60000)
        # The first 5 blocks replace the reference: (300 frames at 173 ms) + (300 frames in 60 s).
        expected_rate = (300 * 173 + 60000) / 600
        self.assertEqual(self.trab.pace(), round(expected_rate))
        self.assertEqual(self.trab.eta_ms(60.0), int((970 - 300) * expected_rate))

    def test_frames_that_were_already_there_do_not_change_the_pace(self):
        before = self.trab.pace()
        self.trab.ready_already("END", 370)
        self.assertEqual(self.trab.pace(), before)
        self.assertEqual(self.trab.units_done, 370)

    def test_the_space_is_the_frames_left_times_the_frame_size_plus_the_reserve(self):
        self.assertEqual(self.trab.space_needed(), 970 * 29500 + gerar_filmes.MOVIE_RESERVE)
        self.trab.ready_already("END", 370)
        self.assertEqual(self.trab.space_needed(), 600 * 29500 + gerar_filmes.MOVIE_RESERVE)

    def test_the_movie_fields_are_in_the_status(self):
        self.trab.start_movie("P01", 600)
        fields = self.status()
        self.assertEqual(fields["movie"], "P01")
        self.assertEqual(fields["movie_frames"], "600")
        self.assertEqual(fields["movies"], "P01,END")
        self.assertEqual(fields["disk_total"], str(970 * 29500))
        self.assertEqual(fields["recipe"], str(pasta_filmes.RECEITA_FILMES))
        self.assertNotIn("ms_per_frame", fields)  # the pace is shown from the first block on
        self.assertNotIn("stop", fields)

    def test_a_disk_stop_says_so_in_the_status(self):
        self.trab.stop_for_disk(40 * MB, 235 * MB)
        fields = self.status()
        self.assertEqual(fields["stop"], "disk")
        self.assertEqual(fields["disk_free"], str(40 * MB))
        self.assertEqual(fields["disk_needed"], str(235 * MB))
        self.assertTrue(self.trab.disk_problem.endswith("The run stopped; the movies already made are kept."))
        self.assertTrue(self.trab.cancel.is_set())


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class CreditTests(unittest.TestCase):
    """The videos already in the folder are counted before the first one is made."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.saida = Path(self._tmp.name) / "movies"
        self.saida.mkdir()
        self.movies = [("P01", 600), ("END", 370), ("E904/904_A1", 180)]

    def tearDown(self):
        self._tmp.cleanup()

    def test_ready_videos_are_counted_before_any_is_made(self):
        (self.saida / "END.mkv").write_bytes(b"user")  # the user's video
        ours = self.saida / "E904" / "904_A1.mp4"
        ours.parent.mkdir()
        ours.write_bytes(b"made!")
        pasta_filmes.write_manifest(self.saida, pasta_filmes.Manifest(movies={
            "E904/904_A1": pasta_filmes.Entry(pasta_filmes.RECEITA_FILMES, ours.stat().st_size, 10)}))
        manifest = pasta_filmes.read_manifest(self.saida)
        trab = gerar_filmes.TrabalhoFilmes(self.saida, 4, free_space=lambda path: 10 ** 12, movies=self.movies,
                                           ms_per_frame=173, bytes_per_frame=29500, clock=lambda: 0.0)
        trab.begin(total=3, total_units=1150, stage_count=2, disk_path=self.saida)
        try:
            missing = gerar_filmes.credit_ready(trab, self.saida, self.movies, manifest)
            self.assertEqual(missing, [("P01", 600)])  # the rest, in order
            self.assertEqual(trab.done, 2)
            self.assertEqual(trab.units_done, 370 + 180)
            self.assertEqual(trab.made, ["END", "E904/904_A1"])
            # The time left is for P01 alone: the videos already there do not inflate it.
            self.assertEqual(trab.eta_ms(0.0), 600 * 173)
            fields = dict(line.split("=", 1) for line in trab.render(0.0).splitlines())
            self.assertEqual(fields["done"], "2")
            self.assertEqual(fields["movies_made"], "END,E904/904_A1")
            self.assertEqual(fields["units_done"], str(550))
        finally:
            trab.finish("done")


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class ArtStatusTests(unittest.TestCase):
    """The package generator's status and disk message must not change."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.package = Path(self._tmp.name) / "pacote"

    def tearDown(self):
        self._tmp.cleanup()

    def test_the_art_status_has_the_recipe_and_no_movie_fields(self):
        clock = lambda: 0.0  # noqa: E731
        trab = trabalho.Trabalho(self.package, 3, free_space=lambda path: 10 ** 12, clock=clock)
        trab.begin(total=1, total_units=10, stage_count=1, disk_path=self.package)
        try:
            text = trab.render(0.0)
        finally:
            trab.finish("done")
        self.assertIn(f"recipe={trabalho.RECEITA_PACOTE}\n", text)
        for key in ("movie=", "movies=", "disk_total=", "stop="):
            self.assertNotIn(key, text)

    def test_the_art_disk_message_keeps_its_wording(self):
        free_space = {"value": 10 * MB}
        trab = trabalho.Trabalho(self.package, 3, free_space=lambda path: free_space["value"], clock=lambda: 0.0)
        trab.begin(total=1, total_units=10, stage_count=1, disk_path=self.package)
        try:
            trab.check_disk()
            self.assertTrue(trab.disk_problem.startswith("Disk full: only 10 MB free on "))
            self.assertTrue(trab.disk_problem.endswith("The run stopped; the images already written are kept."))
        finally:
            trab.finish("done")


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the blocks")
class BlockTests(unittest.TestCase):
    def test_the_blocks_cover_the_movie_with_their_overlap(self):
        self.assertEqual(blocos.plan(370), [(0, 300), (300, 370)])
        self.assertEqual(blocos.plan(180), [(0, 180)])
        self.assertEqual(blocos.window(300, 370, 370), (298, 370))
        self.assertEqual(blocos.window(0, 180, 180), (0, 180))

    def test_each_encoder_steps_its_quality_from_the_same_base(self):
        self.assertIn("70", blocos.encoder_args("hevc_mf", 0))
        self.assertIn("94", blocos.encoder_args("hevc_mf", 3))
        self.assertIn("15", blocos.encoder_args("hevc_nvenc", 3))
        self.assertIn("94", blocos.encoder_args("h264_mf", 3))
        with self.assertRaises(ValueError):
            blocos.encoder_args("mpeg2", 0)

    def test_the_conference_flags_a_missing_frame(self):
        low = bytes(range(256)) * (blocos.LOW // 256) + bytes(blocos.LOW % 256)
        frames = low * 3
        self.assertEqual(blocos.compare(frames, frames[:-blocos.LOW], 3), "2 of 3 frames")

    def test_the_conference_flags_a_repeated_frame(self):
        # The source moves a little from frame 1 to frame 2, but the movie holds frame 1 twice: a repeat.
        source = (bytes([10]) * blocos.LOW) * 2 + bytes([12]) * blocos.LOW
        repeated = (bytes([10]) * blocos.LOW) * 3
        reason = blocos.compare(source, repeated, 3)
        self.assertTrue(reason.startswith("frames [2]"), reason)

    def test_the_conference_passes_a_copy(self):
        source = (bytes([10]) * blocos.LOW) + (bytes([200]) * blocos.LOW)
        self.assertEqual(blocos.compare(source, source, 2), "")

    def test_the_frame_reader_checks_the_count(self):
        frames = [bytes([index]) * blocos.FS for index in range(5)]
        reader = blocos.FrameReader(io.BytesIO(b"".join(frames)), 5)
        reader.read_to(3)
        self.assertEqual(reader.frames_between(0, 3), frames[:3])
        reader.drop_before(2)
        self.assertEqual(reader.frames_between(2, 5), frames[2:3])
        reader.read_to(5)
        reader.check_end()
        short = blocos.FrameReader(io.BytesIO(b"".join(frames[:4])), 5)
        with self.assertRaises(blocos.Failed):
            short.read_to(5)
        extra = blocos.FrameReader(io.BytesIO(b"".join(frames)), 4)
        extra.read_to(4)
        with self.assertRaises(blocos.Failed):
            extra.check_end()

    def test_the_info_file_round_trips(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp) / "work"
            blocos.write_info(work, {"recipe": "1", "encoder": "hevc_mf", "ms": "1200"})
            self.assertEqual(blocos.read_info(work), {"recipe": "1", "encoder": "hevc_mf", "ms": "1200"})
            self.assertEqual(blocos.read_info(Path(tmp) / "none"), {})


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class WorkAndArgumentTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def test_blocks_of_the_same_movie_and_encoder_are_kept(self):
        work = self.root / "P01"
        info = {"recipe": "1", "mvi_bytes": "100", "encoder": "hevc_mf", "frames": "600"}
        gerar_filmes.prepare_work(work, info)
        (work / "b00000.mp4").write_bytes(b"done")
        ms = gerar_filmes.prepare_work(work, {**info})
        self.assertEqual(ms, 0)
        self.assertTrue((work / "b00000.mp4").is_file())

    def test_blocks_of_another_encoder_are_discarded(self):
        work = self.root / "P01"
        info = {"recipe": "1", "mvi_bytes": "100", "encoder": "hevc_mf", "frames": "600"}
        gerar_filmes.prepare_work(work, info)
        (work / "b00000.mp4").write_bytes(b"done")
        gerar_filmes.prepare_work(work, {**info, "encoder": "h264_mf"})
        self.assertFalse((work / "b00000.mp4").exists())

    def test_stale_temporaries_are_removed_and_the_ms_are_kept(self):
        work = self.root / "P01"
        info = {"recipe": "1", "mvi_bytes": "100", "encoder": "hevc_mf", "frames": "600"}
        gerar_filmes.prepare_work(work, {**info})
        blocos.write_info(work, {**info, "ms": "4200"})
        (work / "t00000").mkdir()
        (work / "b00300.tmp.mp4").write_bytes(b"x")
        self.assertEqual(gerar_filmes.prepare_work(work, info), 4200)
        self.assertFalse((work / "t00000").exists())
        self.assertFalse((work / "b00300.tmp.mp4").exists())

    def test_movies_are_parsed_and_bad_ones_refused(self):
        self.assertEqual(gerar_filmes.parse_movies("P01=3390,E904/904_A1=180"),
                         [("P01", 3390), ("E904/904_A1", 180)])
        for bad in ("p01=3", "P01", "P01=0", "P01=x", "E904/904/A1=3", "P01=3,P01=4", ""):
            with self.assertRaises(ValueError, msg=bad):
                gerar_filmes.parse_movies(bad)

    def test_a_zero_pace_is_refused_by_the_command_line(self):
        argv = ["--dados", "d", "--saida", "s", "--filmes", "P01=3", "--ms-quadro", "0", "--bytes-quadro", "1",
                "--upscaler", "u", "--modelos", "m", "--ffmpeg", "f", "--limpador", "l", "--id", "1"]
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            gerar_filmes.parse_args(argv)

    def test_the_movie_encoder_commands_name_the_encoder_and_the_output(self):
        command = blocos.encoder_command("ff.exe", "h264_mf", 2, Path("out.mp4"))
        self.assertIn("h264_mf", command)
        self.assertEqual(command[-1], "out.mp4")
        self.assertIn(f"{blocos.OUT_W}x{blocos.OUT_H}", command)


FAKE_FFMPEG = "fake-ffmpeg"
FAKE_LIMPADOR = "fake-limpador"


class FakeDecoder:
    """The decoder's process: its output is the movie's frames, and it stops when it is killed."""

    def __init__(self, data: bytes) -> None:
        self.stdout = io.BytesIO(data)
        self.returncode = None

    def poll(self):
        return self.returncode

    def kill(self) -> None:
        self.returncode = -9

    def wait(self):
        return self.returncode


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class FakeToolsCase(unittest.TestCase):
    """A movie run with the external tools replaced in this process: no ffmpeg, no cleaner and no GPU.
    The cleaner copies its input. ffmpeg counts the frames of a block (written as FRAMES=n) and joins blocks.
    The encoder writes FRAMES=n and records the frames it was given. Blocks are 4 frames here, so a movie of
    10 frames has three blocks, and the seams between them can be checked."""

    FRAMES = 10

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        root = Path(self._tmp.name)
        self.saida = root / "movies"
        self.saida.mkdir()
        self.dados = root / "game"
        (self.dados / "MOVIE" / "E904").mkdir(parents=True)
        (self.dados / "MOVIE" / "E904" / "904_A1.MVI").write_bytes(b"\x00" * 16)
        # Frame k is filled with the byte k, so a frame is known by its first byte.
        self.frames = [bytes([k]) * blocos.FS for k in range(self.FRAMES)]
        self.encoded: list[tuple[list[int], bool]] = []  # per block: its frame numbers, and its pictures match
        self.fail_block_at: int | None = None  # the encoder refuses the block that starts here
        self.break_join = False  # the joined movie gets one frame too many
        self.before_encode = None  # called with the frame numbers of each block, before it is encoded
        self.upscale_calls = 0
        self.upscale_hook = None  # called with (call number, cancel) before each upscale
        patches = [
            mock.patch.object(blocos, "BLOCK_FRAMES", 4),
            mock.patch.object(blocos, "run_tool", new=self._run_tool),
            mock.patch.object(blocos, "start_decoder", new=self._start_decoder),
            mock.patch.object(blocos, "encode", new=self._encode),
            mock.patch.object(gerar_filmes.chave, "starts_with_pack", return_value=True),
        ]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)
        self.trab = gerar_filmes.TrabalhoFilmes(self.saida, 1, free_space=lambda path: 10 ** 12,
                                                movies=[("E904/904_A1", self.FRAMES)], ms_per_frame=170,
                                                bytes_per_frame=29500, clock=lambda: 0.0)
        self.trab.begin(total=1, total_units=self.FRAMES, stage_count=2, disk_path=self.saida)
        self.manifest = pasta_filmes.Manifest()

    @property
    def work(self) -> Path:
        return self.trab.folder / gerar_filmes.MOVIE_WORK / "E904-904_A1"

    def make(self) -> None:
        tools = gerar_filmes.Tools(dados=self.dados, saida=self.saida, ffmpeg=FAKE_FFMPEG, limpador=FAKE_LIMPADOR,
                                   make_upscale=self._make_upscale, key=b"", encoder="hevc_mf", pool=None,
                                   trab=self.trab, manifest=self.manifest)
        with contextlib.redirect_stdout(io.StringIO()):  # the progress lines of the generator
            gerar_filmes.make_movie(tools, "E904/904_A1", self.FRAMES)

    def _start_decoder(self, ffmpeg, mvi, key, log):
        feeder = threading.Thread(target=lambda: None, name="hdmovies-feed")
        feeder.start()
        return FakeDecoder(b"".join(self.frames)), feeder

    def _run_tool(self, command, cancel, data=None):
        if command[0] == FAKE_LIMPADOR:
            shutil.copyfile(command[1], command[2])
            return 0, b"", b""
        if command[0] != FAKE_FFMPEG:
            raise AssertionError(f"unexpected tool: {command[0]}")
        if "concat" in command:
            listing = Path(command[command.index("-i") + 1])
            names = re.findall(r"file '(.+)'", listing.read_text(encoding="utf-8"))
            joined = b"".join((listing.parent / name).read_bytes() for name in names)
            Path(command[-1]).write_bytes(joined + (b"FRAMES=1" if self.break_join else b""))
            return 0, b"", b""
        if "framecrc" in command:
            text = Path(command[command.index("-i") + 1]).read_bytes()
            count = sum(int(n) for n in re.findall(rb"FRAMES=(\d+)", text))
            return 0, b"#frames\n" + b"0, 0, 0, 1, 1, 0x0\n" * count, b""
        raise AssertionError(f"unexpected ffmpeg call: {command}")

    def _make_upscale(self, cancel):
        def upscale(src: str, dst: str) -> None:
            self.upscale_calls += 1
            if self.upscale_hook is not None:
                self.upscale_hook(self.upscale_calls, cancel)
            for png in sorted(Path(src).glob("*.png")):
                shutil.copyfile(png, Path(dst) / png.name)
        return upscale

    def _encode(self, pool, ffmpeg, encoder, step, source, upscaled, out, cancel):
        from PIL import Image
        ids = [frame[0] for frame in source]
        same = True
        for k, frame in enumerate(source):
            with Image.open(upscaled / f"{k:05d}.png") as picture:
                same = same and picture.tobytes() == frame
        self.encoded.append((ids, same))
        if self.before_encode is not None:
            self.before_encode(ids)
        if self.fail_block_at is not None and ids[0] == self.fail_block_at:
            raise blocos.Failed("test: the encoder refuses this block")
        Path(out).write_bytes(b"FRAMES=%d" % len(source))
        return ""


class BlockReuseTests(FakeToolsCase):
    def stop_at_block_4(self) -> None:
        """An earlier run that made block 0 and then failed at block 4."""
        self.fail_block_at = 4
        with self.assertRaises(blocos.Failed):
            self.make()
        self.fail_block_at = None
        self.encoded.clear()
        self.assertTrue((self.work / "b00000.mp4").is_file())

    def test_a_whole_block_of_an_earlier_run_is_kept_and_not_made_again(self):
        self.stop_at_block_4()
        self.make()
        self.assertEqual([ids for ids, _ in self.encoded], [[4, 5, 6, 7], [8, 9]])
        self.assertTrue((self.saida / "E904" / "904_A1.mp4").is_file())

    def test_a_damaged_block_is_removed_and_made_again(self):
        self.stop_at_block_4()
        (self.work / "b00000.mp4").write_bytes(b"junk")
        self.make()
        self.assertEqual([ids for ids, _ in self.encoded], [[0, 1, 2, 3], [4, 5, 6, 7], [8, 9]])
        self.assertTrue((self.saida / "E904" / "904_A1.mp4").is_file())


class SeamTests(FakeToolsCase):
    def test_each_block_takes_its_own_frames_and_its_own_pictures(self):
        self.make()
        self.assertEqual([ids for ids, _ in self.encoded], [[0, 1, 2, 3], [4, 5, 6, 7], [8, 9]])
        self.assertTrue(all(same for _, same in self.encoded))


class UserVideoTests(FakeToolsCase):
    def test_a_video_that_appears_during_the_run_is_kept(self):
        user = self.saida / "E904" / "904_A1.mkv"

        def user_video_arrives(ids):
            if ids[0] == 8:  # after the last block is encoded, before the movie is joined
                user.parent.mkdir(exist_ok=True)
                user.write_bytes(b"the user's own video")

        self.before_encode = user_video_arrives
        self.make()
        self.assertEqual(user.read_bytes(), b"the user's own video")
        self.assertFalse((self.saida / "E904" / "904_A1.mp4").exists())
        self.assertNotIn("E904/904_A1", self.manifest.movies)


class FailedJoinTests(FakeToolsCase):
    def test_a_join_with_the_wrong_frame_count_removes_the_blocks(self):
        self.break_join = True
        with self.assertRaises(blocos.Failed):
            self.make()
        self.assertFalse(self.work.exists())
        self.assertFalse((self.saida / "E904" / "904_A1.mp4").exists())

    def test_a_join_that_fails_on_a_full_disk_keeps_the_blocks(self):
        self.break_join = True
        # Room enough while the blocks are made, and none left once they are joined.
        def free(_path):
            return MB if (self.work / "lista.txt").exists() else 10**15

        with mock.patch.object(gerar_filmes, "free_bytes", free), self.assertRaises(hu.Cancelled):
            self.make()
        self.assertTrue(list(self.work.glob("b[0-9]*.mp4")))


class StopTests(FakeToolsCase):
    def test_every_stage_has_stopped_when_a_movie_fails(self):
        second_upscale_started = threading.Event()

        def second_upscale(call, cancel):
            if call == 2:  # the upscaler is busy with a later block when the first block fails
                second_upscale_started.set()
                deadline = time.monotonic() + 20
                while not cancel.is_set() and time.monotonic() < deadline:
                    time.sleep(0.05)
                raise hu.Cancelled()

        def first_block_waits(ids):
            if ids[0] == 0:
                second_upscale_started.wait(10)

        self.upscale_hook = second_upscale
        self.before_encode = first_block_waits
        self.fail_block_at = 0
        with mock.patch.object(gerar_filmes, "JOIN_SECONDS", 2), self.assertRaises(blocos.Failed):
            self.make()
        stuck = [t.name for t in threading.enumerate() if t.name.startswith("hdmovies-")]
        self.assertEqual(stuck, [])


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class DiskTests(unittest.TestCase):
    def test_a_short_disk_is_seen_again_after_a_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            saida = Path(tmp)
            trab = gerar_filmes.TrabalhoFilmes(saida, 1, free_space=lambda path: 100 * MB, movies=[("P01", 10)],
                                               ms_per_frame=170, bytes_per_frame=29500, clock=lambda: 0.0)
            trab.begin(total=1, total_units=10, stage_count=2, disk_path=saida)
            trab.check_disk()
            self.assertTrue(trab.disk_problem)


@unittest.skipUnless(HAVE_PILLOW, "Pillow is needed for the generator")
class InfoFileTests(unittest.TestCase):
    def test_an_info_file_that_is_not_text_is_ignored(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "info.txt").write_bytes(b"\xff\xfe\x00bad")
            self.assertEqual(blocos.read_info(Path(tmp)), {})


if __name__ == "__main__":
    unittest.main()
