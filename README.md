# DNG SDK for modern CMake

This is a fork of Adobe's DNG SDK, set up to be used with modern CMake.
Source files are unchanged, other than leaving `XMP_StaticBuild` for the XMP package to define (`src/dng_xmp_sdk.cpp`).

Designed primarily for use with [vcpkg](https://github.com/microsoft/vcpkg). Should build successfully on Windows, macOS, iOS, Android,and Emscripten.

Currently synced to DNG SDK version 1.7.1 build 2835 (December 8, 2026)

Requires the following libraries:
- Adobe XMP ([modern CMake fork here](https://github.com/developandfix/xmp)) and its dependencies Expat and Zlib
- JpegXL and its dependencies Brotli, Hwy, and Lcms2
