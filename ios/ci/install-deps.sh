#!/usr/bin/env bash
# Installs the build inputs that are not committed: tools, vcpkg libraries
# and MoltenVK (needed until the Metal renderer replaces the Vulkan path).
set -euo pipefail

SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
DEPS_DIR="${DUKEX_DEPS_DIR:-${HOME}/dukex-deps}"
VCPKG_COMMIT=5cad5d02c2d9e42995c440b56e9a99a9e164fe05
MOLTENVK_VERSION=v1.4.1
MOLTENVK_SHA256=54336b90212c390ed5935c96460aed3bf651ad7d3c0f0e956586ce18e9c0b701

# Install only what the image lacks, without upgrading anything else. Meson is
# not listed: QEMU's configure uses the copy bundled in python/wheels.
export HOMEBREW_NO_AUTO_UPDATE=1
export HOMEBREW_NO_INSTALL_UPGRADE=1
export HOMEBREW_NO_INSTALL_CLEANUP=1
export HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK=1
export HOMEBREW_NO_ENV_HINTS=1

for formula in ninja pkgconf cmake autoconf autoconf-archive automake libtool; do
  if ! brew list --formula "${formula}" >/dev/null 2>&1; then
    # brew can exit non-zero for a failed post-install step even though the
    # tool works, so the check below decides whether the build can continue.
    brew install "${formula}" || echo "warning: brew reported a problem with ${formula}"
  fi
done

for tool in ninja pkg-config cmake autoconf automake glibtoolize python3; do
  printf '%s: ' "${tool}"
  "${tool}" --version | sed -n 1p || { echo "missing or broken: ${tool}" >&2; exit 1; }
done
brew list --formula autoconf-archive >/dev/null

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

# vcpkg only names a log file when a port fails. Print the errors here so they
# show up in the CI step output.
print_vcpkg_failure() {
  local log
  # The most recently written logs belong to the port that failed.
  ls -t "${DEPS_DIR}"/vcpkg/buildtrees/*/*.log 2>/dev/null | sed -n '1,3p' |
  while IFS= read -r log; do
    printf '\n===== %s: errors =====\n' "${log}"
    grep -n -E -A4 'error:|FAILED:|ERROR:|Undefined symbols' "${log}" | sed -n '1,80p' || true
    printf '===== %s: last lines =====\n' "${log}"
    tail -n 25 "${log}"
  done
}

# Overlay ports (ios/ci/ports): libepoxy without GL backends, libsamplerate
# with the unity-rate coefficient cache (port-version 2). The CI cache key
# hashes this file, so edit this comment when an overlay port changes to
# make vcpkg rebuild it instead of keeping the installed copy.
if ! "${DEPS_DIR}/vcpkg/vcpkg" install \
    --triplet arm64-ios \
    --overlay-triplets="${SOURCE_DIR}/ios/ci/triplets" \
    --overlay-ports="${SOURCE_DIR}/ios/ci/ports" \
    glib pixman libepoxy nlohmann-json libsamplerate zlib; then
  print_vcpkg_failure
  exit 1
fi

# Rust for the audio DSP JIT (ios/ci/build-dsp56300.sh), kept with the other
# dependencies so CI caches it. 1.99.1 is what dsp56300 v1.0.0 pins.
export RUSTUP_HOME="${DEPS_DIR}/rustup"
export CARGO_HOME="${DEPS_DIR}/cargo"
if [[ ! -x "${CARGO_HOME}/bin/rustup" ]]; then
  curl --proto '=https' --tlsv1.2 -fsSL https://sh.rustup.rs |
    sh -s -- -y --no-modify-path --profile minimal --default-toolchain none
fi
"${CARGO_HOME}/bin/rustup" toolchain install 1.99.1 --profile minimal \
  --target aarch64-apple-ios

if [[ ! -d "${DEPS_DIR}/MoltenVK" ]]; then
  curl -fsSL -o "${DEPS_DIR}/MoltenVK-ios.tar" \
    "https://github.com/KhronosGroup/MoltenVK/releases/download/${MOLTENVK_VERSION}/MoltenVK-ios.tar"
  echo "${MOLTENVK_SHA256}  ${DEPS_DIR}/MoltenVK-ios.tar" | shasum -a 256 -c -
  tar -xf "${DEPS_DIR}/MoltenVK-ios.tar" -C "${DEPS_DIR}"
  rm "${DEPS_DIR}/MoltenVK-ios.tar"
fi
