# CoralGraphics

The graphics framework: the `gpu` facade, the backend RHI, geometry, image codecs, fonts, the SVG and
Lottie readers, the shader toolchain, and the `effect` render-graph module. It is one repository in two
roles:

- the application adds it as a framework subproject -- the application has already added CoralCore and
  the third-party targets, so this root only adds the libraries;
- a standalone checkout configures from this root for independent development, and configures
  `examples/` for the demos.

## Layout

```
include/coral/        the public headers: graphics/, gpu/, codec/, svg/, lottie/
src/                  the facade and renderer implementation
libs/backend/         the RHI and its Vulkan, Metal and OpenGL backends (internal)
libs/geometry/        the value types the facade is written against (internal)
shaders/              the canvas shader sources and their build
tools/                maintenance, probe and shader-embedding tools
tests/                the graphics test suite and fixtures
resources/            fonts, images and documents the tests and demos read
effect/               the effect render-graph module and its platform nodes
examples/             the demo and verification project (graphics and effect demos)
scripts/              bootstrap and build entry points for a standalone checkout
cmake/                CoralBuild.cmake (the shared settings) and the standalone dependency manifest
third_party/          the vendored libraries, including the libz / libyuv / libgtest submodules
external/CoralCore/   the foundation framework, as a submodule
```

`docs/graphics.md` documents the library's design and rules; `examples/README.md` documents
the demo project.

## Building standalone

Standalone, this repository fetches the dependencies declared in `.gitmodules` itself. The two scripts
are the entry points:

```sh
# macOS / Linux: clone or update CoralCore and the shared third-party repositories, then configure,
# build and test
./scripts/bootstrap.sh
./scripts/build.sh --release

# Windows PowerShell
.\scripts\bootstrap.ps1
.\scripts\build.ps1 -Configuration Release
```

`build.sh`/`build.ps1` check the same dependency files and call the bootstrap script automatically when
one is missing, so a fresh clone can go straight to `./scripts/build.sh`. The bootstrap clones a missing
repository from its default branch, fast-forwards an existing one, and initializes its nested
repositories. It is idempotent and never discards local changes. Use `--no-bootstrap`/`-NoBootstrap` to
make the build refuse a missing dependency instead, and `--clean`/`-Clean` to discard the build tree.

What is fetched, and where it goes:

```
external/CoralCore/    utils, minilog and the foundation framework
third_party/libz/      zlib wrapper (libpng's dependency)
third_party/libyuv/    YUV conversion used by the effect input nodes
third_party/libgtest/  GoogleTest (tests only)
```

The rest of `third_party/` is vendored in this repository and needs no network access.

After bootstrapping, the same build can be driven with CMake directly. Windows and macOS use the
generator each one ships with; Linux uses Ninja.

```sh
# Windows -- Visual Studio 17 2022
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# macOS -- the Command Line Tools' make (Ninja works too if it is installed)
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
ctest --test-dir build \
      -R "test_(graphics|backend|geometry|effect)|effect_(demo|public_header_boundary)|fuzz_parsers_smoke" \
      --output-on-failure

# Linux
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The bootstrap follows each dependency's default branch, so a build that must be reproducible at an
exact revision should check the dependency repositories out at the commits it wants before configuring.
The vendored libraries under `third_party/` are part of this repository's history.

On macOS the prerequisites are the Xcode Command Line Tools (`xcode-select --install`, which also
provides the Python 3 the shader-embedding step uses) and CMake 3.19 or newer (Homebrew's `cmake`, or
the CMake.app bundle). **Metal is the default backend**: `CORAL_BACKEND_SUPPORTS_METAL` is on for an
Apple configure, SPIR-V shaders are translated to MSL with SPIRV-Cross, and the OpenGL backend remains
compiled in as the fallback. **Vulkan is not offered on Apple platforms**: the option is forced off
there, because macOS and iOS have Metal as their native backend and no Vulkan loader, so a Vulkan
build could only report `Unsupported` after a failed loader lookup. `test_backend` prints the
negotiated device for every backend it can create (`Apple M...` / `Metal 2.2+` / `coral/backend/metal`,
and `OpenGL 4.1 core` / `CGL`) which is the quickest way to confirm both are real:

```sh
# The Metal backend on its own, the way a regression run pins it
CORAL_RHI_BACKEND=metal ./build/backend/test_backend
CORAL_RHI_BACKEND=opengl ./build/backend/test_backend

