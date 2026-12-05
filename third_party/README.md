# Third-party dependencies

| Dependency | Version | Why this version | License |
|---|---|---|---|
| ncnn (built from source, Vulkan on) | 20261020 | Prebuilt macOS packages target macOS 11+, so we build with deployment target 10.15 | BSD-3 |
| MoltenVK (Vulkan on Metal) | 1.2.9 | Last line whose dylib targets macOS 10.15 (1.4.x needs 12.0) | Apache-2.0 |
| RIFE v4.6 model + ncnn wrapper | rife-ncnn-vulkan @ master | Vendored into `core/rife` and `models/` | MIT |

## macOS (universal, 10.15+)

```bash
cd third_party
git clone --depth 1 --branch 20261020 https://github.com/Tencent/ncnn.git ncnn-src
git -C ncnn-src submodule update --init --depth 1 glslang
cmake -S ncnn-src -B ncnn-src/build-mac -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=10.15 "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64" \
  -DNCNN_VULKAN=ON -DNCNN_OPENMP=OFF -DNCNN_BUILD_TOOLS=OFF -DNCNN_BUILD_EXAMPLES=OFF \
  -DNCNN_BUILD_BENCHMARK=OFF -DNCNN_BUILD_TESTS=OFF -DNCNN_PYTHON=OFF \
  -DCMAKE_INSTALL_PREFIX=$PWD/ncnn-mac
cmake --build ncnn-src/build-mac -j8 && cmake --install ncnn-src/build-mac

mkdir moltenvk && curl -L https://github.com/KhronosGroup/MoltenVK/releases/download/v1.2.9/MoltenVK-macos.tar | tar -x
cp MoltenVK/MoltenVK/dynamic/dylib/macOS/{libMoltenVK.dylib,MoltenVK_icd.json} moltenvk/
```

### Qt 5.15 for release builds (universal, 10.15+)

| Qt 5.15.19 qtbase + macdeployqt from qttools | 5.15.19 | Qt 6.5+ dropped macOS 10.15; Homebrew's qt@5 is single-arch and targets the current macOS | LGPL-3.0 (linked dynamically) |
|---|---|---|---|

```bash
mkdir -p qt5-src && cd qt5-src
curl -LO https://download.qt.io/archive/qt/5.15/5.15.19/submodules/qtbase-everywhere-opensource-src-5.15.19.tar.xz
curl -LO https://download.qt.io/archive/qt/5.15/5.15.19/submodules/qttools-everywhere-opensource-src-5.15.19.tar.xz
tar xf qtbase-*.tar.xz && tar xf qttools-*.tar.xz && cd ../..
tools/build_qt_mac.sh      # -> third_party/qt5-mac
```

Qt is built with its bundled zlib/libpng/libjpeg/freetype/harfbuzz/pcre2 and no D-Bus/OpenSSL/SQL drivers. Because
of that, the app doesn't depend on anything outside the bundle.

If C++ headers like `<vector>` are "not found", the Command Line Tools install is incomplete.
Fix it with `sudo rm -rf /Library/Developer/CommandLineTools && xcode-select --install`, or add
`"-DCMAKE_CXX_FLAGS=-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"`.
The project's own CMakeLists applies this workaround automatically.

## Windows (x64, 10 1903+)

The official ncnn release `ncnn-20261020-windows-vs2022.zip` (static, Vulkan on): its `x64` folder goes in
`third_party/ncnn-win`. ncnn loads `vulkan-1.dll` from the GPU driver at runtime, so there's nothing Vulkan-related to bundle.
The prebuilt uses OpenMP, so `vcomp140.dll` ships next to the exe along with the other VC++ runtime DLLs.
Qt 5.15.2 msvc2019_64 comes from the official installer (in CI: `jurplel/install-qt-action`).
