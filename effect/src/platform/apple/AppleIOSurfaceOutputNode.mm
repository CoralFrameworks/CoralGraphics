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

/**
 * @file AppleIOSurfaceOutputNode.cpp
 *
 * The Apple encoder/compositor output: the graph's final frame lands in an IOSurface the caller owns. Metal
 * imports the surface as a writeback `id<MTLTexture>`; OpenGL renders into a `GL_TEXTURE_2D` the GL bridge
 * owns. On macOS the bridge pushes that image into the surface with one GPU blit after the submission; on
 * iOS the 2D texture is the surface, so there is nothing to push. The CPU never touches the pixels.
 */

#include <coral/effect/platform/apple/AppleIOSurfaceOutputNode.h>

#include "AppleIOSurfaceGL.h"
#include "effect/EffectInternal.h"
#include "effect/EffectRenderCore.h"

#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace coral {

struct AppleIOSurfaceOutputNode::State {
  State(std::vector<IOSurfaceRef> destinations, const uint32_t w, const uint32_t h,
          const EffectPixelFormat f, FrameRenderedCallback rendered)
          : surfaces(std::move(destinations)), width(w), height(h), format(f),
            onFrameRendered(std::move(rendered)) {
    for (IOSurfaceRef& surface: surfaces) {
      if (surface != nullptr) CFRetain(surface);
    }
  }

  ~State() {
    for (IOSurfaceRef surface: surfaces) {
      if (surface != nullptr) CFRelease(surface);
    }
  }

  mutable std::mutex mutex;
  std::vector<IOSurfaceRef> surfaces;
  std::atomic<uint32_t> current { 0 };
  uint32_t width = 0;
  uint32_t height = 0;
  EffectPixelFormat format = EffectPixelFormat::BGRA8;
  EffectOutputConfig config;
  FrameRenderedCallback onFrameRendered;
  std::atomic_bool zeroCopy { false };
  std::atomic_bool presentFailed { false };
  std::atomic<uint64_t> frameCount { 0 };
  IOSurfaceRef lastRenderedSurface { nullptr };
};

namespace {

bool isSupportedFormat(const EffectPixelFormat format) noexcept {
  return format == EffectPixelFormat::RGBA8 || format == EffectPixelFormat::BGRA8 ||
         format == EffectPixelFormat::RGBA16F;
}

backend::PixelFormat toBackendFormat(const EffectPixelFormat format) noexcept {
  switch (format) {
    case EffectPixelFormat::RGBA8:
      return backend::PixelFormat::R8G8B8A8_UNORM;
    case EffectPixelFormat::BGRA8:
      return backend::PixelFormat::B8G8R8A8_UNORM;
    case EffectPixelFormat::RGBA16F:
      return backend::PixelFormat::R16G16B16A16_SFLOAT;
    default:
      return backend::PixelFormat::Undefined;
  }
}

uint32_t surfaceDimension(const IOSurfaceRef surface, const bool width) noexcept {
  return surface == nullptr ? 0 : static_cast<uint32_t>(width ? IOSurfaceGetWidth(surface) : IOSurfaceGetHeight(surface));
}

/** @return true when the surface is a bi-planar YUV image, which cannot be written as one RGBA texture. */
bool isBiPlanarYuvSurface(const IOSurfaceRef surface) noexcept {
  if (surface == nullptr) return false;
  const uint32_t format = static_cast<uint32_t>(IOSurfaceGetPixelFormat(surface));
  // '420v', '420f', '420i', 'x420'.
  return format == 0x34323076u || format == 0x34323066u || format == 0x34323069u || format == 0x78343230u;
}

class AppleIOSurfaceOutputRuntime final : public detail::OutputRuntime {
public:
  explicit AppleIOSurfaceOutputRuntime(std::shared_ptr<AppleIOSurfaceOutputNode::State> state)
          : mState(std::move(state)) {}

  ~AppleIOSurfaceOutputRuntime() override { releaseResources(); }

  [[nodiscard]] bool isReady() const noexcept override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    if (mState->surfaces.empty()) return false;
    for (IOSurfaceRef surface: mState->surfaces) {
      if (surface == nullptr) return false;
    }
    return true;
  }

