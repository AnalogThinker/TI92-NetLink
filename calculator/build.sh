#!/usr/bin/env bash
set -euo pipefail

# TI92-NetLink calculator application
# GCC4TI / TI-92 Plus / AMS 2.09
# Optimized for executable size

cd "$(dirname "$0")"

if ! command -v tigcc >/dev/null 2>&1; then
    echo "ERROR: GCC4TI (tigcc) not found in PATH."
    exit 1
fi

echo "Building TI92-NetLink calculator application..."

tigcc -Os netlink.c

if [ ! -f netlink.9xz ]; then
    echo "ERROR: netlink.9xz was not generated."
    exit 1
fi

echo
echo "Build successful!"
echo "Output: $(pwd)/netlink.9xz"
stat -c 'Executable size: %s bytes' netlink.9xz
