#!/bin/bash
# Build a release Qt 5.15 (qtbase + macdeployqt) that runs on macOS 10.15+, universal arm64+x86_64,
# with no Homebrew dependencies. Result: third_party/qt5-mac (pass as QT_DIR / CMAKE_PREFIX_PATH).
#
#   tools/build_qt_mac.sh          # ~1 h on an M1
#
# Expects the qtbase and qttools 5.15.19 sources extracted under third_party/qt5-src (see third_party/README.md).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER=5.15.19
SRC="$ROOT/third_party/qt5-src/qtbase-everywhere-src-$VER"
BUILD="$ROOT/third_party/qt5-build"
PREFIX="$ROOT/third_party/qt5-mac"
JOBS=$(sysctl -n hw.ncpu)

# Command Line Tools ship incomplete libc++ headers in usr/include/c++/v1; use the SDK's copy.
SDK=$(xcrun --show-sdk-path)
export CPLUS_INCLUDE_PATH="$SDK/usr/include/c++/v1"

# The macOS 26 SDK no longer has AGL (same fix as Homebrew's qt@5).
sed -i '' -e '/AGL.framework\/Headers/d' -e 's|-framework OpenGL -framework AGL|-framework OpenGL|' \
    -e 's|    /System/Library/Frameworks/OpenGL.framework/Headers \\$|    /System/Library/Frameworks/OpenGL.framework/Headers|' \
    "$SRC/mkspecs/common/mac.conf"

mkdir -p "$BUILD" && cd "$BUILD"
if [ ! -f Makefile ]; then
    "$SRC/configure" -prefix "$PREFIX" -release -opensource -confirm-license \
        -nomake examples -nomake tests -no-pkg-config -no-rpath \
        -qt-zlib -qt-libpng -qt-libjpeg -qt-freetype -qt-harfbuzz -qt-pcre \
        -no-dbus -no-openssl -no-sql-sqlite -no-sql-odbc -no-sql-psql -no-sql-mysql \
        QMAKE_APPLE_DEVICE_ARCHS="x86_64 arm64" QMAKE_MACOSX_DEPLOYMENT_TARGET=10.15 \
        "QMAKE_CXXFLAGS+=-Wno-enum-constexpr-conversion"
fi
make -j"$JOBS"
make install

# macdeployqt from qttools, built against this Qt so it deploys these (universal) plugins.
TOOLS="$ROOT/third_party/qt5-src/qttools-everywhere-src-$VER"
if [ -d "$TOOLS" ]; then
    mkdir -p "$BUILD-macdeployqt" && cd "$BUILD-macdeployqt"  # outside $BUILD: its .qmake.cache points at qtbase
    "$PREFIX/bin/qmake" "$TOOLS/src/macdeployqt/macdeployqt/macdeployqt.pro" CONFIG+=sdk_no_version_check -after "DESTDIR=$PWD"
    make -j"$JOBS"
    cp macdeployqt "$PREFIX/bin/"
fi
echo "Qt installed to $PREFIX"
lipo -archs "$PREFIX/lib/QtCore.framework/QtCore"