# The whole suite, macOS
ctest --test-dir build -R "test_(graphics|backend|geometry)|effect_(demo|public_header_boundary)" \
      --output-on-failure
```

The macOS `ctest` line names this repository's suites rather than running everything: a standalone
tree also registers the vendored libjpeg-turbo command-line tests, whose executables the codec wrapper
does not build, so a plain `ctest` reports them as `Not Run`. The named set above is the complete
CoralGraphics check -- facade, backend, geometry, effect, shader/fuzz smoke and the offscreen
`effect_demo`.

### iOS

iOS is a cross build from a macOS host with full Xcode (the Command Line Tools alone have no iOS SDK).
Its default backend is Metal (`CAMetalLayer` for presentation, `MTLDevice` for everything else), and its
OpenGL backend is OpenGL ES 3.0 through EAGL, not EGL, so that platform layer is `GlPlatformEagl.mm`; an
offscreen device needs no window and the tests run in the simulator.

**If `xcode-select -p` still reports the Command Line Tools**, `xcrun --sdk iphonesimulator` and
`cmake -DCMAKE_OSX_SYSROOT=iphonesimulator` fail even though Xcode is installed: the SDK is inside
`/Applications/Xcode.app`, but the active developer directory is the standalone Command Line Tools.
Either select Xcode once (`sudo xcode-select -s /Applications/Xcode.app/Contents/Developer`) or point
this shell at it. Every command that needs the iOS SDK - `xcrun`, `xcodebuild` and CMake's compiler
probes - has to see the same `DEVELOPER_DIR`:

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer

# This must print a path under Xcode.app, not an error:
xcrun --sdk iphonesimulator --show-sdk-path
```

The Metal backend compiles MSL at run time with `newLibraryWithSource:`, so the Metal toolchain's
offline compiler is not a build prerequisite; the SDK headers are.

```sh
# The build-time shader compiler is a host tool. Build it in the host tree first so the iOS build
# embeds freshly compiled canvas shaders instead of the committed copy.
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8 --target shader_compiler

cmake -S . -B build-ios -G "Unix Makefiles" \
      -DCMAKE_SYSTEM_NAME=iOS \
      -DCMAKE_SYSTEM_PROCESSOR=arm64 \
      -DCMAKE_OSX_SYSROOT=iphonesimulator \
      -DCMAKE_OSX_ARCHITECTURES=arm64 \
      -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 \
      -DCMAKE_BUILD_TYPE=Release \
      -DCORAL_SHADERS_COMPILER="$PWD/build/tools/shader_compiler/shader_compiler"
cmake --build build-ios -j8
```

Each test target is an `.app` bundle, so run it through the simulator rather than from the host shell:

```sh
xcrun simctl spawn booted build-ios/backend/test_backend.app/test_backend
xcrun simctl spawn booted build-ios/test_graphics.app/test_graphics
xcrun simctl spawn booted build-ios/effect/test_effect.app/test_effect
xcrun simctl spawn booted build-ios/geometry/test_geometry.app/test_geometry
```

The Apple IOSurface nodes follow the same split: the Metal path wraps the surface as an `id<MTLTexture>`
and runs in the simulator, while the OpenGL path maps it through `CVOpenGLESTextureCache`. Core Video
reports `kCVReturnPixelBufferNotOpenGLCompatible` (-6683) for that map in the simulator, so the OpenGL
rows skip there; use a device for the iOS OpenGL zero-copy path.

`test_backend` prints the negotiated device (`OpenGL ES 3.0`, `EAGL`) and the GPU tests render through
the backend's framebuffer objects. A physical-device configure uses `-DCMAKE_OSX_SYSROOT=iphoneos` and
adds the application's signing settings; the simulator is what the commands above verify. The
`GpuSurface.TheWholeSvgCorpusInTheDemoGridMatchesTheRasterizer` comparison is skipped on the simulator
because its software ES renderer does not reproduce the filter/image-heavy SVG corpus pixel for pixel;
the individual SVG tests still run there.

