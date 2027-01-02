"""The work folder of the package generator: lock, status.txt, beat, cancel request and counts.

Everything the client reads sits in <package>\\_trabalho:

  trava.lock   held for the whole run. Windows frees it when the process ends, even when killed.
  status.txt   key=value lines in UTF-8, rewritten every second and at each change of state.
  cancelar     written by the client to ask the run to stop; answered within 3 seconds.
  cache        intermediate results the recipes may keep from one run to the next.

The generator does not open gerador.log: the client redirects its stdout and stderr there.
"""

from __future__ import annotations

import contextlib
import os
import threading
import time
from collections.abc import Callable
from pathlib import Path

from receitas_comum import RECEITA_PACOTE

if os.name == "nt":
    import msvcrt
else:
    import fcntl

WORK_FOLDER = "_trabalho"
LOCK_FILE = "trava.lock"
STATUS_FILE = "status.txt"
CANCEL_FILE = "cancelar"
CACHE_DIR = "cache"
VERSION = "1"
MB = 1024 * 1024
# A run stops with an error when the package's volume has less free space than this.
MIN_FREE_RUN = 64 * MB
BEAT_SECONDS = 1.0
POLL_SECONDS = 0.2
DISK_SECONDS = 5.0
# The ETA prior, in ms of work. Until this run has made about this much, its speed is taken from the
# prior: 1 ms of real time per unit of weight. The ETA is then shown from the first progress on.
ETA_PRIOR = 30000
# status.txt may be held open by its reader for a moment; os.replace then fails on Windows.
REPLACE_TRIES = 60
REPLACE_WAIT_SECONDS = 0.05
WORKING_STATES = ("starting", "running")
MESSAGE_LIMIT = 400


def one_line(text: str) -> str:
    """A message as one short line, so that it fits in one key=value line."""
    return " ".join(str(text).split())[:MESSAGE_LIMIT]


class FolderLock:
    """An exclusive lock on the work folder, held for the whole run.

    msvcrt.locking on Windows, flock elsewhere. Either one is released when the process ends.
    """

    def __init__(self, path: Path) -> None:
        self.path = path
        self._handle = None

    def acquire(self) -> bool:
        """True when this process now holds the lock; False when another process does."""
        self.path.parent.mkdir(parents=True, exist_ok=True)
        handle = open(self.path, "a+b")
        try:
            handle.seek(0)
            if os.name == "nt":
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            handle.close()
            return False
        self._handle = handle
        return True

    def release(self) -> None:
        handle, self._handle = self._handle, None
        if handle is None:
            return
        try:
            handle.seek(0)
            if os.name == "nt":
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        finally:
            handle.close()


def _replace_with_retries(source: Path, target: Path) -> None:
    for attempt in range(REPLACE_TRIES):
        try:
            os.replace(source, target)
            return
        except PermissionError:
            if attempt + 1 == REPLACE_TRIES:
                raise
            time.sleep(REPLACE_WAIT_SECONDS)


