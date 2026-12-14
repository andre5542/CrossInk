#!/usr/bin/env python3
"""CrossInk regression suite: scripted end-to-end flows in the simulator.

Each scenario in tools/regression/scenarios/*.scn boots a fresh simulator (an
empty SD card, X3/X4 heap and network limits on), drives it with button
presses while it watches the serial log and the text on screen, and fails on:

  * a step that does not happen in time (hang, "Loading" that never ends);
  * a crash, an abort, a device-level out-of-memory, or a sanitizer report;
  * free heap or largest block below the scenario's floor;
  * a screenshot that differs from its saved reference image;
  * a "Loading..." screen that stays up longer than --loading-limit seconds;
  * a screen-not / expect-no pattern (e.g. a dialog listing "OK | OK").

Usage (from the CrossInk repo root, after `pio run -e simulator`):

  python3 tools/regression/run.py                    # every gate scenario
  python3 tools/regression/run.py storyteller-300    # one scenario (name or glob)
  python3 tools/regression/run.py --tag all          # include slow/network scenarios
  python3 tools/regression/run.py --update-references  # accept current screenshots

Output goes to regression-out/ (or --out): report.md, report.html, and one
folder per scenario with serial.log (the full simulator serial output),
screenshots, reference diffs and, on a crash, a symbolized backtrace.

Scenario files are one step per line ("#" starts a comment). The steps the
device rig (tools/device-rig/rig.py) also knows run on a real reader as well:

  key DOWN [hold-ms] [xN] press a button (N times): BACK ENTER LEFT RIGHT UP DOWN POWER
  wait <regex> [s]       wait until a serial log line matches (default 30 s)
  sleep <s>              wait a fixed time
  shot <name>            screenshot; compared with reference/<scenario>/<name>.png
  heap-min-free <bytes>  lowest free heap seen so far must be at least this
  heap-min-block <bytes> lowest largest-free-block seen so far must be at least this
  expect-no <regex>      no log line so far may match

Simulator-only steps (the rig skips them):

  log <regex> [s]        like wait, but a line logged at any time since boot counts
  screen <regex> [s]     wait until the text on screen matches (default 30 s)
  screen-not <regex>     the text on screen now must not match
  deep-sleep             put the reader to sleep (wake it with `key`)
  quit                   end the run (also done after the last step)

Header lines, before the first step:

  @tags gate slow network      gate scenarios run by default and in CI
  @timeout 300                 the whole scenario's limit in seconds (default 240)
  @storyteller <mock args>     start scripts/mock_storyteller_server.py (fixture books
                               from test/epubs) and link the reader to it
  @auto-sync <triggers>        with @storyteller: the account's automatic sync triggers
                               (1 open, 2 close, 4 wake, 8 sleep; add them up), and
                               the open test network saved as a known network
  @opds                        with @storyteller: add the mock server to the OPDS server
                               list as a plain catalog (OPDS Browser, live, not the demo)
  @library-grid <count>        put <count> fixture books on the card, all in recent books,
                               with the library showing them as a grid
  @reader-book <fixture.epub>  put one fixture book on the card as the only recent book
  @settings <json object>      merge these values into the reader's settings file
  @wifi                        offer one open Wi-Fi network
  @ota-fixture                 serve GitHub-shaped release feeds for Check for Updates
  @env KEY=VALUE               extra simulator environment
  @known-issue <text>          a failure is reported as XFAIL and does not fail the gate
  @smoke <args>                instead of steps: run scripts/run_simulator_smoke_test.py
"""

from __future__ import annotations

import argparse
import fnmatch
import html
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
SCENARIOS = HERE / "scenarios"
REFERENCES = HERE / "reference"
FIXTURE_BOOKS = ROOT / "test" / "epubs"