  bool targetSize(const uint32_t sourceWidth, const uint32_t sourceHeight, uint32_t& width,
                  uint32_t& height) const override {
    (void) sourceWidth;
    (void) sourceHeight;
    const std::lock_guard<std::mutex> lock(mState->mutex);
    width = mState->width;
    height = mState->height;
    return width != 0 && height != 0;
  }

  EffectPixelFormat targetFormat() const override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    return mState->format;
  }

  EffectScaleMode targetScaleMode() const override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    return mState->config.scaleMode;
  }

  EffectColor targetLetterboxColor() const override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    return mState->config.letterboxColor;
  }

  bool targetTransform(EffectRotation& rotation, bool& mirrorHorizontal, bool& mirrorVertical) const override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    rotation = mState->config.rotation;
    mirrorHorizontal = mState->config.mirrorHorizontal;
    mirrorVertical = mState->config.mirrorVertical;
    return rotation != EffectRotation::None || mirrorHorizontal || mirrorVertical;
  }

  bool prepare(detail::RenderCore& core, std::string& error) override {
    backend::Device* const device = core.device();
    if (device == nullptr) {
      error = "the IOSurface output has no device";
      return false;
    }

    std::vector<IOSurfaceRef> surfaces;
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::BGRA8;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      surfaces = mState->surfaces;
      width = mState->width;
      height = mState->height;
      format = mState->format;
    }
    if (surfaces.empty() || width == 0 || height == 0) {
      error = "the IOSurface output has no destination surface";
      return false;
    }

    bool alreadyPrepared = mDevice == device && mImported.size() == surfaces.size();
    if (alreadyPrepared) {
      for (const backend::TextureHandle& handle: mImported) {
        if (!handle.valid()) {
          alreadyPrepared = false;
          break;
        }
      }
    }
    if (alreadyPrepared) return true;

    releaseResources();
    mDevice = device;
    mImported.assign(surfaces.size(), backend::TextureHandle::invalid());
    mBridges.assign(surfaces.size(), nullptr);

    const backend::Backend deviceBackend = device->getInfo().backend;
    if (deviceBackend == backend::Backend::Metal) {
      if (!device->supportsNativeTextureImport(backend::NativeTextureKind::IOSurface)) {
        error = "this Metal device cannot import an IOSurface";
        releaseResources();
        return false;
      }
      for (size_t index = 0; index < surfaces.size(); ++index) {
        backend::NativeTextureDescriptor descriptor;
        descriptor.kind = backend::NativeTextureKind::IOSurface;
        descriptor.platformHandle = surfaces[index];
        descriptor.width = width;
        descriptor.height = height;
        descriptor.format = toBackendFormat(format);
        descriptor.writeback = true;
        descriptor.plane = 0;
        if (!backend::isSuccess(device->importNativeTexture(descriptor, &mImported[index])) ||
            !mImported[index].valid()) {
          error = "an IOSurface ring slot could not be imported as a writeback texture";
          releaseResources();
          return false;
        }
      }
      mZeroCopy = true;
    } else if (deviceBackend == backend::Backend::OpenGL) {
      mZeroCopy = true;
      for (size_t index = 0; index < surfaces.size(); ++index) {
        std::string bridgeError;
        mBridges[index] = detail::AppleGLIOSurfaceBridge::create(
                surfaces[index], width, height, format, true, bridgeError);
        if (mBridges[index] == nullptr) {
          error = bridgeError;
          releaseResources();
          return false;
        }
        backend::NativeTextureDescriptor descriptor;
        descriptor.kind = backend::NativeTextureKind::OpenGlTexture;
        descriptor.glTexture = mBridges[index]->texture();
        descriptor.glTarget = 0x0DE1; // GL_TEXTURE_2D; the bridge exposes a 2D name to the engine
        descriptor.width = width;
        descriptor.height = height;
        descriptor.format = toBackendFormat(format);
        if (!backend::isSuccess(device->importNativeTexture(descriptor, &mImported[index])) ||
            !mImported[index].valid()) {
          error = "an OpenGL IOSurface ring slot could not be imported";
          releaseResources();
          return false;
        }
        mZeroCopy = mZeroCopy && mBridges[index]->isZeroCopy();
      }
    } else {
      error = "the IOSurface output supports Metal and OpenGL only";
      releaseResources();
      return false;
    }
    mState->zeroCopy.store(mZeroCopy, std::memory_order_relaxed);
    return true;
  }

  bool consume(detail::FrameContext& context, const detail::FrameView& view, std::string& error) override {
    if (context.commands == nullptr || mImported.empty()) {
      error = "the IOSurface output is not prepared";
      return false;
    }
    const uint32_t index = mState->current.load(std::memory_order_acquire) % mImported.size();
    // Keep the slot with the frame, not with the runtime's latest state: the engine may have more
    // than one submission in flight, and afterSubmit() must publish the slot that consume() wrote.
    mPendingFrames.push_back(PendingFrame{ index, 0 });
    if (!mImported[index].valid()) {
      error = "the current IOSurface ring slot is not prepared";
      return false;
    }
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::BGRA8;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      width = mState->width;
      height = mState->height;
      format = mState->format;
    }
    if (view.width != width || view.height != height) {
      error = "the final frame does not match the IOSurface size";
      return false;
    }
    if (view.format != format) {
      error = "the final frame does not match the IOSurface pixel format";
      return false;
    }
    backend::TextureCopyRegion region;
    region.textureOrigin = { 0, 0, 0 };
    region.size = { width, height, 1 };
    region.mipLevel = 0;
    region.baseArrayLayer = 0;
    region.arrayLayerCount = 1;
    if (!backend::isSuccess(context.commands->copyTextureToTexture(view.texture, mImported[index], region))) {
      mState->presentFailed.store(true, std::memory_order_release);
      error = "the final frame could not be copied into the IOSurface";
      return false;
    }
    mPendingFrames.back().timestampUs = view.timestamp.isValid()
            ? view.timestamp.toTicks(1'000'000) : 0;
    mState->current.store((index + 1) % mImported.size(), std::memory_order_release);
    return true;
  }

  void afterSubmit(const std::shared_ptr<detail::GpuSubmission>& submission) override {
    (void) submission;
    if (mPendingFrames.empty()) return;
    const PendingFrame pending = mPendingFrames.front();
    mPendingFrames.pop_front();
    const uint32_t index = pending.slot;
    // Metal already wrote the surface from the frame's command buffer. OpenGL's macOS normalisation target
    // needs the post-submission blit; iOS only needs the Core Video cache flush.
    if (mDevice != nullptr && mDevice->getInfo().backend == backend::Backend::OpenGL) {
      std::string error;
      if (index >= mBridges.size() || mBridges[index] == nullptr ||
          !mBridges[index]->present(error)) {
        mState->presentFailed.store(true, std::memory_order_release);
        return;
      }
    }
    AppleIOSurfaceOutputNode::FrameRenderedCallback callback;
    IOSurfaceRef surface = nullptr;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      callback = mState->onFrameRendered;
      if (index < mState->surfaces.size()) {
        surface = mState->surfaces[index];
        mState->lastRenderedSurface = surface;
      }
    }
    if (callback != nullptr) callback(index, surface, pending.timestampUs);
    mState->presentFailed.store(false, std::memory_order_release);
    mState->frameCount.fetch_add(1, std::memory_order_relaxed);
  }

  void afterAbort() override {
    mPendingFrames.clear();
  }

  void releaseResources() override {
    if (mDevice != nullptr) {
      for (backend::TextureHandle& handle: mImported) {
        if (handle.valid()) mDevice->destroyTexture(handle);
        handle = backend::TextureHandle::invalid();
      }
    }
    mImported.clear();
    mBridges.clear();
    mPendingFrames.clear();
    mDevice = nullptr;
    mZeroCopy = false;
  }

