"""Let the regression suite drive a running simulator (tools/regression/).

PlatformIO pre-script for the simulator environments. The simulator library's
input pump only plays a schedule fixed at start (CROSSPOINT_SIM_INPUT_SCRIPT).
This patches its HalGPIO.cpp so that, while running, it also takes commands
from src/simulator/SimTestHooks.cpp (CROSSINK_SIM_CONTROL): a test can then
wait for what the firmware logs or shows before pressing the next button,
the way a person does, instead of guessing timings.

The patch is a no-op at run time unless CROSSINK_SIM_CONTROL is set. If the
anchor moves in a new simulator release, the build prints a warning and the
suite reports "control channel missing" instead of driving blind.
"""

import os

try:
    Import("env")  # noqa: F821 - provided by PlatformIO
except NameError:  # pragma: no cover - imported outside PlatformIO
    env = None

MARKER = "crossink-sim-test-hooks"

CONTROL = r'''
// %s: commands from the regression suite (src/simulator/SimTestHooks.cpp).
extern "C" bool simTestNextCommand(char *buf, size_t size);
extern "C" void simTestWriteShot(const char *path);

void queueControlCommands(unsigned long now) {
  char command[512];
  while (simTestNextCommand(command, sizeof(command))) {
    const std::string item(command);
    if (item.rfind("SHOT:", 0) == 0) {
      simTestWriteShot(item.c_str() + 5);
      continue;
    }
    const size_t colon = item.find(':');
    const std::string key = uppercase(item.substr(0, colon));
    const unsigned long holdMs =
        colon == std::string::npos
            ? 80
            : std::strtoul(item.substr(colon + 1).c_str(), nullptr, 10);
    if (key == "QUIT") {
      syntheticEvents.push_back({now, SyntheticAction::Quit});
    } else if (key == "S" || key == "SLEEP") {
      syntheticEvents.push_back({now, SyntheticAction::Sleep});
    } else if (key == "HOME") {
      syntheticEvents.push_back({now, SyntheticAction::HomeDown});
      syntheticEvents.push_back({now + holdMs, SyntheticAction::HomeUp});
    } else {
      const int button = namedButton(key);
      if (button < 0) {
        std::printf("[SIMTEST] unknown command %%s\n", command);
        std::fflush(stdout);
        continue;
      }
      syntheticEvents.push_back({now, SyntheticAction::KeyDown, button});
      syntheticEvents.push_back({now + holdMs, SyntheticAction::KeyUp, button});
    }
  }
}

void processSyntheticEvents() {''' % MARKER

PATCHES = [
    ("\nvoid processSyntheticEvents() {", CONTROL),
    (
        "  initializeSyntheticEvents();\n  const unsigned long now = millis();\n",
        "  initializeSyntheticEvents();\n  const unsigned long now = millis();\n  queueControlCommands(now);\n",
    ),
]


def patch_library(libdeps_dir):
    path = os.path.join(libdeps_dir, "simulator", "src", "HalGPIO.cpp")
    if not os.path.exists(path):
        print("simulator_test_hooks: HalGPIO.cpp missing; control channel not added")
        return
    with open(path) as f:
        text = f.read()
    if MARKER in text:
        return
    for anchor, _ in PATCHES:
        if text.count(anchor) != 1:
            print("simulator_test_hooks: anchor not found once in HalGPIO.cpp; control channel not added:\n  %r"
                  % anchor[:70])
            return
    for anchor, replacement in PATCHES:
        text = text.replace(anchor, replacement)
    with open(path, "w") as f:
        f.write(text)
    print("simulator_test_hooks: patched HalGPIO.cpp (regression suite control channel)")


if env is not None:
    patch_library(os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV")))
