/*
 * Copyright (C) 2026 The Coral Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef CORAL_GRAPHICS_GPU_WINDOWSURFACE_H
#define CORAL_GRAPHICS_GPU_WINDOWSURFACE_H

#include <coral/graphics/Bitmap.h>
#include <coral/graphics/ExternalImage.h>
#include <coral/graphics/HdrColor.h>
#include <coral/graphics/Canvas.h>

#include <coral/gpu/ContextGroup.h>
#include <coral/gpu/DrawList.h>

#include <coral/backend/Device.h>

#include <coral/gpu/Types.h>

#include <memory>
#include <vector>
#include <string>

namespace graphics::gpu {

class JobSystem;

/**
 * Renders into a **native window** and presents, instead of rendering offscreen and reading back.
 *
 * ## Why this exists next to `Surface`
 *
 * `Surface` renders into a texture of its own and hands the result back with `snapshot()`, which is the right shape for
 * export, for tests, and for anything that composites the result elsewhere. It is the wrong shape for a preview: showing
 * that texture means a `glReadPixels` (which stalls until the GPU is idle), a CPU copy, and a second upload -- measured at
 * about ten frames a second on the demo scene. A window needs the frame to go **straight** to the display, and that is
 * what this class does: the RHI's swapchain is the target, and `present()` swaps rather than copies.
 *
 * ## Threading
 *
 * Like `Surface`, everything here is thread-affine: the device's context belongs to the thread that created it, so a
 * `WindowSurface` and every `Canvas` it hands out must stay on that one thread. A render loop owns one, on its own thread.
 *
 * ## What the native handle is, per platform
 *
 * | Platform | `nativeWindow` | `nativeDisplay` |
 * |---|---|---|
 * | Android | `ANativeWindow*` | unused |
 * | Windows | `HWND` | its `HDC` |
 * | Linux/X11 | `Window` | `Display*` |
 * | Linux/Wayland | `wl_surface*` (Vulkan); `nativeWindowExtra` is the `wl_egl_window*` for EGL | `wl_display*` |
 * | macOS/OpenGL | `NSView*` (used as the identity of the surface; CGL draws into the context's view) | unused; set `cglContext` |
 * | macOS/Metal, iOS | `CAMetalLayer*` | unused |
 *
 * ## The one limitation worth knowing before choosing this class
 *
 * The window's colour attachment has **no stencil**, so a path fill that needs the stencil-then-cover route is drawn
 * approximately (the renderer counts those in `pathsWithoutStencil`). A document that is mostly paths should render
 * offscreen with `Surface` and present the result; a live preview of photos, video and text is exactly this class's job.
 */
class WindowSurface final {
 public:
  /**
   * The window's render target, as the effect framework needs to see it.
   *
   * `coral::RenderPassChain::run` writes into a target this API names, and for a window that target has no colour texture --
   * only a pass and the default-framebuffer view. Handing these five fields over is how a chain can end at a window
   * instead of at an offscreen texture: `coral::RenderTarget::adoptWindow` takes them and **borrows** them, so the chain
   * never destroys a pass that belongs to this object.
   */
  struct RenderTargetView {
    uint32_t width = 0;
    uint32_t height = 0;
    backend::PixelFormat format = backend::PixelFormat::Undefined;
    backend::RenderPassHandle pass = backend::RenderPassHandle::invalid();
    backend::TextureViewHandle colorView = backend::TextureViewHandle::invalid();
  };
  struct Configuration {
    /** `ANativeWindow*` / `HWND` / `Window` / `wl_surface*` / `CAMetalLayer*`. Required. */
    void* nativeWindow = nullptr;
    /** `HDC` on Windows, `Display*` on Linux. Optional; the backends that need it can derive it from the window. */
    void* nativeDisplay = nullptr;
    /**
     * macOS: the `CGLContextObj` backing an `NSOpenGLContext`.
     *
     * CGL has no window-system call that creates a drawable: the application owns the `NSOpenGLContext` and
     * attaches it to its view, and the backend adopts that context here. The context must be current when the
     * surface is created and must stay on the thread that renders; the demo in `examples/graphics/mac` is the
     * reference caller. Ignored by every other platform.
     */
    void* cglContext = nullptr;
    /**
     * Wayland's second handle: @c nativeWindow is the `wl_surface*` (what Vulkan needs), and this is
     * the `wl_egl_window*` (what EGL needs). Null on every other platform.
     */
    void* nativeWindowExtra = nullptr;