private:
  std::shared_ptr<AppleIOSurfaceOutputNode::State> mState;
  backend::Device* mDevice = nullptr;
  struct PendingFrame {
    uint32_t slot = 0;
    int64_t timestampUs = 0;
  };
  std::vector<backend::TextureHandle> mImported;
  std::vector<std::shared_ptr<detail::AppleGLIOSurfaceBridge>> mBridges;
  std::deque<PendingFrame> mPendingFrames;
  bool mZeroCopy = false;
};

} // namespace anonymous

AppleIOSurfaceOutputNode::AppleIOSurfaceOutputNode(std::vector<IOSurfaceRef> surfaces,
        const uint32_t width, const uint32_t height, const EffectPixelFormat format,
        FrameRenderedCallback onFrame)
        : EffectOutputNode(),
          mState(std::make_shared<State>(std::move(surfaces), width, height, format,
                  std::move(onFrame))) {
  setOutputRuntime(std::make_shared<AppleIOSurfaceOutputRuntime>(mState));
}

AppleIOSurfaceOutputNode::~AppleIOSurfaceOutputNode() = default;

std::shared_ptr<AppleIOSurfaceOutputNode> AppleIOSurfaceOutputNode::create(IOSurfaceRef const surface,
                                                                           const uint32_t width,
                                                                           const uint32_t height,
                                                                           const EffectPixelFormat format) {
  return createRing({ surface }, width, height, format);
}

