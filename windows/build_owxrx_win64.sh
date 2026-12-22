#!/bin/bash
# Build owxrx.exe (Windows 64-bit) and its DLLs on Linux / WSL (Ubuntu 24.04)
# with MinGW-w64, from the Ubuntu source packages of libusb 1.0.27,
# rtl-sdr 2.0.1 (osmocom, with RTL-SDR Blog V4 support) and airspyone-host 1.0.10.
#
#   sudo apt install mingw-w64 cmake pkg-config make dpkg-dev
#   (deb-src entries enabled in /etc/apt/sources.list.d/ubuntu.sources)
#   windows/build_owxrx_win64.sh
#
# Result: windows/bin/owxrx.exe + librtlsdr.dll, libusb-1.0.dll, libairspy.dll,
# libwinpthread-1.dll (+ windows/bin-tests/owx_*_test.exe with --tests; they need
# libwinpthread-1.dll from windows/bin next to them). The PyInstaller build
# (build_windows.ps1) packs windows/bin into the program folder's bin\.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$HERE")"
WORK="${OWX_WIN_WORK:-$ROOT/build/win64-deps}"
PREFIX="$WORK/prefix"
TESTS=OFF; [ "${1:-}" = "--tests" ] && TESTS=ON
mkdir -p "$WORK/src" "$PREFIX"
cd "$WORK/src"

if [ ! -f "$PREFIX/bin/libusb-1.0.dll" ]; then
    apt-get source -q --download-only libusb-1.0
    rm -rf libusb && mkdir libusb && tar xjf libusb-1.0_*.orig.tar.bz2 -C libusb --strip-components=1
    (cd libusb && ./configure -q --host=x86_64-w64-mingw32 --prefix="$PREFIX" --enable-shared --disable-static \
        && make -s -j"$(nproc)" && make -s install)
fi
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
CM=(-DCMAKE_TOOLCHAIN_FILE="$HERE/mingw-w64.cmake" -DOWX_WIN_PREFIX="$PREFIX" -DCMAKE_INSTALL_PREFIX="$PREFIX"
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_SHARED_LINKER_FLAGS="-L$PREFIX/lib" -DCMAKE_EXE_LINKER_FLAGS="-L$PREFIX/lib")
if [ ! -f "$PREFIX/bin/librtlsdr.dll" ]; then
    apt-get source -q --download-only rtl-sdr
    rm -rf rtl && mkdir rtl && tar xJf rtl-sdr_*.orig.tar.xz -C rtl --strip-components=1
    cmake -S rtl -B rtl/b "${CM[@]}" -DDETACH_KERNEL_DRIVER=OFF >/dev/null
    cmake --build rtl/b -j"$(nproc)" >/dev/null && cmake --install rtl/b >/dev/null
fi
if [ ! -f "$PREFIX/bin/libairspy.dll" ]; then
    apt-get source -q --download-only airspyone-host
    rm -rf airspy && mkdir airspy && tar xJf airspyone-host_*.orig.tar.xz -C airspy --strip-components=1
    cmake -S airspy -B airspy/b "${CM[@]}" -DLIBUSB_INCLUDE_DIR="$PREFIX/include/libusb-1.0" \
        -DLIBUSB_LIBRARIES="$PREFIX/lib/libusb-1.0.dll.a" >/dev/null
    cmake --build airspy/b -j"$(nproc)" >/dev/null && cmake --install airspy/b >/dev/null
fi

cmake -S "$ROOT/native/owxrx" -B "$WORK/owxrx" "${CM[@]}" -DOWX_TESTS=$TESTS >/dev/null
cmake --build "$WORK/owxrx" -j"$(nproc)"
mkdir -p "$HERE/bin"
cp "$WORK/owxrx/owxrx.exe" "$PREFIX/bin/librtlsdr.dll" "$PREFIX/bin/libusb-1.0.dll" "$PREFIX/bin/libairspy.dll" \
   /usr/x86_64-w64-mingw32/lib/libwinpthread-1.dll "$HERE/bin/"
if [ "$TESTS" = ON ]; then mkdir -p "$HERE/bin-tests" && cp "$WORK"/owxrx/owx_*_test.exe "$HERE/bin-tests/"; fi
x86_64-w64-mingw32-strip "$HERE"/bin/*.exe "$HERE"/bin/*.dll; [ -d "$HERE/bin-tests" ] && x86_64-w64-mingw32-strip "$HERE"/bin-tests/*.exe || true
ls -la "$HERE/bin"