    /**
     * Which native window system the two handles belong to.
     *
     * Linux needs this because X11 and Wayland both pass a `void*` window and display and the backend
     * cannot tell them apart. `Unknown` keeps the X11/GLX path for a window, which is what every
     * existing caller gets.
     */
    backend::NativeWindowSystem nativeWindowSystem = backend::NativeWindowSystem::Unknown;

    /** Required, because the facade allocates its targets to this size before the platform can be asked. */
    uint32_t width = 0;
    uint32_t height = 0;

    /**
     * MSAA sample count for the window's colour attachment; 1 disables it.
     *
     * Vulkan resolves the multisampled attachment into the swapchain image. The request is exact:
     * `make` fails when the backend or device does not support the count. OpenGL windows currently
     * refuse values above 1 because their resolve path targets a texture view rather than the default
     * framebuffer; use `gpu::Surface` for an MSAA offscreen canvas and present its snapshot instead.
     * This is the canvas path; `coral::RenderTarget::adoptWindow` currently assumes a single-sampled
     * window target.
     */
    uint32_t sampleCount = 1;

    /**
     * The group this window's device joins, or null for a device of its own.
     *
     * A window's device must share the group of the devices it exchanges textures with: that is what lets a chain running
     * on one thread sample a texture another thread rendered, with no copy. Create the group first, then its members.
     */
    std::shared_ptr<ContextGroup> group = nullptr;

    /**
     * Worker pool for the CPU stages, or null for single-threaded.
     *
     * This is the highest-leverage setting for a scene with antialiased shapes: coverage-field rasterisation is CPU work and
     * is parallel across shapes. Measured on `tools/probes/field_probe` with the Live demo's scene at 2528x1291: **11.18 ms**
     * single-threaded against **2.86 ms** with a pool -- about 3.9x, on a scene whose whole frame was 12.35 ms.
     *
     * **Borrowed**: the caller keeps it alive for as long as this surface, because the renderer holds the pointer.
     */
    JobSystem* jobSystem = nullptr;

    backend::Backend preferred = backend::Backend::Null;
    backend::PresentMode presentMode = backend::PresentMode::Fifo;

    /**
     * The colour space the window presents in.
     *
     * `Srgb` is the SDR default and the only one the OpenGL backend can honour. `DisplayP3` is
     * wide-gamut SDR, `ExtendedLinearP3` is a 16-bit float EDR surface whose values above 1.0 carry
     * highlight headroom, `Hdr10Pq` is PQ-encoded HDR10 and `Hdr10Hlg` is HLG-encoded HDR10. A
     * backend may grant `Srgb` (or, for an HLG request without a native HLG pair, `Hdr10Pq`) to a
     * request it cannot honour; `displayColorSpace()` reports what was granted and `diagnostics()`
     * says why.
     *
     * Every non-SRGB space goes through the linear 16F presentation pass: the canvas still records
     * 8-bit sRGB, that pass decodes it to linear Display P3 in a floating-point target, and a second
     * pass converts those primaries to the destination (BT.2020 for PQ/HLG, Display P3 for the P3
     * spaces) and writes the display encoding (PQ, HLG, extended linear or gamma-encoded P3). The
     * intermediate is where values above diffuse white can exist without banding; doing the transform
     * in the 8-bit canvas would clip them before the window saw them.
     */
    backend::SwapchainColorSpace outputColorSpace = backend::SwapchainColorSpace::Srgb;

    /**
     * Diffuse white for the HDR/EDR presentation, in cd/m^2 (nits).
     *
     * BT.2408 puts SDR reference white at 203 cd/m^2 in an HDR container. The presentation pass maps
     * canvas white to this value and encodes it into the HDR signal (PQ against its 10000 cd/m^2 range,
     * HLG against its 1000 cd/m^2 nominal peak), so changing this number moves the whole picture within
     * the HDR signal rather than changing its contrast.
     */
    float sdrWhiteNits = 203.0f;

    /**
     * Shorthand for `outputColorSpace = Hdr10Pq`.
     *
     * Kept for the demos and for a caller written before `outputColorSpace` existed. When it is true and
     * `outputColorSpace` is still `Srgb`, the window requests PQ; an explicit `outputColorSpace`
     * always wins. `CORAL_HDR_OUTPUT=1` in the environment sets this, which is how a demo can try it
     * without a new API knob.
     */
    bool hdrOutput = false;

    /** Ask the backend for driver validation and debug output. */
    bool enableValidation = false;

    /** Forwarded every driver message, including the ones that end a failed `make`. */
    void (*diagnosticsCallback)(backend::MessageSeverity severity, const char* message, void* userData) = nullptr;
    void* diagnosticsUserData = nullptr;
  };

