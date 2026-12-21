#!/usr/bin/env bash
set -euo pipefail

# Build carplay_gadget.ko out-of-tree against Android 6.12 GKI headers/build tree.
# Target device kernel:
#   6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k
#   Android clang 19.0.1 (r536225), LLD 19.0.1, ARCH=arm64, LLVM=1
#
# Usage:
#   KDIR=/path/to/android16-6.12-out CLANG_BIN=/path/to/clang-r536225/bin ./build-kmod.sh

KDIR="${KDIR:-}"
if [[ -z "$KDIR" || ! -d "$KDIR" ]]; then
  echo "ERROR: Set KDIR to a prepared android16-6.12 kernel build directory." >&2
  exit 1
fi

if [[ -n "${CLANG_BIN:-}" ]]; then
  export PATH="${CLANG_BIN}:${PATH}"
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
make -C "$KDIR" M="$SCRIPT_DIR" ARCH=arm64 LLVM=1 LLVM_IAS=1 CROSS_COMPILE=aarch64-linux-gnu- modules
ls -lh "$SCRIPT_DIR/carplay_gadget.ko"
