#!/usr/bin/env bash
# Installs the build inputs that are not committed: tools, vcpkg libraries
# and MoltenVK (needed until the Metal renderer replaces the Vulkan path).
set -euo pipefail

SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
DEPS_DIR="${DUKEX_DEPS_DIR:-${HOME}/dukex-deps}"
VCPKG_COMMIT=5cad5d02c2d9e42995c440b56e9a99a9e164fe05
MOLTENVK_VERSION=v1.4.1
MOLTENVK_SHA256=54336b90212c390ed5935c96460aed3bf651ad7d3c0f0e956586ce18e9c0b701

HOMEBREW_NO_AUTO_UPDATE=1 brew install \
  meson ninja pkgconf cmake autoconf autoconf-archive automake libtool

mkdir -p "${DEPS_DIR}"

if [[ ! -d "${DEPS_DIR}/venv" ]]; then
  python3 -m venv "${DEPS_DIR}/venv"
fi
"${DEPS_DIR}/venv/bin/pip" install --quiet pyyaml distlib

if [[ ! -d "${DEPS_DIR}/vcpkg/.git" ]]; then
  git init -q "${DEPS_DIR}/vcpkg"
  git -C "${DEPS_DIR}/vcpkg" remote add origin https://github.com/microsoft/vcpkg.git
fi
# Full history: vcpkg reads it to resolve port versions.
git -C "${DEPS_DIR}/vcpkg" fetch -q origin "${VCPKG_COMMIT}"
git -C "${DEPS_DIR}/vcpkg" checkout -q "${VCPKG_COMMIT}"
"${DEPS_DIR}/vcpkg/bootstrap-vcpkg.sh" -disableMetrics

"${DEPS_DIR}/vcpkg/vcpkg" install \
  --triplet arm64-ios \
  --overlay-triplets="${SOURCE_DIR}/ios/ci/triplets" \
  --overlay-ports="${SOURCE_DIR}/ios/ci/ports" \
  glib pixman libepoxy nlohmann-json libpcap libsamplerate zlib

if [[ ! -d "${DEPS_DIR}/MoltenVK" ]]; then
  curl -fsSL -o "${DEPS_DIR}/MoltenVK-ios.tar" \
    "https://github.com/KhronosGroup/MoltenVK/releases/download/${MOLTENVK_VERSION}/MoltenVK-ios.tar"
  echo "${MOLTENVK_SHA256}  ${DEPS_DIR}/MoltenVK-ios.tar" | shasum -a 256 -c -
  tar -xf "${DEPS_DIR}/MoltenVK-ios.tar" -C "${DEPS_DIR}"
  rm "${DEPS_DIR}/MoltenVK-ios.tar"
fi