# Log lines that mean the firmware died or would have died on the device.
FATAL_PATTERNS = [
    r"\[CRASH\]",
    r"\[SIMHEAP\].*(failed|could not be satisfied)",
    r"std::bad_alloc",
    r"terminating due to uncaught exception",
    r"Assertion .* failed",
    r"AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer",
    r"stack overflow|Stack canary",
    r"Guru Meditation|abort\(\) was called",
]
MEM_RE = re.compile(r"\[MEM\].*?heap free=(\d+).*?maxAlloc=(\d+)")
LOW_WATER_RE = re.compile(r"\[SIMHEAP\] low-water: free=(\d+) largest=(\d+)")
SCREEN_PREFIX = "[SCREEN] "
LOADING_RE = re.compile(r"\bLoading\b", re.IGNORECASE)
# A dialog that lists the same button twice in a row ("Deleted 5 books. | OK | OK").
DUPLICATE_BUTTON_RE = re.compile(r"(?:^| \| )(OK|Cancel|Delete|Yes|No|Done|Retry|Close|Keep|Stop)( \| \1)+(?: \||$)")


class StepFailure(Exception):
    pass


# --------------------------------------------------------------------------
# Simulator process


class Simulator:
    """One simulator process: its serial log, screen text and control folder."""

    def __init__(self, program: Path, workdir: Path, env: dict, log_path: Path, loading_limit: float):
        self.ctl = workdir / "ctl"
        self.ctl.mkdir(parents=True, exist_ok=True)
        self.lines: list[str] = []
        self.screens: list[tuple[float, str]] = []  # (time, text)
        self.cond = threading.Condition()
        self.seq = 0
        self.loading_limit = loading_limit
        self.health_checks = True  # off while taking the failure screenshot
        self.log = log_path.open("w", encoding="utf-8", errors="replace")
        self.started = time.monotonic()
        env = dict(env)
        env["CROSSINK_SIM_CONTROL"] = str(self.ctl)
        self.proc = subprocess.Popen(
            [str(program)], cwd=workdir, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self) -> None:
        assert self.proc.stdout is not None
        for raw in self.proc.stdout:
            line = raw.decode("utf-8", "replace").rstrip("\n")
            stamp = time.monotonic() - self.started
            self.log.write(f"{stamp:9.3f} {line}\n")
            self.log.flush()
            with self.cond:
                self.lines.append(line)
                if line.startswith(SCREEN_PREFIX):
                    self.screens.append((time.monotonic(), line[len(SCREEN_PREFIX):]))
                self.cond.notify_all()
        with self.cond:
            self.cond.notify_all()

    # -- state ------------------------------------------------------------
    @property
    def alive(self) -> bool:
        return self.proc.poll() is None

    @property
    def screen(self) -> str:
        with self.cond:
            return self.screens[-1][1] if self.screens else ""

    def check_health(self) -> None:
        """Raise if the firmware crashed, ran out of heap or sat on Loading."""
        if not self.health_checks:
            return
        with self.cond:
            for line in self.lines[-400:]:
                for pattern in FATAL_PATTERNS:
                    if re.search(pattern, line):
                        raise StepFailure(f"fatal log line: {line.strip()[:200]}")
            if self.screens:
                dup = DUPLICATE_BUTTON_RE.search(self.screens[-1][1])
                if dup:
                    raise StepFailure(f"a dialog shows the {dup.group(1)!r} button twice: {self.screens[-1][1][-160:]!r}")
            if self.screens and self.loading_limit > 0:
                since, text = self.screens[-1]
                if LOADING_RE.search(text) and time.monotonic() - since > self.loading_limit:
                    raise StepFailure(
                        f"stuck on a Loading screen for more than {self.loading_limit:g} s: {text[:160]!r}")

    # -- input ------------------------------------------------------------
    def send(self, command: str) -> None:
        self.seq += 1
        tmp = self.ctl / f"{self.seq:08d}.tmp"
        tmp.write_text(command + "\n")
        tmp.rename(self.ctl / f"{self.seq:08d}.cmd")
        # The firmware takes one command per input poll; wait until it is gone
        # so that two presses never land in the same frame.
        deadline = time.monotonic() + 10
        while (self.ctl / f"{self.seq:08d}.cmd").exists():
            if not self.alive:
                raise StepFailure("the simulator exited")
            if time.monotonic() > deadline:
                raise StepFailure(f"the firmware did not take input {command!r} within 10 s (input loop blocked?)")
            time.sleep(0.01)

    def key(self, name: str, hold_ms: int = 80) -> None:
        name = {"CONFIRM": "ENTER", "SELECT": "ENTER"}.get(name.upper(), name.upper())
        self.send(f"{name}:{hold_ms}")
        # Let the press finish and the firmware react before the next step.
        time.sleep(hold_ms / 1000 + 0.35)

    # -- waiting ----------------------------------------------------------
    def wait_for(self, predicate, timeout: float, what: str) -> None:
        deadline = time.monotonic() + timeout
        with self.cond:
            while True:
                if predicate():
                    return
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                if not self.alive and not self.reader.is_alive():
                    raise StepFailure(f"the simulator exited (status {self.proc.returncode}) while waiting for {what}")
                self.cond.wait(min(remaining, 0.5))
                self.cond.release()
                try:
                    self.check_health()
                finally:
                    self.cond.acquire()
        raise StepFailure(f"timed out after {timeout:g} s waiting for {what}; screen: {self.screen[:200]!r}")

    def wait_log(self, pattern: str, timeout: float, start: int) -> None:
        rx = re.compile(pattern)
        self.wait_for(lambda: any(rx.search(line) for line in self.lines[start:]), timeout, f"log /{pattern}/")

    def wait_screen(self, pattern: str, timeout: float) -> None:
        rx = re.compile(pattern)
        self.wait_for(lambda: bool(self.screens) and rx.search(self.screens[-1][1]) is not None, timeout,
                      f"screen /{pattern}/")

    def settle(self, quiet: float = 0.8, timeout: float = 15) -> None:
        """Wait until no new screen has been drawn for `quiet` seconds."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.cond:
                last = self.screens[-1][0] if self.screens else self.started
            if time.monotonic() - last >= quiet:
                return
            time.sleep(0.1)

    def shot(self, path: Path) -> Path:
        from PIL import Image

        self.settle()
        pgm = path.with_suffix(".pgm")
        mark = len(self.lines)
        self.send(f"SHOT:{pgm}")
        self.wait_log(re.escape(f"[SIMTEST] shot {pgm}"), 10, mark)
        header = pgm.read_bytes()[:64].decode("latin-1")
        orientation = int(re.search(r"# orientation (\d+)", header).group(1))
        img = Image.open(pgm)
        # GfxRenderer::Orientation: Portrait, LandscapeClockwise, PortraitInverted, LandscapeCounterClockwise
        rotate = {0: Image.ROTATE_270, 1: Image.ROTATE_180, 2: Image.ROTATE_90}.get(orientation)
        if rotate is not None:
            img = img.transpose(rotate)
        img.convert("L").save(path)
        pgm.unlink()
        return path

    def heap_lows(self) -> tuple[int | None, int | None]:
        free = block = None
        with self.cond:
            for line in self.lines:
                m = LOW_WATER_RE.search(line) or MEM_RE.search(line)
                if m:
                    f, b = int(m.group(1)), int(m.group(2))
                    free = f if free is None else min(free, f)
                    block = b if block is None else min(block, b)
        return free, block

    def stop(self) -> None:
        if self.alive:
            try:
                self.send("QUIT")
            except StepFailure:
                pass
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()
        self.reader.join(timeout=5)
        self.log.close()


# --------------------------------------------------------------------------
# Scenario parsing


@dataclass
class Scenario:
    path: Path
    name: str
    tags: set = field(default_factory=set)
    timeout: float = 240
    storyteller: list | None = None
    wifi: bool = False
    auto_sync: int = 0
    ota_fixture: bool = False
    env: dict = field(default_factory=dict)
    known_issue: str = ""
    opds: bool = False
    library_grid: int = 0
    reader_book: str = ""
    settings: dict = field(default_factory=dict)
    smoke: list | None = None
    steps: list = field(default_factory=list)  # (line number, text)


def load_scenario(path: Path) -> Scenario:
    sc = Scenario(path=path, name=path.stem)
    for number, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split(" #", 1)[0].strip() if not raw.lstrip().startswith("#") else ""
        if not line:
            continue
        if line.startswith("@"):
            head, _, rest = line[1:].partition(" ")
            rest = rest.strip()
            if head == "tags":
                sc.tags = set(rest.split())
            elif head == "timeout":
                sc.timeout = float(rest)
            elif head == "storyteller":
                sc.storyteller = rest.split()
                sc.wifi = True
            elif head == "auto-sync":
                sc.auto_sync = int(rest)
            elif head == "opds":
                sc.opds = True
            elif head == "library-grid":
                sc.library_grid = int(rest)
            elif head == "reader-book":
                sc.reader_book = rest
            elif head == "settings":
                sc.settings.update(json.loads(rest))
            elif head == "wifi":
                sc.wifi = True
            elif head == "ota-fixture":
                sc.ota_fixture = True
                sc.wifi = True
            elif head == "env":
                k, _, v = rest.partition("=")
                sc.env[k.strip()] = v.strip()
            elif head == "known-issue":
                sc.known_issue = rest
            elif head == "smoke":
                sc.smoke = rest.split()
            else:
                raise ValueError(f"{path.name}:{number}: unknown header @{head}")
        else:
            sc.steps.append((number, line))
    return sc


# --------------------------------------------------------------------------
# Fixtures


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_storyteller(args: list, work: Path, out: Path):
    books = work / "storyteller-books"
    books.mkdir()
    # A handful of real, small EPUBs; big catalogs come from --virtual/--collection.
    for i, src in enumerate(sorted(FIXTURE_BOOKS.glob("test_*.epub"))[:6]):
        title = src.stem.replace("test_", "").replace("_", " ").title()
        shutil.copy2(src, books / f"{title} - Fixture Author.epub")
    port = free_port()
    log = (out / "storyteller-server.log").open("w")
    proc = subprocess.Popen(
        [sys.executable, str(ROOT / "scripts" / "mock_storyteller_server.py"), "--books", str(books),
         "--port", str(port), *args],
        stdout=log, stderr=subprocess.STDOUT,
    )
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.5).close()
            break
        except OSError:
            time.sleep(0.2)
    else:
        proc.kill()
        raise StepFailure("mock Storyteller server did not start")
    return proc, f"http://127.0.0.1:{port}"


def seed_storyteller_account(sd: Path, base_url: str, auto_sync: int = 0) -> None:
    path = sd / ".crosspoint" / "koreader.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    account = {"cfgVersion": 3, "username": "reader", "password": "secret", "serverUrl": base_url, "serverType": 3}
    if auto_sync:
        account["autoSyncTriggers"] = auto_sync
        # Automatic sync only uses a network the reader already knows.
        (path.parent / "wifi.json").write_text(json.dumps({
            "lastConnectedSsid": "regression-wifi",
            "credentials": [{"ssid": "regression-wifi", "password_obf": ""}],
        }))
    path.write_text(json.dumps(account))


def seed_library_grid(sd: Path, count: int) -> None:
    """`count` fixture books on the card, all in recent books, with the library
    showing recent books as a grid."""
    books = sd / "Books"
    books.mkdir(parents=True, exist_ok=True)
    sources = sorted(FIXTURE_BOOKS.glob("test_*.epub"))
    recent = []
    for i in range(count):
        src = sources[i % len(sources)]
        name = f"Grid Book {i + 1:02d}.epub"
        shutil.copy2(src, books / name)
        recent.append({"path": f"/Books/{name}", "title": f"Grid Book {i + 1:02d}", "author": "Fixture Author",
                       "coverBmpPath": "", "coverState": 0})
    state = sd / ".crosspoint"
    state.mkdir(parents=True, exist_ok=True)
    (state / "recent.json").write_text(json.dumps({"books": recent}))
    (state / "crossink-settings.json").write_text(json.dumps({"recentBooksView": 1, "librarySortMethod": 4}))


def seed_reader_book(sd: Path, fixture: str) -> None:
    """One fixture book on the card as the only recent book, so Home opens on it."""
    books = sd / "Books"
    books.mkdir(parents=True, exist_ok=True)
    shutil.copy2(FIXTURE_BOOKS / fixture, books / fixture)
    state = sd / ".crosspoint"
    state.mkdir(parents=True, exist_ok=True)
    title = Path(fixture).stem
    (state / "recent.json").write_text(json.dumps({"books": [
        {"path": f"/Books/{fixture}", "title": title, "author": "Fixture Author", "coverBmpPath": "",
         "coverState": 0}]}))


def merge_settings(sd: Path, values: dict) -> None:
    """Add `values` to the reader's settings file."""
    path = sd / ".crosspoint" / "crossink-settings.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    current = json.loads(path.read_text()) if path.exists() else {}
    current.update(values)
    path.write_text(json.dumps(current))


