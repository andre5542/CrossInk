#!/usr/bin/env python3
"""Drive a real Xteink X3/X4 over its USB cable: flash, press buttons, read the
serial log, grab exact screenshots, and check heap figures.

Everything goes through the one USB-C cable the reader already has:

  * flashing uses esptool (the C3's built-in USB Serial/JTAG, no boot buttons);
  * screenshots use the firmware's existing CMD:SCREENSHOT command, which sends
    the 800x480 1-bit framebuffer, so images are pixel-exact (no camera);
  * button presses use CMD:KEY, compiled only into the `device-rig` firmware
    (`pio run -e device-rig`);
  * heap figures come from the firmware's own "[MEM]" lines (every 10 s).

An optional webcam (--camera N) photographs the panel itself, for checks the
framebuffer cannot show: ghosting, partial refresh, front light.

Install:  python3 -m pip install pyserial pillow esptool  [opencv-python pytesseract]

Usage:
  rig.py ports                                   list serial ports
  rig.py flash firmware.bin [--port P]           flash an app image to app0 and boot it
  rig.py monitor [--port P]                      print the log (Ctrl-C to stop)
  rig.py key DOWN [--hold 80] [--port P]         press one button
  rig.py shot out.png [--port P]                 save a screenshot
  rig.py run scenario.txt [--out DIR] [--port P] run a scenario (see README.md)

Scenario files are one step per line (# comments allowed):

  key DOWN            press a button (BACK CONFIRM LEFT RIGHT UP DOWN POWER)
  key POWER 1200      ...held for 1200 ms
  wait <regex> [s]    wait until a log line matches (default 30 s)
  sleep 1.5           wait a fixed time
  shot <name>         save DIR/<name>.png
  photo <name>        save DIR/<name>.jpg from the camera (needs --camera)
  expect-text <text>  OCR the last photo and require the text (needs pytesseract)
  heap-min-free N     fail if any [MEM] free figure seen so far is below N bytes
  heap-min-block N    fail if any [MEM] maxAlloc figure seen so far is below N
  reboot              hard-reset the reader through the USB Serial/JTAG
  expect-no <regex>   fail if a matching line has been logged (e.g. PANIC|OOM)

Exit status is 0 when every step passed; the log and images are in DIR.
"""

from __future__ import annotations

import argparse
import queue
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

try:
    import serial  # pyserial
    import serial.tools.list_ports
except ImportError:  # pragma: no cover - reported at run time
    serial = None

KEYS = {"BACK", "CONFIRM", "LEFT", "RIGHT", "UP", "DOWN", "POWER"}
# The simulator calls Confirm "ENTER"; accept both so scenarios can be shared.
KEY_ALIASES = {"ENTER": "CONFIRM", "SELECT": "CONFIRM"}
MEM_RE = re.compile(r"\[MEM\].*?free=(\d+).*?maxAlloc=(\d+)")
ESPRESSIF_VID = 0x303A  # the C3's USB Serial/JTAG


def find_port(explicit: str | None) -> str:
    if explicit:
        return explicit
    if serial is None:
        sys.exit("pyserial is missing: python3 -m pip install pyserial")
    ports = list(serial.tools.list_ports.comports())
    for p in ports:
        if p.vid == ESPRESSIF_VID:
            return p.device
    if len(ports) == 1:
        return ports[0].device
    sys.exit("Cannot pick a serial port; pass --port. Found: " + ", ".join(p.device for p in ports))