## CoralUI adaptation

Three seams connect the framework to a UI layer: the colour pipeline that reaches a wide-gamut/HDR display, the display
tick that drives frames, and the text APIs a font picker needs.

### Colour-managed presentation

`WindowSurface::Configuration::outputColorSpace` asks for `Srgb`, `DisplayP3`, `ExtendedLinearP3`, `Hdr10Pq` or
`Hdr10Hlg`. Any
space other than `Srgb` goes through a **linear 16F presentation pass**:

```
canvas (RGBA8, sRGB) -> RGBA16F linear Display P3 -> display encoding (PQ / HLG / extended linear / P3 gamma)
```

The first pass decodes the canvas, converts Rec.709 primaries to the output gamut and writes float values; the second
writes the swapchain encoding. The intermediate is where values above diffuse white can exist without banding, so an
EDR surface or a PQ/HLG signal keeps its headroom. `sdrWhiteNits` (203 by default, BT.2408) sets diffuse white in the HDR
signal. `displayColorSpace()` reports what the backend granted, and `diagnostics()` says why a request fell back.

The Metal backend configures the `CAMetalLayer` for each space (`CGColorSpace` plus
`wantsExtendedDynamicRangeContent`, and an RGBA16Float drawable for EDR); Vulkan negotiates the corresponding surface
pairs; OpenGL grants `Srgb` and reports the fallback.

The effect engine's `WindowsSwapChainOutputNode` has a smaller colour path of its own:
`EffectOutputConfig::sourceColorSpace = BT2020SDR` with `colorSpace = DisplayP3` requests a Display P3
swapchain and converts the graph's BT.2020 SDR primaries to the granted Display P3 or sRGB space in
the present pass; `EffectColorConversion.h` supplies the linear-light primary matrices. With an SDR
graph the node can request an HDR10 PQ 10-bit swapchain and encode at the SDR white level (an
SDR-in-HDR container). It also accepts RGBA16F with `sourceColorSpace = Linear`: a true linear HDR
graph is encoded directly to PQ or HLG when the swapchain grants Hdr10Pq or Hdr10Hlg, and tone-mapped
to sRGB when only an SDR swapchain is available. An HLG target uses a native HLG swapchain when one is
granted and otherwise falls back to the HDR10 PQ container. `EffectOutputConfig::hdrMetadata` carries
static HDR10 metadata (content light levels) for the HDR swapchain. On the input side,
`WindowsD3D11InputNode::setGpuOutputFormat(RGBA16F)` keeps a P010/NV12 HDR surface as linear HDR for a
later pass instead of tone-mapping it to SDR RGBA8. `ImageInputNode` now preserves the image's format
and colour space, and the effect image upload supports RGBA16F, so a linear RGBA16F background can feed
a linear HDR graph; CoralCompose uses that to map an SDR instruction background to BT.2020 linear at
the 203-nit SDR white level.

### Display timing and threads

On Apple platforms the display tick is `CADisplayLink` (`FrameClockApple.mm`), on its own run-loop thread, and
`gpu::MetalDisplayLink` wraps `CAMetalDisplayLink`. A display-link-driven render loop creates the `WindowSurface` on
that thread, calls `beginFrame(update.drawable)` with the drawable the link supplied, records, and calls `present()`.
`beginFrame(void*)` is the `Device::beginFrameWithDrawable` path, so no second `nextDrawable` is acquired. The UI
thread records `DrawList`s and hands them over with `WindowSurface::presentRecording`, which is the existing
record/render split.

`VBlankSource` remains the polled abstraction for platforms without a display link; on Apple it now reports the
display's duration and target timestamps instead of the deprecated CoreVideo link.

### Variable fonts and OpenType features

`Typeface` reads the `fvar` table: `variationAxes()`, `namedInstances()` and `variations()` describe a variable face,
and `withVariations` clones the face at a design-space position so two text runs can animate different axes without
sharing one mutable FreeType face. `Font::withVariations` keeps the size, and `Font::shape` / `measureWidth` accept a
span of `FontFeature` settings (`"kern"`, `"liga"`, `"salt"`, ...), with character ranges converted to the shaper's
cluster space.