def seed_opds_catalog(sd: Path, base_url: str) -> None:
    """The mock server's OPDS feed as the reader's only OPDS server."""
    path = sd / ".crosspoint" / "opds.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    server = {"name": "Mock OPDS", "url": base_url + "/opds/v1", "username": "reader", "password": "secret"}
    path.write_text(json.dumps({"servers": [server]}))


# --------------------------------------------------------------------------
# Screenshots


def compare_shot(actual: Path, reference: Path, diff_path: Path, tolerance: float) -> tuple[bool, str]:
    from PIL import Image, ImageChops

    if not reference.exists():
        return False, "no reference image (run with --update-references to accept it)"
    a = Image.open(actual).convert("L")
    b = Image.open(reference).convert("L")
    if a.size != b.size:
        return False, f"size {a.size} differs from reference {b.size}"
    diff = ImageChops.difference(a, b).point(lambda v: 255 if v > 64 else 0)
    changed = sum(1 for v in diff.getdata() if v)
    share = changed / (a.size[0] * a.size[1])
    if changed == 0:
        return True, "identical"
    # Red where pixels changed, over a faded copy of the reference.
    overlay = Image.merge("RGB", (b.point(lambda v: 160 + v // 3),) * 3)
    red = Image.new("RGB", a.size, (220, 0, 0))
    overlay.paste(red, mask=diff)
    overlay.save(diff_path)
    ok = share <= tolerance
    return ok, f"{changed} pixels differ ({share:.3%}, tolerance {tolerance:.3%})"


# --------------------------------------------------------------------------
# Running


@dataclass
class Result:
    name: str
    status: str  # PASS FAIL XFAIL XPASS
    seconds: float
    detail: str = ""
    shots: list = field(default_factory=list)  # (name, actual, reference, diff, ok, note)
    heap: tuple = (None, None)
    known_issue: str = ""


def base_env(args, sd: Path) -> dict:
    env = os.environ.copy()
    env.update({
        "CROSSPOINT_SIM_SD": str(sd),
        "CROSSINK_SIM_SCREEN_TEXT": "1",
        "CROSSINK_SIM_CRASH_TRACE": "1",
        "CROSSPOINT_SIM_DEVICE_LIMITS": "1",
        "CROSSPOINT_SIM_HEAP_LOG": "1",
        # Real HTTP to the fixture servers, not the built-in demo catalog.
        "CROSSINK_SIM_LIVE_OPDS": "1",
        "SDL_VIDEODRIVER": env.get("SDL_VIDEODRIVER", "dummy"),
    })
    if args.no_device_limits:
        env["CROSSPOINT_SIM_DEVICE_LIMITS"] = "0"
    return env


def symbolize(program: Path, log: Path, out: Path) -> None:
    """Turn the [CRASH] backtrace addresses into function names and lines."""
    text = log.read_text(errors="replace")
    if "[CRASH]" not in text or not shutil.which("addr2line"):
        return
    # PIE offsets of the firmware's own frames: "program(+0x5610db)".
    offsets = re.findall(r"program\(\+(0x[0-9a-f]+)\)", text.split("[CRASH]", 1)[1])
    if not offsets:
        return
    proc = subprocess.run(["addr2line", "-C", "-f", "-p", "-e", str(program), *offsets],
                          capture_output=True, text=True)
    (out / "crash-backtrace.txt").write_text(proc.stdout)


def run_steps(sim: Simulator, sc: Scenario, out: Path, result: Result, args) -> None:
    mark = 0
    for number, line in sc.steps:
        cmd, _, arg = line.partition(" ")
        arg = arg.strip()
        label = f"{sc.path.name}:{number} {line}"
        sim.check_health()
        if not sim.alive:
            raise StepFailure(f"{label}: the simulator exited (status {sim.proc.returncode})")
        try:
            if cmd == "key":
                parts = arg.split()
                repeat = int(parts.pop()[1:]) if parts[-1].startswith("x") else 1
                mark = len(sim.lines)
                for _ in range(repeat):
                    sim.key(parts[0], int(parts[1]) if len(parts) > 1 else 80)
            elif cmd in ("wait", "log", "screen"):
                m = re.match(r"(.*?)(?:\s+(\d+(?:\.\d+)?))?$", arg)
                pattern, secs = m.group(1), float(m.group(2) or 30)
                if cmd in ("wait", "log"):
                    sim.wait_log(pattern, secs, mark if cmd == "wait" else 0)
                else:
                    sim.wait_screen(pattern, secs)
            elif cmd == "screen-not":
                sim.settle()
                if re.search(arg, sim.screen):
                    raise StepFailure(f"screen matches /{arg}/: {sim.screen[:200]!r}")
            elif cmd == "sleep":
                deadline = time.monotonic() + float(arg)
                while time.monotonic() < deadline:
                    sim.check_health()
                    time.sleep(0.2)
            elif cmd == "shot":
                actual = sim.shot(out / f"{arg}.png")
                reference = REFERENCES / sc.name / f"{arg}.png"
                if args.update_references:
                    reference.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(actual, reference)
                    result.shots.append((arg, actual, reference, None, True, "reference updated"))
                else:
                    diff = out / f"{arg}.diff.png"
                    ok, note = compare_shot(actual, reference, diff, args.pixel_tolerance)
                    result.shots.append((arg, actual, reference, diff if diff.exists() else None, ok, note))
                    if not ok:
                        raise StepFailure(f"screenshot {arg}: {note}")
            elif cmd in ("heap-min-free", "heap-min-block"):
                free, block = sim.heap_lows()
                low = free if cmd == "heap-min-free" else block
                if low is None:
                    raise StepFailure("no heap figures in the log (is CROSSPOINT_SIM_HEAP_LOG on?)")
                if low < int(arg):
                    raise StepFailure(f"lowest {'free heap' if cmd == 'heap-min-free' else 'largest block'} "
                                      f"was {low} B, floor is {arg} B")
            elif cmd == "expect-no":
                hits = [h for h in sim.lines if re.search(arg, h)]
                if hits:
                    raise StepFailure(f"log has {hits[0].strip()[:200]!r}")
            elif cmd == "deep-sleep":
                mark = len(sim.lines)
                sim.send("SLEEP")
                time.sleep(0.5)
            elif cmd == "quit":
                break
            else:
                raise StepFailure(f"unknown step {cmd!r}")
        except StepFailure as exc:
            raise StepFailure(f"{label}: {exc}") from None
        if args.verbose:
            print(f"    ok {label}", flush=True)


def run_scenario(sc: Scenario, args, program: Path, out_root: Path) -> Result:
    out = out_root / sc.name
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    started = time.monotonic()
    result = Result(sc.name, "PASS", 0, known_issue=sc.known_issue)
    if sc.smoke is not None:
        cmd = [sys.executable, str(ROOT / "scripts" / "run_simulator_smoke_test.py"), "--no-build", "--env", args.env,
               *sc.smoke]
        smoke_env = dict(os.environ, SDL_VIDEODRIVER=os.environ.get("SDL_VIDEODRIVER", "dummy"))
        with (out / "serial.log").open("w") as log:
            proc = subprocess.run(cmd, cwd=ROOT, env=smoke_env, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=sc.timeout + 60)
        if proc.returncode != 0:
            tail = (out / "serial.log").read_text(errors="replace").strip().splitlines()[-3:]
            result.status, result.detail = "FAIL", f"smoke test exited {proc.returncode}: " + " / ".join(tail)
    else:
        work = Path(tempfile.mkdtemp(prefix=f"crossink-reg-{sc.name}-"))
        sd = work / "sd"
        sd.mkdir()
        env = base_env(args, sd)
        env.update(sc.env)
        helpers = []
        sim = None
        try:
            if sc.library_grid:
                seed_library_grid(sd, sc.library_grid)
            if sc.reader_book:
                seed_reader_book(sd, sc.reader_book)
            if sc.settings:
                merge_settings(sd, sc.settings)
            if sc.wifi:
                env.setdefault("CROSSPOINT_SIM_WIFI_NETWORKS", "regression-wifi:-40:open")
            if sc.storyteller is not None:
                server, base = start_storyteller(sc.storyteller, work, out)
                helpers.append(server)
                seed_storyteller_account(sd, base, sc.auto_sync)
                if sc.opds:
                    seed_opds_catalog(sd, base)
                    env["CROSSINK_SIM_LIVE_OPDS"] = "1"
            if sc.ota_fixture:
                sys.path.insert(0, str(ROOT / "scripts"))
                from run_simulator_smoke_test import start_ota_fixture_server

                ota, base = start_ota_fixture_server(work)
                helpers.append(ota)
                env["CROSSINK_SIM_OTA_STABLE_URL"] = base + "/releases/latest"
                env["CROSSINK_SIM_OTA_NIGHTLY_URL"] = base + "/releases?per_page=10"
            sim = Simulator(program, work, env, out / "serial.log", args.loading_limit)
            watchdog = threading.Timer(sc.timeout, lambda: os.killpg(sim.proc.pid, signal.SIGKILL))
            watchdog.start()
            try:
                run_steps(sim, sc, out, result, args)
                time.sleep(0.5)
                sim.check_health()
            finally:
                watchdog.cancel()
            if time.monotonic() - started > sc.timeout:
                raise StepFailure(f"scenario took longer than its {sc.timeout:g} s limit")
        except StepFailure as exc:
            result.status, result.detail = "FAIL", str(exc)
            if sim is not None and sim.alive:
                sim.health_checks = False
                try:
                    sim.shot(out / "failure.png")
                except Exception:  # noqa: BLE001 - best effort
                    pass
        except Exception as exc:  # noqa: BLE001 - a runner bug must not hide the other scenarios
            result.status, result.detail = "FAIL", f"runner error: {exc!r}"
        finally:
            if sim is not None:
                result.heap = sim.heap_lows()
                sim.stop()
                if sim.proc.returncode not in (0, None) and result.status == "PASS":
                    result.status, result.detail = "FAIL", f"simulator exited with status {sim.proc.returncode}"
            for helper in helpers:
                if hasattr(helper, "shutdown"):
                    helper.shutdown()
                else:
                    helper.terminate()
                    try:
                        helper.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        helper.kill()
            shutil.rmtree(work, ignore_errors=True)
        symbolize(program, out / "serial.log", out)
    if sc.known_issue:
        result.status = {"FAIL": "XFAIL", "PASS": "XPASS"}[result.status]
    result.seconds = time.monotonic() - started
    return result


# --------------------------------------------------------------------------
# Reports


def write_reports(results: list[Result], out: Path, args) -> None:
    def fmt_heap(h):
        free, block = h
        return "-" if free is None else f"{free // 1024} KB / {block // 1024} KB"

    lines = ["# CrossInk regression suite", "",
             f"Commit: `{git_describe()}` · simulator env: `{args.env}` · "
             f"device limits: {'off' if args.no_device_limits else 'X3/X4'}", "",
             "| Scenario | Result | Time | Lowest free / largest block | Detail |",
             "| --- | --- | --- | --- | --- |"]
    for r in results:
        detail = r.detail or ""
        if r.known_issue:
            detail = f"known issue: {r.known_issue}. {detail}"
        lines.append(f"| {r.name} | {r.status} | {r.seconds:.0f} s | {fmt_heap(r.heap)} | "
                     f"{detail.replace('|', '/')[:300]} |")
    (out / "report.md").write_text("\n".join(lines) + "\n")

    rows = []
    for r in results:
        cells = []
        for name, actual, reference, diff, ok, note in r.shots:
            rel = lambda p: os.path.relpath(p, out) if p else ""  # noqa: E731
            imgs = f'<img src="{html.escape(rel(actual))}" title="actual">'
            if reference.exists() and not args.update_references:
                imgs = f'<img src="{html.escape(os.path.relpath(reference, out))}" title="reference">' + imgs
            if diff:
                imgs += f'<img src="{html.escape(rel(diff))}" title="diff">'
            cells.append(f'<figure class="{"ok" if ok else "bad"}"><figcaption>{html.escape(name)}: '
                         f'{html.escape(note)}</figcaption>{imgs}</figure>')
        failure = out / r.name / "failure.png"
        if failure.exists():
            cells.append(f'<figure class="bad"><figcaption>screen at failure</figcaption>'
                         f'<img src="{html.escape(os.path.relpath(failure, out))}"></figure>')
        rows.append(f'<section><h2 class="{r.status.lower()}">{html.escape(r.name)}: {r.status}</h2>'
                    f'<p>{html.escape(r.detail)}</p><p><a href="{html.escape(r.name)}/serial.log">serial.log</a>'
                    f'</p>{"".join(cells)}</section>')
    (out / "report.html").write_text(
        "<!DOCTYPE html><meta charset=utf-8><title>CrossInk regression suite</title><style>"
        "body{font-family:system-ui,sans-serif;margin:2rem;max-width:1400px}img{width:240px;border:1px solid #999;"
        "margin:2px;image-rendering:pixelated}figure{display:inline-block;vertical-align:top;margin:.5rem}"
        "figcaption{font-size:.8rem;max-width:740px}.bad figcaption,h2.fail{color:#b00}h2.pass{color:#060}"
        "h2.xfail{color:#a60}</style><h1>CrossInk regression suite</h1>"
        f"<p>{html.escape(git_describe())}</p>" + "".join(rows))


def git_describe() -> str:
    try:
        return subprocess.run(["git", "describe", "--always", "--dirty"], cwd=ROOT, capture_output=True,
                              text=True).stdout.strip()
    except OSError:
        return "?"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("scenarios", nargs="*", help="scenario names or globs (default: every scenario with --tag)")
    parser.add_argument("--tag", default="gate", help="run scenarios with this tag; 'all' runs every scenario")
    parser.add_argument("--env", default="simulator", help="PlatformIO simulator environment (default: simulator)")
    parser.add_argument("--build", action="store_true", help="build the simulator first")
    parser.add_argument("--out", default=str(ROOT / "regression-out"))
    parser.add_argument("--update-references", action="store_true", help="save screenshots as the new references")
    parser.add_argument("--pixel-tolerance", type=float, default=0.0005,
                        help="share of pixels a screenshot may differ by (default 0.05%%)")
    parser.add_argument("--loading-limit", type=float, default=45,
                        help="seconds a Loading screen may stay up before the run fails (0: off)")
    parser.add_argument("--no-device-limits", action="store_true", help="turn the X3/X4 heap model off")
    parser.add_argument("--list", action="store_true", help="list scenarios and exit")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    scenarios = [load_scenario(p) for p in sorted(SCENARIOS.glob("*.scn"))]
    if args.scenarios:
        scenarios = [s for s in scenarios if any(fnmatch.fnmatch(s.name, pat) for pat in args.scenarios)]
    elif args.tag != "all":
        scenarios = [s for s in scenarios if args.tag in s.tags]
    if args.list:
        for s in scenarios:
            print(f"{s.name:32} {' '.join(sorted(s.tags)):24} {s.known_issue}")
        return 0
    if not scenarios:
        print("No scenarios selected", file=sys.stderr)
        return 2

    if args.build:
        proc = subprocess.run(["pio", "run", "-e", args.env], cwd=ROOT)
        if proc.returncode:
            return proc.returncode
    build_dir = Path(os.environ.get("PLATFORMIO_BUILD_DIR", ROOT / ".pio" / "build"))
    program = build_dir / args.env / "program"
    if not program.exists():
        print(f"{program} not found; run `pio run -e {args.env}` first", file=sys.stderr)
        return 2
    libdeps = ROOT / ".pio" / "libdeps" / args.env / "simulator" / "src" / "HalGPIO.cpp"
    if libdeps.exists() and "crossink-sim-test-hooks" not in libdeps.read_text(errors="replace"):
        print("The simulator was built without the regression control channel "
              "(scripts/simulator_test_hooks.py did not patch HalGPIO.cpp); rebuild it.", file=sys.stderr)
        return 2

    out = Path(args.out).resolve()  # the simulator runs in its own folder
    out.mkdir(parents=True, exist_ok=True)
    results = []
    for sc in scenarios:
        print(f"[regression] {sc.name} ...", flush=True)
        r = run_scenario(sc, args, program, out)
        results.append(r)
        print(f"[regression] {sc.name}: {r.status} ({r.seconds:.0f} s) {r.detail}", flush=True)
    write_reports(results, out, args)
    failed = [r for r in results if r.status == "FAIL"]
    print(f"\n{len(results) - len(failed)}/{len(results)} scenarios passed or are known issues; "
          f"report: {out / 'report.md'} and {out / 'report.html'}")
    for r in results:
        if r.status == "XPASS":
            print(f"  {r.name} passes now: remove its @known-issue line")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