class Trabalho:
    """The work folder of one run: its lock, its status.txt and the progress counts.

    Use: acquire(); when it returns True, begin(); then count() for each image and
    set_stage()/set_running() as the run moves on; finish() exactly once at the end.

    A thread writes status.txt every second (the beat), notices the cancel file, and checks the
    free space. It sets cancel (the recipes see it as env.cancel) when the client asks to stop or
    when the volume runs short; disk_problem then says why. abort() stops the run the same way for
    a problem that no image can get round (problem says why); reason() gives the first of the two.
    """

    # What a run of this work folder reports and keeps. A kind of run may set its own (tools/hdmovies).
    recipe = RECEITA_PACOTE  # written to status.txt as recipe=<n>
    kept = "the images already written are kept."  # the end of the disk message
    min_free = MIN_FREE_RUN  # the run stops below this much free space on its volume

    def __init__(self, package: Path, job_id: int, *, free_space: Callable[[Path], int],
                 clock: Callable[[], float] = time.monotonic) -> None:
        self.folder = package / WORK_FOLDER
        self.job_id = job_id
        self.cancel = threading.Event()
        self.disk_problem = ""
        self.problem = ""  # why abort() stopped the run; empty while there is none
        self.total = 0
        self.total_units = 0
        self.stage = ""
        self.stage_index = 0
        self.stage_count = 0
        self.done = 0
        self.units_done = 0
        self.units_run = 0  # units made by this run; images already on disk do not count
        self.failed = 0
        self.error = ""
        self.beat = 0
        self._free_space = free_space
        self._clock = clock
        self._started = clock()
        self._disk_path: Path | None = None
        self._state = "starting"
        self._folder_lock = FolderLock(self.folder / LOCK_FILE)
        self._data = threading.Lock()     # the counts and the state
        self._writing = threading.Lock()  # one status.txt write at a time
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._sequence = 0
        self._warned = False

    def acquire(self) -> bool:
        """True when this run owns the work folder; False when another run works there."""
        return self._folder_lock.acquire()

    def begin(self, *, total: int, total_units: int, stage_count: int, disk_path: Path) -> None:
        """Sets the totals, writes the first status and starts the beat thread."""
        with self._data:
            self.total = total
            self.total_units = total_units
            self.stage_count = stage_count
            self._disk_path = disk_path
            self._state = "starting"
        # A cancel request already waiting when the run begins stops it before any image is made.
        # The file is kept here; finish() removes it.
        if (self.folder / CANCEL_FILE).exists():
            self.cancel.set()
        (self.folder / CACHE_DIR).mkdir(parents=True, exist_ok=True)
        self._write()
        self._thread = threading.Thread(target=self._watch, name="hdtex-trabalho", daemon=True)
        self._thread.start()

    def set_stage(self, name: str, index: int) -> None:
        with self._data:
            self.stage = name
            self.stage_index = index
        self._safe_write()

    def set_running(self) -> None:
        with self._data:
            self._state = "running"
        self._safe_write()

    def count(self, units: int, *, fresh: bool = True) -> None:
        """One image is settled: written by this run, or found finished (fresh False)."""
        with self._data:
            self.done += 1
            self.units_done += units
            if fresh:
                self.units_run += units

    def count_failure(self) -> None:
        with self._data:
            self.failed += 1

    def advance(self, units: int) -> None:
        """Part of an unfinished image is done by this run. settle() then counts only the rest."""
        if units <= 0:
            return
        with self._data:
            self.units_done += units
            self.units_run += units

    def abort(self, message: str) -> None:
        """Stops the run for a problem that no image can get round. The first reason is kept."""
        with self._data:
            if not self.problem:
                self.problem = message
        self.cancel.set()
        self._safe_write()

    def reason(self) -> str:
        """Why the run has to stop: the abort message or the disk problem. Empty while there is none."""
        return self.problem or self.disk_problem

    def eta_ms(self, now: float) -> int | None:
        """Time left at the speed of this run, or None while that speed is not yet known."""
        with self._data:
            return self._eta_locked(now)

    def render(self, now: float) -> str:
        """The text of status.txt at time now. The ETA line is left out while it is unknown."""
        with self._data:
            state = self._state
            if self.cancel.is_set() and state in WORKING_STATES:
                state = "cancelling"
            fields = [
                ("version", VERSION),
                ("recipe", str(self.recipe)),
                ("id", str(self.job_id)),
                ("pid", str(os.getpid())),
                ("state", state),
                ("stage", self.stage),
                ("stage_index", str(self.stage_index)),
                ("stage_count", str(self.stage_count)),
                ("done", str(self.done)),
                ("total", str(self.total)),
                ("units_done", str(self.units_done)),
                ("units_total", str(self.total_units)),
                ("elapsed_ms", str(max(0, int((now - self._started) * 1000)))),
            ]
            eta = self._eta_locked(now)
            if eta is not None:
                fields.append(("eta_ms", str(eta)))
            fields.extend(self.extra_fields())
            fields.append(("beat", str(self.beat)))
            fields.append(("failed", str(self.failed)))
            if self.error:
                fields.append(("error", self.error))
        return "".join(f"{key}={value}\n" for key, value in fields)

    def extra_fields(self) -> list[tuple[str, str]]:
        """Fields a kind of run adds to status.txt, after the ETA. Called by render with the lock held, so
        it must not take the lock itself. The package generator adds none."""
        return []

    def finish(self, state: str, error: str = "") -> None:
        """Ends the run with its final state, removes the cancel request and releases the lock."""
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=5)
        with self._data:
            self._state = state
            self.error = one_line(error)
        self._safe_write()
        with contextlib.suppress(OSError):
            (self.folder / CANCEL_FILE).unlink(missing_ok=True)
        self._folder_lock.release()

    def _eta_locked(self, now: float) -> int | None:
        """Time left in ms. The speed is the real ms per unit of this run so far, with the prior:
        (elapsed + ETA_PRIOR) / (units_run + ETA_PRIOR). Images found on disk are not work of this
        run, so they do not count. None until this run has made some progress.
        """
        if self.units_run <= 0:
            return None
        elapsed_ms = max(0.0, now - self._started) * 1000
        ms_per_unit = (elapsed_ms + ETA_PRIOR) / (self.units_run + ETA_PRIOR)
        remaining = max(0, self.total_units - self.units_done)
        return int(remaining * ms_per_unit)

    def _write(self) -> None:
        with self._writing:
            text = self.render(self._clock())
            self._publish(text)

    def _safe_write(self) -> None:
        try:
            self._write()
        except OSError as failure:
            # A status that cannot be written must not stop the run; the next beat tries again.
            if not self._warned:
                self._warned = True
                print(f"warning: could not write {STATUS_FILE}: {failure}", flush=True)

    def _publish(self, text: str) -> None:
        self.folder.mkdir(parents=True, exist_ok=True)
        self._sequence += 1
        temporary = self.folder / f"{STATUS_FILE}.{os.getpid()}.{self._sequence}.tmp"
        try:
            temporary.write_bytes(text.encode("utf-8"))
            _replace_with_retries(temporary, self.folder / STATUS_FILE)
        finally:
            with contextlib.suppress(OSError):
                temporary.unlink(missing_ok=True)

    def _watch(self) -> None:
        next_beat = self._clock() + BEAT_SECONDS
        next_disk = self._clock()
        while not self._stop.wait(POLL_SECONDS):
            now = self._clock()
            if not self.cancel.is_set() and (self.folder / CANCEL_FILE).exists():
                self.cancel.set()
                self._safe_write()
            if now >= next_disk:
                next_disk = now + DISK_SECONDS
                self.check_disk()
            if now >= next_beat:
                next_beat = now + BEAT_SECONDS
                with self._data:
                    self.beat += 1
                self._safe_write()

    def check_disk(self) -> None:
        """Sets disk_problem and cancel when the package's volume has less free space than MIN_FREE_RUN.

        Called by the beat thread every few seconds and by the run when an image fails.
        """
        if self._disk_path is None or self.disk_problem:
            return
        try:
            free = self._free_space(self._disk_path)
        except OSError:
            return
        if free < self.min_free:
            where = Path(os.path.abspath(self._disk_path)).anchor or str(self._disk_path)
            self.disk_problem = (f"Disk full: only {free // MB} MB free on {where}. The run stopped; "
                                 f"{self.kept}")
            self.cancel.set()
            self._safe_write()
