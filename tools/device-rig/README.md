# Live X3/X4 test rig (laptop + USB)

Automated tests on a real Xteink X3 or X4, run from a laptop. The reader is
plugged in with its normal USB-C data cable; nothing is opened or soldered.

## What already exists (and is reused)

| Need | Existing tool | Notes |
| --- | --- | --- |
| Flash firmware | `esptool` / `pio run -t upload` | The ESP32-C3's built-in USB Serial/JTAG resets into the bootloader by itself; no button combo. |
| Back up the stock flash | `esptool read_flash` | Do this once before anything else (see Setup). |
| Read logs | Firmware serial log, `scripts/debugging_monitor.py` | Logs include `[MEM]` heap lines every 10 s. |
| Exact screenshots | Firmware `CMD:SCREENSHOT` | Sends the 800x480 1-bit framebuffer, so a camera is not needed to see what the firmware drew. |
| Push/pull files | Firmware USB file transfer | Already used by the CrossInk desktop flows. |
| Test framework | [pytest-embedded](https://docs.espressif.com/projects/pytest-embedded/en/latest/) | Espressif's hardware-in-the-loop framework (serial `expect`, flashing). `rig.py` is small enough to start with; its `Reader` class can be wrapped in a pytest fixture later. |
| Camera + OCR | OpenCV + Tesseract | Only for checks the framebuffer cannot show (ghosting, partial refresh artefacts, front light). |

The only missing piece was pressing buttons. The `device-rig` firmware build
adds one serial command, `CMD:KEY:<BUTTON>[:<holdMs>]`, which feeds a press
through the same input path as a finger (`HalGPIO::update`). It is compiled
only into `pio run -e device-rig`; release and OTA firmware do not have it.

## Parts

| Part | Required | Approx. cost |
| --- | --- | --- |
| Laptop (macOS, Linux or Windows) with Python 3.10+ | yes | - |
| USB-C **data** cable (not charge-only) | yes | $5 |
| Phone/laptop stand to hold the reader | optional | $10 |
| USB webcam (1080p, manual focus is best) on a gooseneck or copy stand, pointing straight down | optional | $25-40 |
| Small LED panel or desk lamp at an angle (no glare on the panel) | optional, with camera | $15 |
| Servo or 5 V push solenoid + small USB board (Arduino/ESP32) + relay/driver | optional, see Limits | $15 |

## Setup (once)

```bash
python3 -m pip install pyserial pillow esptool platformio
# optional camera checks: python3 -m pip install opencv-python pytesseract  (+ install the tesseract program)

cd CrossInk
python3 tools/device-rig/rig.py ports            # the reader shows as "ESP32 USB Serial/JTAG"

# Back up the reader's whole 16 MB flash first (a few minutes):
python3 -m esptool --chip esp32c3 --port <PORT> read_flash 0x0 0x1000000 x3-backup.bin

pio run -e device-rig                            # rig firmware: normal build + CMD:KEY
python3 tools/device-rig/rig.py flash .pio/build/device-rig/firmware.bin
```

`rig.py flash` clears the OTA selector before writing app0, so the new build
boots even if the last OTA update ran from app1. To go back to normal
firmware, install an update over OTA as usual or flash a release `.bin` the
same way.

On Linux, add yourself to the `dialout` group (or `uucp` on Arch) to open the
port without sudo. On Windows the port is `COMx`.

## Running tests

```bash
python3 tools/device-rig/rig.py monitor                    # live log
python3 tools/device-rig/rig.py key DOWN                   # one press
python3 tools/device-rig/rig.py shot home.png              # exact screenshot
python3 tools/device-rig/rig.py run tools/device-rig/scenarios/smoke.txt --out rig-out
python3 tools/device-rig/rig.py run tools/device-rig/scenarios/smoke.txt --camera 0 --out rig-out
```

A scenario is a text file with one step per line: `key`, `wait <regex>`,
`sleep`, `shot`, `photo`, `expect-text`, `heap-min-free`, `heap-min-block`,
`expect-no <regex>` and `reboot` (details at the top of `rig.py`). A failed step
saves `failure-lineN.png`, stops, and the run exits with status 1. Each run
keeps `serial.log` and the images in the `--out` folder.

Key names match the simulator's input script (`ENTER` is accepted for
`CONFIRM`), so a key sequence worked out in the simulator can be replayed on
the reader.

## Heap calibration for the simulator

The simulator now enforces the X3's heap by default (see
`docs/simulator-device-limits.md`). Its figures come from public X3/X4 logs
and this firmware's memory map. To fit them to your reader:

```bash
python3 tools/device-rig/rig.py run tools/device-rig/scenarios/calibrate.txt --out rig-out
python3 tools/device-rig/calibrate_heap.py rig-out/serial.log --sim .pio/build/simulator/program
CROSSPOINT_SIM_DEVICE_PROFILE=simulator-device-profile.env pio run -e simulator -t run_simulator
```

## What can be automated

| Check | How | Automated? |
| --- | --- | --- |
| Flash a build | `rig.py flash` | Yes |
| Boot to home, no crash | `wait \[MEM\] Boot`, `expect-no PANIC\|abort\|Guru` | Yes |
| Navigate menus, open a book, page turns | `key` steps | Yes |
| What is on screen | `shot` (exact framebuffer) | Yes, compare against a saved PNG |
| Heap floors during a flow | `heap-min-free`, `heap-min-block` | Yes |
| Wi-Fi, Storyteller download, sync, OTA check | `key` steps + `wait` on log lines | Yes, against a real or mock server on the laptop |
| The panel really shows it (ghosting, refresh) | `photo` + `expect-text` | Yes, with a camera; OCR is approximate |
| Physical buttons, power-button wake from deep sleep | servo/solenoid | Only with the optional pusher |
| Battery drain, sleep current | USB power meter | Manual |

## Limits and risks

- **Deep sleep.** The C3's USB serial port disappears while the reader sleeps,
  so a serial command cannot wake it. `rig.py` reopens the port when it comes
  back, but something has to press Power. Either keep runs short of the sleep
  timeout (set "Sleep after" to its longest value), or add a servo/solenoid on
  the power button.
- **Serial presses skip the button hardware.** `CMD:KEY` enters at
  `HalGPIO::update`, after the resistor ladder and ADC sampling, so bugs in
  button decoding or debounce need a physical pusher.
- **Log interleaving.** A log line printed by another task during a screenshot
  transfer can corrupt that one image; take the screenshot again.
- **Flashing.** Back up first. Interrupted flashing is recoverable over the
  same USB port (the ROM bootloader cannot be overwritten). The partition
  table is not touched.
- **Camera.** Glare and focus are the usual problems: use a fixed stand,
  diffuse light at an angle, and photograph after a full refresh.
- **Battery.** The reader charges during long runs; that is fine, but battery
  readings during a run are not meaningful.
