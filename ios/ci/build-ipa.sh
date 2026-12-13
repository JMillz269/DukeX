#!/usr/bin/env bash
# Builds the core and the app, then packages an unsigned IPA for sideloading.
set -euo pipefail

SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
DEPS_DIR="${DUKEX_DEPS_DIR:-${HOME}/dukex-deps}"
MVK="${DEPS_DIR}/MoltenVK/MoltenVK"
OUT="${SOURCE_DIR}/build-artifacts"
DERIVED="${SOURCE_DIR}/build-ios-xcode-ci"

export PATH="${DEPS_DIR}/venv/bin:${PATH}"
export VCPKG_ROOT="${DEPS_DIR}/vcpkg"
export MOLTENVK_ROOT="${MVK}"

"${SOURCE_DIR}/ios/ci/build-dsp56300.sh"
"${SOURCE_DIR}/ios/scripts/build-core-ios.sh"

xcodebuild \
  -project "${SOURCE_DIR}/ios/DukeX/DukeX.xcodeproj" \
  -scheme DukeX \
  -configuration Release \
  -destination "generic/platform=iOS" \
  -derivedDataPath "${DERIVED}" \
  CODE_SIGNING_ALLOWED=NO \
  MOLTENVK_FRAMEWORK="${MVK}/dynamic/MoltenVK.xcframework/ios-arm64/MoltenVK.framework" \
  build

rm -rf "${OUT}"
mkdir -p "${OUT}/Payload"
ditto "${DERIVED}/Build/Products/Release-iphoneos/DukeX.app" "${OUT}/Payload/DukeX.app"
(cd "${OUT}" && zip -qry DukeX-unsigned.ipa Payload && rm -rf Payload)
