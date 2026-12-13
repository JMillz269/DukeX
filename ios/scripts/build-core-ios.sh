#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
SOURCE_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd -P)"
BUILD_DIR="${XEMU_IOS_BUILD_DIR:-${SOURCE_DIR}/build-ios-arm64}"
IOS_DEPLOYMENT_TARGET="${IOS_DEPLOYMENT_TARGET:-16.0}"
SDK_NAME="${SDK_NAME:-iphoneos}"
VCPKG_PREFIX="${XEMU_IOS_VCPKG_PREFIX:-${VCPKG_ROOT:-}/installed/arm64-ios}"
XEMU_IOS_COROUTINE_BACKEND="${XEMU_IOS_COROUTINE_BACKEND:-sigaltstack}"

for path in "${SOURCE_DIR}" "${BUILD_DIR}"; do
  case "${path}" in
    *[[:space:]:]*)
      printf 'xemu configure rejects spaces or colons in source/build paths.\n' >&2
      printf 'Source: %s\nBuild:  %s\n' "${SOURCE_DIR}" "${BUILD_DIR}" >&2
      exit 1
      ;;
  esac
done

if [[ -z "${VCPKG_PREFIX}" || ! -d "${VCPKG_PREFIX}" ]]; then
  printf 'Missing arm64-ios vcpkg prefix. Set XEMU_IOS_VCPKG_PREFIX or VCPKG_ROOT.\n' >&2
  exit 1
fi

SDKROOT="$(xcrun --sdk "${SDK_NAME}" --show-sdk-path)"
CLANG="$(xcrun --sdk "${SDK_NAME}" --find clang)"
CLANGXX="$(xcrun --sdk "${SDK_NAME}" --find clang++)"
AR="$(xcrun --sdk "${SDK_NAME}" --find ar)"
RANLIB="$(xcrun --sdk "${SDK_NAME}" --find ranlib)"
NM="$(xcrun --sdk "${SDK_NAME}" --find nm)"
STRIP="$(xcrun --sdk "${SDK_NAME}" --find strip)"
PKG_CONFIG="${PKG_CONFIG:-pkg-config}"
TARGET="arm64-apple-ios${IOS_DEPLOYMENT_TARGET}"
COMMON_FLAGS=(
  "-target" "${TARGET}"
  "-isysroot" "${SDKROOT}"
  "-miphoneos-version-min=${IOS_DEPLOYMENT_TARGET}"
  # DukeX requires A14 or newer, so tune for it (includes LSE atomics).
  "-mcpu=apple-a14"
  "-DXBOX"
)
COMMON_LDFLAGS=(
  "${COMMON_FLAGS[@]}"
  "-framework" "CoreFoundation"
)
EXTRA_CONFIGURE_ARGS=()
if [[ -n "${XEMU_IOS_CONFIGURE_ARGS:-}" ]]; then
  read -r -a EXTRA_CONFIGURE_ARGS <<< "${XEMU_IOS_CONFIGURE_ARGS}"
fi
read -r -a NINJA_TARGETS <<< "${XEMU_IOS_NINJA_TARGETS:-qemu-system-i386 libxemu-ios-core.dylib}"

export PKG_CONFIG_LIBDIR="${VCPKG_PREFIX}/lib/pkgconfig:${VCPKG_PREFIX}/debug/lib/pkgconfig"
export PKG_CONFIG_PATH="${PKG_CONFIG_LIBDIR}"
export PKG_CONFIG_SYSROOT_DIR="/"
export AR RANLIB NM STRIP PKG_CONFIG

mkdir -p "${BUILD_DIR}"

# Meson only knows this target as "darwin" and passes that on to CMake, which
# would build SDL and the other CMake subprojects as macOS software. Name the
# real platform so they use the iOS SDK, UIKit and the iOS drivers.
CMAKE_MACHINE_FILE="${BUILD_DIR}/ios-cmake.ini"
cat > "${CMAKE_MACHINE_FILE}" <<EOF
[cmake]
CMAKE_SYSTEM_NAME = 'iOS'
CMAKE_OSX_SYSROOT = '${SDKROOT}'
CMAKE_OSX_ARCHITECTURES = 'arm64'
CMAKE_OSX_DEPLOYMENT_TARGET = '${IOS_DEPLOYMENT_TARGET}'
CMAKE_MACOSX_BUNDLE = 'OFF'
EOF
export XEMU_MESON_EXTRA_MACHINE_FILE="${CMAKE_MACHINE_FILE}"

cd "${BUILD_DIR}"

"${SOURCE_DIR}/configure" \
  --cross-prefix= \
  --cc="${CLANG}" \
  --cxx="${CLANGXX}" \
  --objcc="${CLANG}" \
  --host-cc=cc \
  --target-list=i386-softmmu \
  --enable-system \
  --enable-tcg \
  --disable-tcg-interpreter \
  --disable-rust \
  --disable-docs \
  --disable-tools \
  --disable-guest-agent \
  --disable-plugins \
  --disable-bsd-user \
  --disable-linux-user \
  --disable-werror \
  --enable-slirp \
  --disable-slirp-smbd \
  --disable-capstone \
  --disable-coreaudio \
  --disable-sdl-image \
  --enable-fdt=internal \
  --enable-sdl \
  --enable-opengl \
  --enable-pixman \
  -Db_lto=true \
  -Db_lto_mode=thin \
  --audio-drv-list= \
  --with-coroutine="${XEMU_IOS_COROUTINE_BACKEND}" \
  --extra-cflags="${COMMON_FLAGS[*]}" \
  --extra-cxxflags="${COMMON_FLAGS[*]}" \
  --extra-objcflags="${COMMON_FLAGS[*]}" \
  --extra-ldflags="${COMMON_LDFLAGS[*]}" \
  "${EXTRA_CONFIGURE_ARGS[@]+"${EXTRA_CONFIGURE_ARGS[@]}"}"

ninja -C "${BUILD_DIR}" "${NINJA_TARGETS[@]}" "$@"
