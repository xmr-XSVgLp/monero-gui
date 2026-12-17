#!/usr/bin/env bash
# Builds this fork (xmr-XSVgLp/monero-gui, branch safe7-matrix) on Debian 13 / Ubuntu 24.04+.
# Run it from the root of the clone:
#   bash compilar-linux.sh           full build (first time, or after updating the system)
#   bash compilar-linux.sh rapido    quick rebuild after changing QML, images or styles
# Then, to copy it to other PCs: bash empaquetar-linux.sh
# Dependencies, once (needs root):
#   sudo apt install build-essential cmake ninja-build pkg-config git curl python3 \
#     qt6-base-dev qt6-declarative-dev qt6-multimedia-dev qt6-svg-dev qt6-websockets-dev \
#     qml6-module-qtquick-controls qml6-module-qtquick-dialogs qml6-module-qtquick-layouts \
#     qml6-module-qtquick-window qml6-module-qt-labs-platform qml6-module-qtmultimedia \
#     qml6-module-qtquick-shapes qml6-module-qtquick-effects qml6-module-qtcore qml6-module-qtqml-models \
#     libboost-all-dev libssl-dev libzmq3-dev libunbound-dev libsodium-dev libhidapi-dev \
#     libusb-1.0-0-dev libprotobuf-dev protobuf-compiler libpgm-dev libnorm-dev \
#     libgcrypt20-dev libexpat1-dev libreadline-dev libqrencode-dev tor i2pd
# monero v0.18 needs Boost < 1.87 (Debian 13 ships 1.83) and protobuf 21 or older.
set -euo pipefail

[ -f CMakeLists.txt ] && [ -d monero ] || { echo "Run this from the monero-gui folder"; exit 1; }
WORK="$(pwd -P)"
# wallet2.cpp and the QML cache need ~2 GB per job: limit jobs to the memory
MEM_GB="$(awk '/MemAvailable/ {print int($2/1024/1024)}' /proc/meminfo)"
JOBS="$(nproc)"; [ "$JOBS" -gt $((MEM_GB / 2)) ] && JOBS=$((MEM_GB / 2)); [ "$JOBS" -ge 1 ] || JOBS=1

if [ "${1:-}" = "rapido" ]; then
  [ -f build/release/CMakeCache.txt ] || { echo "No previous build: run 'bash compilar-linux.sh' first"; exit 1; }
  pkill -x monero-wallet-gui || true
  cmake --build build/release -j "$JOBS"
  exec build/release/bin/monero-wallet-gui
fi

git submodule update --init --recursive

echo "==> Building the Nym client (Rust, pinned toolchain inside build/)"
bash "$WORK/external/nym-client/build.sh"

echo "==> Building the GUI and monerod with $JOBS jobs (this takes a while)"
cmake -S . -B build/release -G Ninja \
  -D CMAKE_BUILD_TYPE=Release \
  -D ARCH=x86-64 \
  -D USE_DEVICE_TREZOR=ON
pkill -x monero-wallet-gui || true
cmake --build build/release -j "$JOBS"

echo
echo "Done: build/release/bin/monero-wallet-gui"
echo "Trezor over USB as a normal user needs the udev rules once (see 51-trezor.rules in the package)."
echo "Next time, after changing QML, images or styles: bash compilar-linux.sh rapido"
echo "To copy it to other PCs: bash empaquetar-linux.sh"