class Reader:
    """Background serial reader: log lines go to a queue and a file, while a
    screenshot transfer is read as raw bytes."""

    def __init__(self, port: str, log_path: Path | None = None, echo: bool = True):
        if serial is None:
            sys.exit("pyserial is missing: python3 -m pip install pyserial")
        self.ser = serial.Serial(port, 115200, timeout=0.2)
        self.lines: "queue.Queue[str]" = queue.Queue()
        self.history: list[str] = []
        self.shots: "queue.Queue[bytes]" = queue.Queue()
        self.log = open(log_path, "a", encoding="utf-8") if log_path else None
        self.echo = echo
        self.stop = False
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self) -> None:
        buf = b""
        while not self.stop:
            try:
                chunk = self.ser.read(4096)
            except serial.SerialException as exc:  # reader reset or unplugged
                self._line(f"[rig] serial error: {exc}; reopening")
                time.sleep(1.0)
                try:
                    self.ser.close()
                    self.ser.open()
                except serial.SerialException:
                    pass
                continue
            if not chunk:
                continue
            buf += chunk
            while True:
                nl = buf.find(b"\n")
                if nl == -1:
                    break
                raw = buf[:nl].rstrip(b"\r")
                if raw.startswith(b"SCREENSHOT_START:"):
                    # Raw framebuffer bytes follow the header line.
                    size = int(raw.split(b":", 1)[1])
                    rest = buf[nl + 1:]
                    while len(rest) < size and not self.stop:
                        rest += self.ser.read(size - len(rest))
                    self.shots.put(rest[:size])
                    buf = rest[size:]
                    continue
                buf = buf[nl + 1:]
                text = raw.decode("utf-8", "replace")
                if text and text != "SCREENSHOT_END":
                    self._line(text)

    def _line(self, text: str) -> None:
        stamped = time.strftime("%H:%M:%S ") + text
        if self.echo:
            print(stamped, flush=True)
        if self.log:
            self.log.write(stamped + "\n")
            self.log.flush()
        self.history.append(text)
        self.lines.put(text)

    def send(self, line: str) -> None:
        self.ser.write((line + "\n").encode())
        self.ser.flush()

    def wait(self, pattern: str, timeout: float) -> str | None:
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=max(0.05, deadline - time.time()))
            except queue.Empty:
                break
            if rx.search(line):
                return line
        return None

    def key(self, name: str, hold_ms: int = 80) -> None:
        name = KEY_ALIASES.get(name.upper(), name.upper())
        if name not in KEYS:
            raise ValueError(f"unknown key {name}; use one of {sorted(KEYS)}")
        self.send(f"CMD:KEY:{name}:{hold_ms}")
        # The device-rig firmware logs "[RIG] key NAME"; plain firmware ignores it.
        if not self.wait(rf"\[RIG\] key {name}\b", 3.0):
            raise RuntimeError("no key acknowledgement: is the device-rig firmware flashed (pio run -e device-rig)?")
        time.sleep(hold_ms / 1000.0 + 0.15)

    def screenshot(self, path: Path, rotate_portrait: bool = True) -> Path:
        from PIL import Image

        while not self.shots.empty():
            self.shots.get_nowait()
        self.send("CMD:SCREENSHOT")
        data = self.shots.get(timeout=15)
        # 800x480 1-bit, landscape panel order. Portrait UI is rotated 90 deg.
        img = Image.frombytes("1", (800, 480), data)
        if rotate_portrait:
            img = img.transpose(Image.ROTATE_270)
        path.parent.mkdir(parents=True, exist_ok=True)
        img.save(path)
        return path

    def heap_samples(self) -> list[tuple[int, int]]:
        out = []
        for line in self.history:
            m = MEM_RE.search(line)
            if m:
                out.append((int(m.group(1)), int(m.group(2))))
        return out

    def hard_reset(self) -> None:
        # USB Serial/JTAG reset: same sequence esptool uses (RTS pulse, DTR low).
        self.ser.dtr = False
        self.ser.rts = True
        time.sleep(0.1)
        self.ser.rts = False

    def close(self) -> None:
        self.stop = True
        self.thread.join(timeout=2)
        self.ser.close()
        if self.log:
            self.log.close()


def photo(camera: int, path: Path) -> Path:
    import cv2  # opencv-python

    cap = cv2.VideoCapture(camera)
    for _ in range(5):  # let exposure settle
        cap.read()
    ok, frame = cap.read()
    cap.release()
    if not ok:
        raise RuntimeError(f"camera {camera} returned no frame")
    path.parent.mkdir(parents=True, exist_ok=True)
    cv2.imwrite(str(path), frame)
    return path


def ocr(path: Path) -> str:
    import pytesseract
    from PIL import Image, ImageOps

    img = ImageOps.autocontrast(ImageOps.grayscale(Image.open(path)))
    return pytesseract.image_to_string(img)