  /**
   * @param diagnostics when not null, receives why the surface could not be made. The object is null
   *        on failure, so this is the only way a caller can report the reason -- a window that loses
   *        its surface otherwise just says it has none.
   * @return null when no device could be created for @p configuration, with the reason in
   *         `diagnostics()` and, when asked for, in @p diagnostics.
   */
  [[nodiscard]] static std::unique_ptr<WindowSurface> make(const Configuration& configuration,
    std::string* diagnostics = nullptr);

  /**
   * Presents to a window through a device that already exists.
   *
   * @discussion
   * A Vulkan device cannot sample a texture another device made, so a presenter that draws the video
   * pipeline's textures into a window has to use the device they live on. This constructor keeps the
   * surface and the swapchain of this object and borrows @p device, which must have been created for
   * @p configuration.nativeWindow and must outlive the surface.
   */
  [[nodiscard]] static std::unique_ptr<WindowSurface> makeOn(backend::Device* device,
    const Configuration& configuration, std::string* diagnostics = nullptr);

  ~WindowSurface();

  WindowSurface(const WindowSurface&) = delete;
  WindowSurface& operator=(const WindowSurface&) = delete;

  [[nodiscard]] uint32_t width() const noexcept;
  [[nodiscard]] uint32_t height() const noexcept;

  /** The format the swapchain actually granted; this is what the window target and its pipelines use. */
  [[nodiscard]] backend::PixelFormat format() const noexcept;

  /** The sample count the window target actually uses; 1 when MSAA is off. */
  [[nodiscard]] uint32_t sampleCount() const noexcept;

  /** The GL implementation, as the backend describes it. */
  [[nodiscard]] std::string describeDevice() const;

  /** The device this window renders through. An effect context must be created from it to share textures with the chain. */
  [[nodiscard]] backend::Device* device() const noexcept;

  /**
   * Transfers ownership of a device created by `make` to the caller.
   *
   * The surface keeps using the device but will no longer delete it; the caller must keep it alive
   * until this surface is destroyed. Returns null for `makeOn` (borrowed) surfaces or after a
   * previous release.
   */
  [[nodiscard]] backend::Device* releaseDevice();

  /** The render target a chain can be run into. Valid until the next `resize` or destruction. */
  /** True when this device adopted a share context from its group, so its textures are the group's. */
  [[nodiscard]] bool sharedWithGroup() const noexcept;

  /**
   * Where the last presented frame's **UI pass** went, in milliseconds.
   *
   * The breakdown is the renderer's own, and it is what turns "26 fps" into an answerable question: `precompile` and `record`
   * are CPU, `execute` is the driver's work for the frame, and `fields` is coverage-field generation. A frame rate that stays
   * flat when the window is resized is CPU in one of the first two; one that scales with pixels is `execute` or `fields`.
   *
   * The **presentation blit** is not included. It is a second submission on the same queue -- the UI pass renders into the
   * persistent target and the blit copies that into the drawable -- and the context reports whichever submission finished
   * last, which is always the blit. Reporting that here described a copy rather than the interface. Set
   * `CORAL_PRESENT_DEBUG=1` to have both printed, one line per present.
   *
   * Zero for a retained replay, which presents the previous frame's target without submitting a UI pass.
   */
  [[nodiscard]] FrameStages lastFrameStages() const;

  /**
   * Command buffers (GPU render passes) the last present/presentRecordings produced.
   *
   * 0 when the path does not report it. A plan frame wants 1.
   */
  [[nodiscard]] uint32_t lastFrameSubmitCount() const noexcept;
  /** Draw calls and batches of the last presented frame. */
  [[nodiscard]] uint32_t lastFrameDrawCallCount() const noexcept;
  [[nodiscard]] uint32_t lastFrameBatchCount() const noexcept;

  /** GPU time of the last completed frame, in milliseconds; 0 without timestamp queries. */
  [[nodiscard]] double lastFrameGpuMilliseconds() const;

  /** Bytes of texture and buffer memory the device holds live (VRAM residency). */
  [[nodiscard]] uint64_t residentBytes() const;

  /** The present mode this window's swapchain actually got, which may differ from what was asked for. */
  [[nodiscard]] backend::PresentMode presentMode() const noexcept;

  /**
   * The colour space the swapchain **actually** presents in.
   *
   * This may be `Srgb` even when `Configuration::outputColorSpace` asked for another space: a backend or
   * display that cannot grant the request falls back rather than refusing to open, and
   * `diagnostics()` names the fallback. The canvas itself always draws sRGB-encoded values; for a
   * non-SRGB result the window runs the linear 16F presentation pass and writes the encoding this
   * space expects.
   */
  [[nodiscard]] backend::SwapchainColorSpace displayColorSpace() const noexcept;