std::shared_ptr<AppleIOSurfaceOutputNode> AppleIOSurfaceOutputNode::createRing(
        std::vector<IOSurfaceRef> surfaces, const uint32_t width, const uint32_t height,
        const EffectPixelFormat format, FrameRenderedCallback onFrame) {
  if (surfaces.empty() || !isSupportedFormat(format)) return nullptr;
  const uint32_t resolvedWidth = width != 0 ? width : surfaceDimension(surfaces.front(), true);
  const uint32_t resolvedHeight = height != 0 ? height : surfaceDimension(surfaces.front(), false);
  if (resolvedWidth == 0 || resolvedHeight == 0) return nullptr;
  for (IOSurfaceRef surface: surfaces) {
    if (surface == nullptr || isBiPlanarYuvSurface(surface)) return nullptr;
    if (surfaceDimension(surface, true) != resolvedWidth ||
        surfaceDimension(surface, false) != resolvedHeight) {
      return nullptr;
    }
  }
  return std::shared_ptr<AppleIOSurfaceOutputNode>(new AppleIOSurfaceOutputNode(
          std::move(surfaces), resolvedWidth, resolvedHeight, format, std::move(onFrame)));
}

bool AppleIOSurfaceOutputNode::isReady() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  if (mState->surfaces.empty()) return false;
  for (IOSurfaceRef surface: mState->surfaces) {
    if (surface == nullptr) return false;
  }
  return true;
}

EffectResult AppleIOSurfaceOutputNode::configure(const EffectOutputConfig& config) {
  // The destination's size and pixel layout are properties of the IOSurface, not of this call. Keep the parts that
  // describe how the frame is mapped into it (scale mode, letterbox colour, rotation and mirroring); the size and
  // format are overridden so a default-constructed config cannot turn a BGRA surface into an RGBA one.
  const std::lock_guard<std::mutex> lock(mState->mutex);
  if ((config.width != 0 && config.width != mState->width) ||
      (config.height != 0 && config.height != mState->height)) {
    return EffectResult::InvalidArgument;
  }
  mState->config = config;
  mState->config.width = mState->width;
  mState->config.height = mState->height;
  mState->config.format = mState->format;
  return EffectResult::Success;
}

IOSurfaceRef AppleIOSurfaceOutputNode::surface() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  if (mState->surfaces.empty()) return nullptr;
  return mState->surfaces[mState->current.load(std::memory_order_acquire) %
          mState->surfaces.size()];
}

uint32_t AppleIOSurfaceOutputNode::slotCount() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return static_cast<uint32_t>(mState->surfaces.size());
}

uint32_t AppleIOSurfaceOutputNode::width() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->width;
}

uint32_t AppleIOSurfaceOutputNode::height() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->height;
}

bool AppleIOSurfaceOutputNode::isZeroCopy() const noexcept {
  return mState->zeroCopy.load(std::memory_order_relaxed);
}

IOSurfaceRef AppleIOSurfaceOutputNode::lastRenderedSurface() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->lastRenderedSurface;
}

uint64_t AppleIOSurfaceOutputNode::frameCount() const noexcept {
  return mState->frameCount.load(std::memory_order_relaxed);
}

bool AppleIOSurfaceOutputNode::hasPresentFailure() const noexcept {
  return mState->presentFailed.load(std::memory_order_relaxed);
}

} // namespace coral
