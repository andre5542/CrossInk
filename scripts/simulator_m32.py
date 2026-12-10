"""
PlatformIO pre-build script for env:simulator-c3: link the 32-bit simulator.

build_flags reach the compiler only; the linker also needs -m32, and the
32-bit wolfSSL lives outside the system library path (see
scripts/setup_simulator_c3.sh).
"""
Import("env")  # noqa: F821 (SCons-injected global)
import os

WOLFSSL_I386 = os.environ.get("WOLFSSL_I386_DIR", "/opt/wolfssl-i386")
env.Append(LINKFLAGS=["-m32", "-L" + os.path.join(WOLFSSL_I386, "lib")])