  [[nodiscard]] RenderTargetView renderTarget() const noexcept;

  /** Why `make` returned null, or why the last frame failed. Empty when nothing went wrong. */
  [[nodiscard]] std::string diagnostics() const;

  /**
   * The result of the last present.
   *
   * `OutOfDate` is not a hard failure: the compositor reconfigured the surface between the acquire
   * and the swap, so the presented image no longer matches it. A caller that owns the frame content
   * (the UI window keeps its layer tree) can rebuild the swapchain with `resize()` and render again
   * instead of ending its run loop.
   */
  [[nodiscard]] backend::Result lastPresentResult() const noexcept;

  /**
   * Opens a frame and returns the canvas to draw it with.
   *
   * The canvas is valid until the matching `present()`. Its target is the swapchain image, so what is drawn reaches the
   * screen when the frame is presented -- there is no read back in this path at all.
   *
   * @return null when a frame is already open, or when the device could not acquire one (a destroyed window, a lost
   *         device); `diagnostics()` then names the reason.
   */
  [[nodiscard]] graphics::Canvas* beginFrame();

  /**
   * Opens a frame on a drawable a display link already handed out.
   *
   * ## Why this exists next to `beginFrame`
   *
   * `CAMetalDisplayLink` owns the display timing: its delegate receives a `CAMetalDrawable` together
   * with the target presentation timestamp, and the delegate is expected to render into **that**
   * drawable. Calling `beginFrame()` there would ask the layer for a second drawable, which either
   * blocks until the first is presented or presents two images for one tick. This overload makes the
   * display link's drawable the frame's target instead.
   *
   * @param nativeDrawable the display link's `id<CAMetalDrawable>`. Borrowed: `present()` presents it,
   *        and the display link recycles it afterwards. Only the Metal backend implements this; another
   *        backend returns null with `diagnostics()` naming the reason.
   *
   * The call is thread-affine in the same way `beginFrame` is: call it on the thread that owns this
   * surface, which for a display-link-driven loop is the display link's own thread. See
   * `gpu::MetalDisplayLink`.
   */
  [[nodiscard]] graphics::Canvas* beginFrame(void* nativeDrawable);

  /**
   * Draws a texture another producer owns, between the canvas's own draws.
   *
   * Same contract as `Surface::drawExternalImage`: the view is borrowed for the frame, and the command is
   * appended to the recording `beginFrame` opened, so "background, video, chrome" is call order.
   */
  bool drawExternalImage(const DrawList::ExternalImage& image, const Rect& deviceBounds,
    const Paint& paint);

  /**
   * A texture composited behind the UI canvas for the next presented frame.
   *
   * The texture is converted from its colour description into the window's linear P3 presentation
   * target before the sRGB UI canvas is drawn over it. The UI canvas keeps its normal 8-bit contract,
   * so transparent pixels (a video stage) reveal the HDR image and opaque controls draw on top.
   *
   * `owner` keeps a producer's ring slot or platform handle alive until the next `setHdrBackground`
   * or until the surface is destroyed. The image is borrowed, not copied.
   */
  struct HdrBackground {
    graphics::ExternalImage image;
    std::shared_ptr<void> owner;
    graphics::HdrColorInfo color;
    /** Destination in normalized top-left coordinates: x, y, width, height. */
    float x = 0.0f;
    float y = 0.0f;
    float width = 1.0f;
    float height = 1.0f;

    [[nodiscard]] bool valid() const noexcept { return image.isValid() && width > 0.0f && height > 0.0f; }
  };

  /** Sets the HDR10 static metadata advertised to the compositor. */
  void setHdrStaticMetadata(uint16_t maxContentLightLevel, uint16_t maxFrameAverageLightLevel);

  /** Sets (or replaces) the HDR background used by the next present. */
  void setHdrBackground(HdrBackground background);
  void clearHdrBackground();

  /**
   * Submits the frame and presents it.
   *
   * On a `Fifo` swapchain this blocks until the display is ready for a new frame, which is the vertical sync a preview
   * wants and is also what bounds a render loop's rate.
   */
  bool present();

  /**
   * Presents the last canvas recording again without recording it.
   *
   * The swapchain image is acquired normally; only the recording step is skipped. Returns false when
   * there is no retained recording or the device refused the frame.
   */
  bool presentRetained();

  /** Presents a frame that only rendered @p damage into the persistent UI target. */
  bool presentDamage(const Rect& damage);

