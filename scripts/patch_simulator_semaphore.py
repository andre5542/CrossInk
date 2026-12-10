"""
PlatformIO pre-build script: make the simulator's xSemaphoreTake() honour a
zero timeout.

The simulator library's FreeRTOS shim ignores ticksToWait and always blocks.
On the device, xSemaphoreTake(mutex, 0) returns at once when another task
holds the mutex. Code that relies on that (the Storyteller list's cover
fetch, which must not wait for a book download) froze the simulated screen
for a whole download, so simulator runs showed a hang the device doesn't
have and hid what the device does. With this patch a zero wait is a
try-lock; every other wait still blocks, as before.

Idempotent: the edit is skipped when the marker is already present.
"""

try:
    Import("env")  # noqa: F821 (SCons-injected global)
except NameError:
    env = None
import os

MARKER = "crossink: zero-timeout try-lock"
OLD = """inline bool xSemaphoreTake(SemaphoreHandle_t sem, uint32_t /*ticksToWait*/) {
  if (!sem)
    return true;
  sem->mtx.lock();"""
NEW = """inline bool xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticksToWait) {
  if (!sem)
    return true;
  // %s: as on FreeRTOS, a zero wait never blocks.
  if (ticksToWait == 0) {
    if (!sem->mtx.try_lock())
      return false;
  } else {
    sem->mtx.lock();
  }""" % MARKER


def patch(libdeps_dir):
    path = os.path.join(libdeps_dir, "simulator", "src", "freertos", "semphr.h")
    if not os.path.exists(path):
        return
    with open(path) as f:
        text = f.read()
    if MARKER in text:
        return
    if OLD not in text:
        print("patch_simulator_semaphore: xSemaphoreTake not found as expected; left unchanged")
        return
    with open(path, "w") as f:
        f.write(text.replace(OLD, NEW))
    print("patch_simulator_semaphore: zero-timeout xSemaphoreTake is now a try-lock")


if env is not None:
    patch(os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV")))
