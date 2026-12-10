#!/bin/bash
# One-time setup for `pio run -e simulator-c3`, the 32-bit simulator whose
# structures have the C3's sizes (Linux/WSL, Debian or Ubuntu).
# Installs the i386 SDL2 and OpenSSL packages and builds a 32-bit wolfSSL
# into /opt/wolfssl-i386 (Ubuntu ships no i386 wolfSSL). Run as root.
set -euo pipefail
WOLFSSL_VERSION=${WOLFSSL_VERSION:-v5.6.6-stable}
PREFIX=${WOLFSSL_I386_DIR:-/opt/wolfssl-i386}

dpkg --add-architecture i386
apt-get update
apt-get install -y gcc-multilib g++-multilib autoconf automake libtool libsdl2-dev:i386 libssl-dev:i386

work=$(mktemp -d)
git clone --depth 1 -b "$WOLFSSL_VERSION" https://github.com/wolfSSL/wolfssl.git "$work/wolfssl"
cd "$work/wolfssl"
./autogen.sh
./configure --host=i686-linux-gnu CC="gcc -m32" --prefix="$PREFIX" --enable-all \
  --disable-examples --disable-crypttests --enable-static --disable-shared
make -j"$(nproc)"
make install
rm -rf "$work"
echo "Done. Build with: PLATFORMIO_BUILD_FLAGS=\"-Wno-narrowing -D__LINUX__\" pio run -e simulator-c3"