def run_scenario(reader: Reader, scenario: Path, out: Path, camera: int | None) -> bool:
    ok = True
    last_photo: Path | None = None
    for number, raw in enumerate(scenario.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        cmd, *args = line.split(maxsplit=1)
        arg = args[0] if args else ""
        label = f"{scenario.name}:{number} {line}"
        try:
            if cmd == "key":
                parts = arg.split()
                reader.key(parts[0], int(parts[1]) if len(parts) > 1 else 80)
            elif cmd == "wait":
                m = re.match(r"(.*?)(?:\s+(\d+(?:\.\d+)?))?$", arg)
                pattern, secs = m.group(1), float(m.group(2) or 30)
                if not reader.wait(pattern, secs):
                    raise RuntimeError(f"no log line matched within {secs:g} s")
            elif cmd == "sleep":
                time.sleep(float(arg))
            elif cmd == "shot":
                print("[rig] saved", reader.screenshot(out / f"{arg}.png"))
            elif cmd == "photo":
                if camera is None:
                    raise RuntimeError("photo needs --camera")
                last_photo = photo(camera, out / f"{arg}.jpg")
            elif cmd == "expect-text":
                if not last_photo:
                    raise RuntimeError("expect-text needs a photo step first")
                text = ocr(last_photo)
                if arg.lower() not in text.lower():
                    raise RuntimeError(f"OCR did not find {arg!r} (read: {text[:120]!r})")
            elif cmd in ("heap-min-free", "heap-min-block"):
                samples = reader.heap_samples()
                if not samples:
                    raise RuntimeError("no [MEM] lines seen yet (they come every 10 s)")
                index = 0 if cmd == "heap-min-free" else 1
                low = min(s[index] for s in samples)
                if low < int(arg):
                    raise RuntimeError(f"lowest {'free' if index == 0 else 'maxAlloc'} was {low} < {arg}")
            elif cmd == "expect-no":
                rx = re.compile(arg)
                hits = [h for h in reader.history if rx.search(h)]
                if hits:
                    raise RuntimeError(f"found {hits[0]!r}")
            elif cmd == "reboot":
                reader.hard_reset()
            else:
                raise RuntimeError(f"unknown step {cmd!r}")
            print(f"[rig] PASS {label}", flush=True)
        except Exception as exc:  # noqa: BLE001 - report every step failure the same way
            ok = False
            print(f"[rig] FAIL {label}: {exc}", flush=True)
            try:
                reader.screenshot(out / f"failure-line{number}.png")
            except Exception:  # noqa: BLE001
                pass
            break
    return ok


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["ports", "flash", "monitor", "key", "shot", "run"])
    ap.add_argument("arg", nargs="?")
    ap.add_argument("--port")
    ap.add_argument("--hold", type=int, default=80)
    ap.add_argument("--out", default="rig-out")
    ap.add_argument("--camera", type=int)
    ap.add_argument("--landscape", action="store_true", help="save screenshots unrotated")
    args = ap.parse_args()

    if args.command == "ports":
        for p in serial.tools.list_ports.comports():
            tag = " (ESP32 USB Serial/JTAG)" if p.vid == ESPRESSIF_VID else ""
            print(p.device, p.description, tag)
        return 0
    port = find_port(args.port)
    if args.command == "flash":
        if not args.arg:
            sys.exit("flash needs a .bin path")
        # Clear otadata first: after an OTA update the bootloader may be
        # pointing at app1, and an image written to app0 would never run.
        # With otadata blank the bootloader starts app0 (partitions.csv).
        base = [sys.executable, "-m", "esptool", "--chip", "esp32c3", "--port", port, "--baud", "921600"]
        if subprocess.call(base + ["erase_region", "0xe000", "0x2000"]) != 0:
            return 1
        return subprocess.call(base + ["write_flash", "0x10000", args.arg])

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    reader = Reader(port, out / "serial.log", echo=args.command in ("monitor", "run"))
    try:
        if args.command == "monitor":
            while True:
                time.sleep(1)
        if args.command == "key":
            reader.key(args.arg, args.hold)
        elif args.command == "shot":
            print(reader.screenshot(Path(args.arg or "shot.png"), not args.landscape))
        elif args.command == "run":
            return 0 if run_scenario(reader, Path(args.arg), out, args.camera) else 1
    except KeyboardInterrupt:
        pass
    finally:
        reader.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
