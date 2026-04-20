#!/usr/bin/env bash
# setup.sh — One-time setup for Docksmith
#
# What this script does:
#   1. Checks prerequisites (g++, make, curl)
#   2. Builds the docksmith binary
#   3. Downloads Alpine 3.18 minirootfs (requires internet, one-time only)
#   4. Imports it into ~/.docksmith/ as the "alpine:3.18" base image
#
# After this, all operations work fully offline.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BINARY="${SCRIPT_DIR}/docksmith"

ALPINE_VERSION="3.18.0"
ALPINE_ARCH="x86_64"
ALPINE_URL="https://dl-cdn.alpinelinux.org/alpine/v3.18/releases/${ALPINE_ARCH}/alpine-minirootfs-${ALPINE_VERSION}-${ALPINE_ARCH}.tar.gz"
ALPINE_TAR="/tmp/alpine-minirootfs-${ALPINE_VERSION}.tar.gz"

echo "==> Checking prerequisites..."
for tool in g++ make curl; do
    if ! command -v "$tool" &>/dev/null; then
        echo "    MISSING: $tool"
        echo "    Install with: sudo apt install build-essential curl"
        exit 1
    fi
    echo "    OK: $tool"
done

# Check for unprivileged user namespaces (needed for rootless containers)
if [ -f /proc/sys/kernel/unprivileged_userns_clone ]; then
    val=$(cat /proc/sys/kernel/unprivileged_userns_clone)
    if [ "$val" != "1" ]; then
        echo ""
        echo "WARNING: Unprivileged user namespaces are disabled."
        echo "  Enable with: sudo sysctl -w kernel.unprivileged_userns_clone=1"
        echo "  Or run docksmith as root."
        echo ""
    fi
fi

echo ""
echo "==> Building docksmith binary..."
cd "${SCRIPT_DIR}"
make clean
make
echo "    OK: ${BINARY}"

echo ""
echo "==> Creating state directories..."
mkdir -p ~/.docksmith/{images,layers,cache}
echo "    OK: ~/.docksmith/"

echo ""
if [ -f "${ALPINE_TAR}" ]; then
    echo "==> Alpine tarball already cached: ${ALPINE_TAR}"
else
    echo "==> Downloading Alpine ${ALPINE_VERSION} minirootfs..."
    echo "    URL: ${ALPINE_URL}"
    curl --fail --location --progress-bar -o "${ALPINE_TAR}" "${ALPINE_URL}"
    echo "    OK: ${ALPINE_TAR}"
fi

echo ""
echo "==> Importing Alpine ${ALPINE_VERSION} into Docksmith..."
"${BINARY}" import alpine:3.18 "${ALPINE_TAR}"

echo ""
echo "==> Verifying..."
"${BINARY}" images

echo ""
echo "========================================"
echo "  Setup complete! Everything is offline from here."
echo "========================================"
echo ""
echo "Quick start:"
echo "  cd ${SCRIPT_DIR}/sample"
echo "  ${BINARY} build -t myapp:latest .          # cold build"
echo "  ${BINARY} build -t myapp:latest .          # warm build (all CACHE HIT)"
echo "  ${BINARY} run myapp:latest                 # run container"
echo "  ${BINARY} run -e GREETING=Howdy myapp:latest  # env override"
echo ""