### When CoralGraphics is used as a submodule of a project

The application adds its own `libz`, `libyuv`, `libgtest` and CoralCore before it adds this framework.
Every dependency this repository bundles is added behind a `NOT TARGET` guard, so the application's
versions are the ones the framework links and the bundled submodules are not compiled at all. That is
the intended arrangement for a project that consumes CoralGraphics as a submodule: one copy of each
shared library, owned by the application.

A project that keeps the three libraries somewhere else can still point at them explicitly:

```sh
cmake -S . -B build -DCORAL_SHARED_THIRD_PARTY_DIR=<application third_party>
```

`-DCORAL_BUILD_TESTS=OFF` configures the libraries without GoogleTest. The feature switches (JPEG, WebP,
fonts, JSON, OpenGL, Vulkan, shaderc, SPIRV-Cross, effect) are described in `CMakeLists.txt`; the
manifest in `cmake/CoralGraphicsDependencies.cmake` documents where each dependency is looked for.

## The demos

The demos live in `examples/`. A top-level configure of this root adds them, so one build produces the
libraries, their tests and the demo checks:

```sh
# Windows
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# macOS
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
ctest --test-dir build \
      -R "test_(graphics|backend|geometry|effect)|effect_(demo|public_header_boundary)|fuzz_parsers_smoke" \
      --output-on-failure
```

The project is also configurable on its own, which keeps the framework build to libraries and tests:

```sh
# Windows
cmake -S examples -B out/examples -G "Visual Studio 17 2022" -A x64
cmake --build out/examples --config Release
ctest --test-dir out/examples -C Release --output-on-failure

# macOS
cmake -S examples -B out/examples -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build out/examples -j8
ctest --test-dir out/examples --output-on-failure
```

`graphics_demo` writes a PNG rather than opening a window, so it runs anywhere; the Vulkan verification,
the windowed Lottie players and the effect demos skip (exit code 77) when the device or display they
need is not there. On macOS the demo set is `mac_demo` (a Cocoa window presenting through
`gpu::WindowSurface`: a `CAMetalLayer` for Metal, which is the default, or an `NSOpenGLView`/CGL context
with `--backend opengl`) plus the effect demos (`effect_demo`, `effect_benchmark` and the macOS
verification `effect_mac_demo`). The macOS `examples/graphics` window is interactive; `--verify` is the
offscreen path for a build machine:

```sh
out/examples/bin/mac_demo                          # windowed Metal, runs until closed or Esc/Q
out/examples/bin/mac_demo --backend opengl          # windowed OpenGL/CGL
out/examples/bin/mac_demo --frames 120 --immediate
out/examples/bin/mac_demo --frames 1 --snapshot out/mac_demo.png   # windowed, then read the frame back
out/examples/bin/mac_demo --verify --backend metal  # offscreen; no display required
out/examples/bin/mac_demo --verify --backend opengl

out/examples/bin/effect_mac_demo                   # Metal + OpenGL offscreen: colour bars and cross-backend match
out/examples/bin/effect_mac_demo --backend metal   # pinned; a fallback to another backend is a failure
```

`effect_mac_demo` renders the deterministic colour-bar graph through the effect engine on every backend the
machine can bring up, checks the bars at their centres and compares the backends' frames, so a backend that
draws a wrong or blank picture fails with the pixel named. It is registered with CTest together with a pinned
row per backend.

There is no macOS `graphics_demo`/`lottie_player`: those two are the Win32 and X11/Wayland window
implementations, while `mac_demo` is the Cocoa counterpart.

## Tests and fuzzers

The suites build with `-DCORAL_BUILD_TESTS=ON`; the pathops and parser fuzzers live in `tests/fuzz/`
and build in the same configuration.

## Using it as a subproject

```cmake
add_subdirectory(CoralCore)      # provides coral-core and minilog
add_subdirectory(CoralGraphics)  # provides coral-graphics (backend, geometry and effect are merged into it)
target_link_libraries(my_target PRIVATE coral-graphics)
```

As a subproject the framework does not build its tests unless the caller sets `CORAL_BUILD_TESTS`.
