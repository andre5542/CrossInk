#pragma once

// Test hooks for the simulator regression suite (tools/regression/).
// Compiled only into simulator builds; every hook is a no-op unless the
// matching environment variable is set, so a normal simulator run is unchanged.
//
//   CROSSINK_SIM_SCREEN_TEXT=1   print "[SCREEN] a | b | c" after each refresh:
//                                the strings drawn since the last clear.
//   CROSSINK_SIM_CONTROL=<dir>   the input thread consumes command files
//                                (<dir>/*.cmd, oldest name first): a button
//                                (DOWN, ENTER:700, ...), SLEEP, QUIT or
//                                SHOT:<path> (the last shown frame as PGM).
//   CROSSINK_SIM_CRASH_TRACE=1   print a backtrace on SIGSEGV/SIGABRT/SIGBUS/SIGFPE.

#if defined(SIMULATOR)

#include <cstddef>
#include <cstdint>

// Called by GfxRenderer.
void simTestScreenText(const char* text);
void simTestScreenCleared();
void simTestFrameShown(const uint8_t* frame, uint16_t panelWidth, uint16_t panelHeight, int orientation);

extern "C" {
// Called by the simulator library's input pump (patched in by
// scripts/simulator_test_hooks.py). Copies the next command into buf and
// returns true, or returns false when there is none.
bool simTestNextCommand(char* buf, size_t size);
// Writes the last frame shown on the panel as a PGM file.
void simTestWriteShot(const char* path);
}

#endif
