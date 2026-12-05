# CoralGraphics examples

Demo and verification programs built as a client of the framework: they include `<coral/graphics/...>`,
`<coral/gpu/...>` and `<coral/effect/...>` and nothing private. The project configures in two modes: on its own
(shown below), or as a subdirectory of CoralGraphics, which adds it when the root is top-level.
This keeps the framework build to libraries and tests while one root configure can still build and test
every demo.

```
examples/
├── CMakeLists.txt        # the project: dependencies, then the framework, then the demos
├── graphics/
│   ├── win/              # the console scene demo, the Vulkan verification demo, the Lottie player
│   └── linux/            # the X11/Wayland demo and the Lottie player
├── jobs/                 # the JobSystem demo: parallelFor, submit and Counter
└── effect/               # the effect render-graph demos and its benchmark
```

## Configuring

The framework's dependencies have to exist before the demos name them, the same way the application
root adds its dependency graph before its frameworks. `examples/CMakeLists.txt` includes
`cmake/CoralGraphicsDependencies.cmake` for that reason.

Two checkouts have to be initialized, and the repository's bootstrap script does both:

- **CoralCore** -- `utils` and `minilog`, from the `external/CoralCore` checkout (or a sibling
  `../CoralCore` checkout, or `-DCORAL_CORE_DIR=<path>`).
- **`libz`, `libyuv` and `libgtest`** -- this repository's own checkouts under `third_party/`. They are
  shared with the other frameworks, so a project that consumes CoralGraphics as a submodule normally
  provides its own copies; this project uses the bundled ones when building on its own.

  ```sh
  # from the repository root, once
  ./scripts/bootstrap.sh          # macOS / Linux
  .\scripts\bootstrap.ps1        # Windows

  # Windows
  cmake -S examples -B out/examples -G "Visual Studio 17 2022" -A x64

  # macOS
  cmake -S examples -B out/examples -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
  ```

  To use a different copy instead of the bundled submodules, pass
  `-DCORAL_SHARED_THIRD_PARTY_DIR=<application third_party>` (for `libz`/`libyuv`/`libgtest`) and
  `-DCORAL_GTEST_DIR=<path>` for GoogleTest alone.

On Linux the X11/Wayland demos additionally need `libx11-dev`, `libwayland-dev`, `libwayland-bin`,
`wayland-protocols`, `libegl-dev` and `libxkbcommon-dev`.

## Building and running

```sh
# Windows
cmake -S examples -B out/examples -G "Visual Studio 17 2022" -A x64
cmake --build out/examples --config Release

out/examples/bin/Release/graphics_demo.exe --resources resources --output demo.png
out/examples/bin/Release/vulkan_demo.exe --verify --output out/vulkan
out/examples/bin/Release/lottie_player.exe --animation resources/apitest/lottie/gear.json

# macOS
cmake -S examples -B out/examples -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build out/examples -j8

out/examples/bin/mac_demo                          # windowed Metal; Esc/Q or close the window to exit
out/examples/bin/mac_demo --backend opengl          # windowed OpenGL/CGL
out/examples/bin/mac_demo --frames 120 --immediate
out/examples/bin/mac_demo --frames 1 --snapshot out/mac_demo.png   # windowed, then read the frame back
out/examples/bin/mac_demo --verify --backend metal  # offscreen; no display required
out/examples/bin/mac_demo --verify --backend opengl

out/examples/bin/effect_mac_demo                     # Metal + OpenGL: colour bars, and the backends agree
out/examples/bin/effect_mac_demo --backend metal     # pinned; falling back is a failure
out/examples/bin/effect_mac_demo --backend opengl
```

`graphics_demo` writes a PNG rather than opening a window, so it runs on a build machine, in a
container, or in a session with no display. The windowed programs and the effect demos are where a
display or a GPU is the subject.

`job_system_demo` is the graphics module's CPU pool on its own: no device, no window and no display,
so it runs anywhere. It is the shortest example of the `SurfaceConfiguration::jobSystem` argument the
other demos pass when they want the renderer's CPU stages parallel.

On macOS the demo project builds `mac_demo` from `coral/graphics/mac/` and `effect_demo`,
`effect_benchmark` and `effect_mac_demo` from `effect/`. `mac_demo` is the Cocoa window and has two
forms: by default it is a plain `NSView` whose backing layer is a `CAMetalLayer`, handed to
`gpu::WindowSurface` as the drawable, so the frame is presented by Metal with no CGL context involved;
`--backend opengl` instead owns an `NSOpenGLView` and its `NSOpenGLContext` and hands the CGL context to
the same facade. `--verify` renders the same scene through an offscreen `gpu::Surface`, which is what a
machine without a display runs.

