# Building ArcadeDuck on macOS

ArcadeDuck builds on macOS for Apple Silicon and Intel. Windows builds are
covered in the [Windows build guide](BUILDING_WINDOWS.md), and Linux builds
in the [Linux build guide](BUILDING_LINUX.md).

## Requirements

- macOS on Apple Silicon or Intel
- [Xcode](https://developer.apple.com/xcode/)
- [Homebrew](https://brew.sh)

Select the Xcode toolchain, accept the license, and install the Metal
compiler:

```sh
sudo xcode-select -s /Applications/Xcode.app/Contents/Developer
sudo xcodebuild -license accept
xcodebuild -downloadComponent MetalToolchain
```

Install the remaining build tools with Homebrew:

```sh
brew install cmake ninja pkg-config autoconf automake libtool python3 git
```

## Source and dependencies

```sh
git clone --branch dev https://github.com/StillJC/ArcadeDuck.git
cd ArcadeDuck
bash scripts/deps/build-dependencies-mac.sh "$PWD/deps"
```

The dependency script downloads and checksums Qt, SDL2 and the other
third-party libraries, builds them and installs them into `deps`. This is the
longest step of the build. The script builds universal dependencies with
`MACOSX_DEPLOYMENT_TARGET=12.0`.

## Build

Apple Silicon:

```sh
rm -rf build
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_PREFIX_PATH="$PWD/deps" -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0
cmake --build build
```

On Intel, use the same commands with `-DCMAKE_OSX_ARCHITECTURES=x86_64`.

The application bundle is written to `build/bin`:

```sh
open build/bin/ArcadeDuck.app
```

Settings and user data are stored in `~/Library/Application Support/ArcadeDuck`.
