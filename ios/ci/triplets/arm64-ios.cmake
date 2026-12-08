set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME iOS)
set(VCPKG_OSX_DEPLOYMENT_TARGET 16.0)
set(VCPKG_BUILD_TYPE release)
# The static libintl calls CoreFoundation, but glib does not ask for that
# framework on iOS, so its executables fail to link without this.
set(VCPKG_LINKER_FLAGS "-Wl,-framework,CoreFoundation")