  /**
   * Presents a display list recorded on another thread.
   *
   * This is the phase-2 UI path: the UI thread records into a `gpu::Recorder` that carries no device
   * context, and the render thread (which owns this surface and its context) submits that list into
   * the persistent UI target, blits it to the acquired swapchain image and presents. The list must
   * stay alive until the call returns; the shared_ptr overload is the safe default.
   *
   * Thread-affine like the rest of this class: call it on the thread that created the surface and
   * owns the device. It performs the acquire, UI-target resize and swapchain recovery that
   * `beginFrame`/`present` would otherwise do.
   */
  bool presentRecording(const std::shared_ptr<const DrawList>& list);

  /**
   * Presents a frame assembled from several lists, in the order given.
   *
   * The first list clears the persistent UI target and the rest load it, so the picture is exactly what
   * drawing them in sequence into one canvas would produce -- without copying them into one. This is the
   * window-platform half of the retained UI's frame plan: the content recorded through `beginFrame` (see
   * `currentRecording`) followed by one list per repaint boundary.
   *
   * @return false when the device refused it or when no list has any drawing.
   */
  bool presentRecordings(const std::vector<std::shared_ptr<const DrawList>>& lists);

  /**
   * One list of a plan-built frame, with the state the frame has to honour for it.
   *
   * A plan frames hands the window a content list plus one list per repaint boundary, and a boundary
   * that is a scrolled viewport carries a translation and a clip. The swapchain path applies them
   * exactly as the offscreen `Surface::submitLists` does.
   */
  struct ListItem {
    std::shared_ptr<const DrawList> list;
    /** Device-pixel clip; an empty rectangle means the whole target. */
    Rect clip{};
    /** Device-pixel translation applied to the list. */
    Point translation{};
    float opacity = 1.0f;
  };

  /**
   * Presents a plan-built frame, each list with its own translation and clip, in one command buffer.
   *
   * The content recorded through `beginFrame` comes first (as `presentRecordings` does), then the
   * items. A whole-pixel translation and any clip are baked into a copy of the item's list so every
   * list of the frame shares one command buffer; an item that cannot be expressed that way -- a
   * fractional translation, a shaped clip mask, an external image -- makes the call return false, and
   * the caller is expected to fold the lists into the content instead of drawing them at the wrong
   * place.
   */
  bool presentListItems(const std::vector<ListItem>& items);

  /**
   * The list `beginFrame` has been recording into, so a caller can hand it back as one of the lists of a
   * multi-list frame. Null when no frame is open.
   */
  [[nodiscard]] std::shared_ptr<const DrawList> currentRecording() const;

  /**
   * Presents a recorded list that only repaints @p damage (device pixels).
   *
   * The persistent UI target keeps its previous content outside @p damage (`LoadOp::Load` plus a
   * scissor), which is what makes a damage-only packet cheap without clearing the page. An empty
   * rectangle is equivalent to the overload above (full repaint, `LoadOp::Clear`).
   */
  bool presentRecording(const std::shared_ptr<const DrawList>& list, const Rect& damage);

  /** Convenience overload for a list the caller keeps alive across the call. */
  bool presentRecording(const DrawList& list);

  /** Copies the persistent UI target into the acquired swapchain image. */
  bool blitToSwapchain(bool waitAcquire);

  /**
   * Reallocates the render target and the swapchain for a new window size.
   *
   * The caller owns the window's events, so it is the caller that calls this: watching for a resize needs a platform event
   * loop, which this layer deliberately does not have.
   */
  bool resize(uint32_t width, uint32_t height);

  /**
   * Re-renders the last presented frame into an offscreen target and reads it back.
   *
   * This is the screenshot path, and it is deliberately a *re-render* rather than a read of the swapchain image: a
   * window's back buffer is not a texture this API can name, and its contents after a swap are undefined. The recording is
   * still available, so drawing it once more into a readable target gives the same picture by construction.
   */
  bool readback(Bitmap* out);

 private:
  WindowSurface();

  /** The shared body of the two `beginFrame` overloads; a null drawable acquires one from the swapchain. */
  graphics::Canvas* beginFrameImpl(void* nativeDrawable);

  bool presentRecordingImpl(const DrawList& list, const Rect* damage = nullptr);

  /** Creates the semaphores, the surface, the swapchain and the window targets of @p device. */
  bool initialize(backend::Device* device, bool ownsDevice, const Configuration& configuration);

  struct Impl;
  std::unique_ptr<Impl> mImpl;
 private:
  bool presentRecordingsImpl(const std::vector<const DrawList*>& lists, const Rect* damage,
    const std::vector<ListItem>* states = nullptr, bool reuseOpenFrame = false);
};

} // namespace graphics::gpu

#endif // CORAL_GRAPHICS_GPU_WINDOWSURFACE_H