The effect demos bring up an offscreen device through the RHI, which on macOS is **Metal by default**
with OpenGL as the fallback. `effect_demo` is the minimal client - one graph, one frame, the centre
pixel printed - and exits 77 when there is no device. `effect_mac_demo` is the verification: it runs the
same deterministic graph on every backend the machine can bring up, checks the eight colour bars of the
test pattern at their centres, and compares the frames across backends, so "Metal renders, OpenGL
renders, they disagree" fails with the pixel named rather than in a screenshot review. It prints the
device line it actually got (`coral/backend/metal / Apple M6 / Metal 2.2+`), and a pinned `--backend`
that falls back to another backend is a failure.

There is no `graphics_demo` or `lottie_player` on macOS: those are the Win32 and X11/Wayland window
implementations, and `mac_demo` is the Cocoa counterpart.

An iOS cross build produces the same `effect_demo` and `effect_benchmark` as `.app` bundles, over the
Metal backend (`CAMetalLayer` for presentation where a surface is used; these demos are offscreen). They
are run through the simulator:
`xcrun simctl spawn booted out/ios/bin/effect_demo.app/effect_demo`. The effect module's own suite
(`test_effect.app`) is the stronger iOS check. iOS has no `examples/graphics`
window demo; that directory now has Win32, X11/Wayland and Cocoa implementations.

## Verification

`enable_testing()` is called and the checks that do not need a person looking at a window are
registered:

| Test | What it proves |
|---|---|
| `graphics_demo_raster` | the rasterizer and the PNG codec produce the demo picture |
| `vulkan_demo_checks`, `vulkan_demo_checks_render_pass` | the Vulkan backend draws and reads back the measured colours, through both the dynamic-rendering and render-pass paths |
| `mac_demo_verify`, `mac_demo_verify_metal`, `mac_demo_verify_opengl` | the window scene renders and reads back through the offscreen device, once per backend (the first row follows the platform, which is Metal) |
| `job_system_demo` | `parallelFor` visits every index once and a `submit`/`Counter` batch is joined by one `wait` |
| `effect_demo` | the effect graph runs end to end |
| `effect_mac_demo`, `effect_mac_demo_metal`, `effect_mac_demo_opengl` | on macOS: the colour bars are right, and the backends produce the same frame (the per-backend rows pin one backend each) |
| `effect_window_demo`, `effect_transition_demo` | the Windows swap-chain output and the preload/transition path |
| `effect_x11_demo`, `effect_wayland_demo` | the Linux outputs |

A check whose subject is unavailable returns **77**, which CTest reports as a skip: no GPU, no X server,
no compositor. On macOS the effect demos and the effect module's own suites run against Metal by
default, and `effect_mac_demo` additionally verifies OpenGL, so both backends a Mac can run are covered.
Vulkan is not part of the macOS demo build: the backend is not offered on Apple platforms. Run the
registered checks with

```sh
# Windows (multi-config generators need the configuration)
ctest --test-dir out/examples -C Release --output-on-failure

# macOS and Linux (single-config generators)
ctest --test-dir out/examples --output-on-failure
```

## Options

| Option | Default | Effect |
|---|---|---|
| `CORAL_LOTTIE_PLAYER_STUB` | `OFF` | Compile the Lottie player's no-window branch, which is what a port to a new platform starts from |
| `CORAL_GRAPHICS_EXAMPLES_TOOLS` | `OFF` | Build the decode, shape, blend, filter and clip diagnostics |
| `CORAL_SHARED_THIRD_PARTY_DIR` | bundled submodules | Use a project's local `libz`/`libyuv`/`libgtest` instead |
| `CORAL_GTEST_DIR` | bundled submodule | Use a specific GoogleTest checkout |
| `CORAL_CORE_DIR` | auto | Where the CoralCore checkout lives |
| `CORAL_BACKEND_SUPPORTS_VULKAN` | `ON` | Build the Vulkan demo and register its checks |
| `CORAL_BACKEND_SUPPORTS_SHADERC` / `SPIRV_CROSS` | `ON` | The shader toolchain the framework links against |


