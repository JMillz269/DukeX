#!/usr/bin/env bash
# Builds the audio DSP JIT (dsp56300) for iOS, with our patches: it runs from
# the app's dual-mapped JIT memory, and compiles faster code. Output: build-ios-dsp56300/.
# Needs the Rust toolchain that install-deps.sh sets up.
set -euo pipefail

SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
DEPS_DIR="${DUKEX_DEPS_DIR:-${HOME}/dukex-deps}"
# v1.0.0: xemu pins 0.1.3; 1.0.0 only adds to its C API and translates to
# noticeably faster code
DSP_TAG=v1.0.0
DSP_COMMIT=aab3649
CHECKOUT="${DEPS_DIR}/dsp56300-src"
OUT="${SOURCE_DIR}/build-ios-dsp56300"

export RUSTUP_HOME="${RUSTUP_HOME:-${DEPS_DIR}/rustup}"
export CARGO_HOME="${CARGO_HOME:-${DEPS_DIR}/cargo}"
export PATH="${CARGO_HOME}/bin:${PATH}"

if [[ ! -d "${CHECKOUT}/.git" ]]; then
  git clone -q --depth 1 --branch "${DSP_TAG}" \
    https://github.com/xemu-project/dsp56300.git "${CHECKOUT}"
fi
[[ "$(git -C "${CHECKOUT}" rev-parse HEAD)" == "${DSP_COMMIT}"* ]] || {
  echo "dsp56300 checkout is not ${DSP_COMMIT}" >&2
  exit 1
}
# Start from clean sources so an edited patch applies; cargo's target/ stays.
git -C "${CHECKOUT}" checkout -q -- .
git -C "${CHECKOUT}" clean -qfd -e target
# Then: compile blocks for the arithmetic mode they are entered in, optimize, and
# make loops, address updates, branches and flags cheap
for patch in ios-jit known-mode optimize loop-end loops paths flags; do
  git -C "${CHECKOUT}" apply "${SOURCE_DIR}/ios/ci/patches/dsp56300-${patch}.patch"
done

# Link-time optimization across the library's crates.
export CARGO_PROFILE_RELEASE_LTO=fat
export CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1

# Run from the checkout so rustup uses the version its rust-toolchain.toml pins,
# and add the iOS standard library to that version.
(cd "${CHECKOUT}" &&
  rustup target add aarch64-apple-ios &&
  IPHONEOS_DEPLOYMENT_TARGET="${IOS_DEPLOYMENT_TARGET:-16.0}" \
  cargo build --release --locked --target aarch64-apple-ios \
    -p dsp56300-emu-ffi --no-default-features)

rm -rf "${OUT}"
mkdir -p "${OUT}/lib" "${OUT}/include"
cp "${CHECKOUT}/target/aarch64-apple-ios/release/libdsp56300_emu_ffi.a" "${OUT}/lib/"
cp "${CHECKOUT}/crates/emu-ffi/include/dsp56300.h" "${OUT}/include/"
