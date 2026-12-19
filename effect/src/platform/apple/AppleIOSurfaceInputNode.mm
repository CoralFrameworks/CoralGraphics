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
 * @file AppleIOSurfaceInputNode.cpp
 *
 * The Apple input: an IOSurface is handed to the graph through the engine's texture import. Metal wraps the
 * surface as an `id<MTLTexture>`; OpenGL goes through `AppleGLIOSurfaceBridge`, which is zero-copy on iOS and
 * one GPU blit on macOS. The producer's surface is retained by the queue, not copied.
 */

#include <coral/effect/platform/apple/AppleIOSurfaceInputNode.h>

#include "AppleIOSurfaceGL.h"
#include "effect/EffectRenderCore.h"

#include <TargetConditionals.h>

#include <deque>
#include <unordered_map>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace coral {

struct AppleIOSurfaceInputNode::State {
  struct Queued {
    IOSurfaceRef surface = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::BGRA8;
    RenderTime timestamp;
    bool hasTimestamp = false;
    bool bt709 = true;
    bool fullRange = false;
    bool p010 = false;
    bool hdr = false;
    EffectHdrTransfer hdrTransfer = EffectHdrTransfer::PQ;
    uint32_t maxCll = 0;
    uint32_t maxFall = 0;
    uint64_t version = 0;
    std::shared_ptr<void> lifetime;
  };

  State(IOSurfaceRef source, const uint32_t w, const uint32_t h, const EffectPixelFormat f, const uint32_t depth)
          : surface(source), width(w), height(h), format(f), capacity(depth == 0 ? 1 : depth) {
    if (surface != nullptr) CFRetain(surface);
  }

  ~State() {
    if (surface != nullptr) CFRelease(surface);
    for (const Queued& entry : queue) {
      if (entry.surface != nullptr) CFRelease(entry.surface);
    }
  }

  mutable std::mutex mutex;
  IOSurfaceRef surface = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  EffectPixelFormat format = EffectPixelFormat::BGRA8;
  EffectPixelFormat gpuOutputFormat = EffectPixelFormat::RGBA8;
  bool repeat = true;
  bool bt709 = true;
  bool fullRange = false;
  uint64_t version = 0;
  RenderTime timestamp;
  bool hasTimestamp = false;
  std::deque<Queued> queue;
  uint32_t capacity = 4;
  EffectBackpressureMode backpressure = EffectBackpressureMode::DropOldest;
  std::atomic_bool zeroCopy { false };
};

namespace {

bool isSupportedFormat(const EffectPixelFormat format) noexcept {
  return format == EffectPixelFormat::RGBA8 || format == EffectPixelFormat::BGRA8 ||
         format == EffectPixelFormat::RGBA16F || format == EffectPixelFormat::YUV420;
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

/**
 * @return true when the surface carries a bi-planar YUV video image.
 *
 * Those are the frames a hardware decoder produces by default ('420v'/'420f'), and they are not importable as
 * one RGBA texture: a YUV import needs two planes and a conversion shader. Refusing them by name is what turns
 * "the import failed" into a message the caller can act on (decode to BGRA, or use the CPU plane path).
 */
bool isBiPlanarYuvSurface(const IOSurfaceRef surface) noexcept {
  if (surface == nullptr) return false;
  const uint32_t format = static_cast<uint32_t>(IOSurfaceGetPixelFormat(surface));
  // '420v', '420f', '420i', 'x420', in the four-character code's big-endian order.
  return format == 0x34323076u || format == 0x34323066u || format == 0x34323069u || format == 0x78343230u;
}

/** Whether the surface is the 8-bit bi-planar NV12 layout this input can convert. */
bool isNv12Surface(const IOSurfaceRef surface) noexcept {
  if (surface == nullptr) return false;
  const uint32_t format = static_cast<uint32_t>(IOSurfaceGetPixelFormat(surface));
  // '420v'/'420f' (8-bit video/full range) and 'x420' (10-bit P010 video range).
  return format == 0x34323076u || format == 0x34323066u || format == 0x78343230u;
}

/** Whether the surface's NV12 samples are full range ('420f'). */
bool isFullRangeNv12(const IOSurfaceRef surface) noexcept {
  return surface != nullptr && static_cast<uint32_t>(IOSurfaceGetPixelFormat(surface)) == 0x34323066u;
}

bool isP010Surface(const IOSurfaceRef surface) noexcept {
  return surface != nullptr && static_cast<uint32_t>(IOSurfaceGetPixelFormat(surface)) == 0x78343230u;
}

/** The node's public entry points all agree on what a valid surface/format/extent is. */
bool validDescription(const IOSurfaceRef surface, const uint32_t width, const uint32_t height,
                      const EffectPixelFormat format) noexcept {
  if (surface == nullptr || width == 0 || height == 0 || !isSupportedFormat(format)) return false;
  if (surfaceDimension(surface, true) != width || surfaceDimension(surface, false) != height) return false;
  if (format == EffectPixelFormat::YUV420) {
    return isNv12Surface(surface);
  }
  // A single-plane RGBA/BGRA/RGBA16F import cannot take a bi-planar surface.
  return !isBiPlanarYuvSurface(surface);
}

class AppleIOSurfaceRuntime final : public detail::InputRuntime {
public:
  explicit AppleIOSurfaceRuntime(std::shared_ptr<AppleIOSurfaceInputNode::State> state)
          : mState(std::move(state)) {}

  ~AppleIOSurfaceRuntime() override { releaseResources(); }

  bool produce(detail::FrameContext& context, detail::FrameView& view, EffectFrame& metadata,
               std::string& error) override {
    if (context.core == nullptr) {
      error = "the IOSurface input has no render context";
      return false;
    }
    pollRetired();

    AppleIOSurfaceInputNode::State::Queued queued;
    EffectPixelFormat gpuOutputFormat = EffectPixelFormat::RGBA8;
    bool fromQueue = false;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      if (!mState->queue.empty()) {
        queued = std::move(mState->queue.front());
        mState->queue.pop_front();
        fromQueue = true;
      } else {
        queued.surface = mState->surface;
        queued.width = mState->width;
        queued.height = mState->height;
        queued.format = mState->format;
        queued.bt709 = mState->bt709;
        queued.fullRange = mState->fullRange;
        queued.version = mState->version;
        queued.timestamp = mState->timestamp;
        queued.hasTimestamp = mState->hasTimestamp;
        if (queued.surface != nullptr) CFRetain(queued.surface);
      }
      gpuOutputFormat = mState->gpuOutputFormat;
    }
    // The queue entry owns a reference; the frame holds it until the import below has retained the surface on
    // its own (a Metal texture keeps the surface alive, the GL bridge keeps a CF reference).
    struct SurfaceReference {
      IOSurfaceRef surface = nullptr;
      ~SurfaceReference() {
        if (surface != nullptr) CFRelease(surface);
      }
    } reference { queued.surface };

    if (queued.surface == nullptr || queued.width == 0 || queued.height == 0) {
      // No frame has been submitted yet: an empty error means "try again next frame", which is what a live
      // producer needs on the ticks before its first surface arrives.
      return false;
    }

    if (fromQueue) {
      // The engine renders at the display cadence while the source is slower, so it keeps sampling the
      // image of the last produced frame until a new one arrives (the queue above was empty on those
      // ticks). The producer's token is what keeps the decoder from recycling the pixel buffer behind
      // that image, so it must survive `afterSubmit()`; it is only retired once the replacement has
      // reached submission, against the submission that sampled it. `queued.lifetime` is copied rather
      // than moved because the NV12 conversion path below also keeps it until its converted image is
      // replaced.
      if (mPreviousLifetime != nullptr) {
        // A previous frame was produced but aborted before submission; its image never reached the
        // screen, so its token is only waiting for the last submission that sampled it.
        Retired retired;
        retired.submission = mLastSubmission;
        retired.lifetime = std::move(mPreviousLifetime);
        mRetired.push_back(std::move(retired));
      }
      mPreviousLifetime = std::move(mFrameLifetime);
      mFrameLifetime = queued.lifetime;
    }

    mDevice = context.core->device();
    if (mDevice == nullptr) {
      error = "the IOSurface input has no device";
      return false;
    }

    const RenderTime effectiveTimestamp = queued.hasTimestamp ? queued.timestamp : context.timestamp;
    const backend::Backend deviceBackend = mDevice->getInfo().backend;
    if (deviceBackend == backend::Backend::Metal) {
      if (queued.format == EffectPixelFormat::YUV420) {
        if (!produceMetalNv12(context, queued, effectiveTimestamp, view, metadata, error,
              gpuOutputFormat)) return false;
      } else if (!produceMetal(context, queued, effectiveTimestamp, view, metadata, error)) {
        return false;
      }
    } else if (deviceBackend == backend::Backend::OpenGL) {
      if (queued.format == EffectPixelFormat::YUV420) {
        error = "the IOSurface NV12 input needs the Metal backend; request BGRA for OpenGL";
        return false;
      }
      if (!produceOpenGL(context, queued, effectiveTimestamp, view, metadata, error)) return false;
    } else {
      error = "the IOSurface input supports Metal and OpenGL only";
      return false;
    }
    mState->zeroCopy.store(mZeroCopy, std::memory_order_relaxed);
    return true;
  }

  void setBackpressure(const EffectBackpressureMode mode) override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    mState->backpressure = mode;
  }

  void afterSubmit(const std::shared_ptr<detail::GpuSubmission>& submission) override {
    // The current image's producer token stays alive: the engine's `repeatLastFrame` path can hand
    // the previous FrameView to the next frame, and the graph keeps sampling the image until a new
    // frame replaces it. Releasing the token here would let the producer (VideoToolbox) recycle the
    // pixel buffer and overwrite the picture with a much later frame while it is still on screen.
    // Only the image that this submission replaced is retired, once that submission has completed.
    if (mPreviousLifetime != nullptr) {
      Retired retired;
      retired.submission = submission;
      retired.lifetime = std::move(mPreviousLifetime);
      mRetired.push_back(std::move(retired));
    }
    mLastSubmission = submission;
    pollRetired();
  }

  void afterAbort() override {
    // The produced image is still a valid surface, and the next frame may repeat the previous image;
    // only the aborted frame's token belongs to nothing. Promote the image that is still on screen so
    // a repeat keeps protecting it.
    mFrameLifetime.reset();
    mFrameLifetime = std::move(mPreviousLifetime);
    retireNv12(nullptr);
    mConverted.reset();
    mConvertedVersion = 0;
    mConvertedSurface = nullptr;
  }

  void releaseResources() override {
    mFrameLifetime.reset();
    mPreviousLifetime.reset();
    // The imported wrappers are owned by the cache now; clearing `mImported` first keeps
    // retireCurrent from destroying a handle the cache loop below also owns.
    mImported = backend::TextureHandle::invalid();
    mImportedSurface = nullptr;
    mImportedVersion = 0;
    retireCurrent(nullptr, true);
    for (const Retired& retired : mRetired) {
      if (mDevice != nullptr && retired.texture.valid()) mDevice->destroyTexture(retired.texture);
    }
    mRetired.clear();
    for (auto& entry : mImportCache) {
      if (mDevice != nullptr && entry.second.texture.valid()) {
        mDevice->destroyTexture(entry.second.texture);
      }
    }
    mImportCache.clear();
    mImported = backend::TextureHandle::invalid();
    mImportedSurface = nullptr;
    mImportedVersion = 0;
    retireNv12(nullptr);
    mConverted.reset();
    mConvertedVersion = 0;
    mConvertedSurface = nullptr;
    mDevice = nullptr;
    mLastSubmission.reset();
  }

private:
  struct CachedImport {
    backend::TextureHandle texture = backend::TextureHandle::invalid();
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::BGRA8;
  };

  struct Retired {
    backend::TextureHandle texture = backend::TextureHandle::invalid();
    std::shared_ptr<detail::AppleGLIOSurfaceBridge> bridge;
    std::shared_ptr<detail::GpuSubmission> submission;
    /**
     * Producer token held until the submission that sampled the surface completed. For the NV12 path
     * this is a CoreVideo retain of the decoder's pixel buffer, not the decoder's own wrapper, so it
     * stays safe even if the decoder has already been destroyed.
     */
    std::shared_ptr<void> lifetime;
  };

  bool produceMetal(detail::FrameContext& context, const AppleIOSurfaceInputNode::State::Queued& queued,
                    const RenderTime timestamp, detail::FrameView& view, EffectFrame& metadata,
                    std::string& error) {
    if (!mDevice->supportsNativeTextureImport(backend::NativeTextureKind::IOSurface)) {
      error = "this Metal device cannot import an IOSurface";
      return false;
    }
    // The engine renders at the display cadence while a 25 fps source stays on one image. Importing a
    // new wrapper for the same surface on every repeat leaked a descriptor/GPU allocation per tick
    // (the soak measured a steady IOAccelerator growth); reuse the wrapper until a new producer
    // surface arrives. VideoToolbox rotates a small pool of CVPixelBuffers, so the cache keeps one
    // wrapper per surface instead of one per decoded frame.
    const auto cached = mImportCache.find(queued.surface);
    if (cached != mImportCache.end() && cached->second.width == queued.width &&
        cached->second.height == queued.height && cached->second.format == queued.format) {
      mImported = cached->second.texture;
      mImportedSurface = queued.surface;
      mImportedWidth = queued.width;
      mImportedHeight = queued.height;
      mImportedFormat = queued.format;
      view.texture = mImported;
      view.width = queued.width;
      view.height = queued.height;
      view.format = queued.format;
      view.colorSpace = EffectColorSpace::SRGB;
      view.timestamp = timestamp;
      view.external = true;
      metadata = detail::FrameAccess::make(detail::allocateFrameId(context), queued.width,
              queued.height, queued.format, EffectColorSpace::SRGB, timestamp);
      return true;
    }
    // A new import: the wrapper shares the surface's storage, so this is a descriptor and a
    // retained surface, not a copy.
    backend::NativeTextureDescriptor descriptor;
    descriptor.kind = backend::NativeTextureKind::IOSurface;
    descriptor.platformHandle = queued.surface;
    descriptor.width = queued.width;
    descriptor.height = queued.height;
    descriptor.format = toBackendFormat(queued.format);
    descriptor.plane = 0;
    backend::TextureHandle imported = backend::TextureHandle::invalid();
    const backend::Result result = mDevice->importNativeTexture(descriptor, &imported);
    if (!backend::isSuccess(result) || !imported.valid()) {
      error = "the IOSurface could not be imported (backend result " + std::to_string(static_cast<int>(result)) + ")";
      return false;
    }
    // The previous frame's wrapper is still readable by that frame's GPU work; hand it to the retire list rather
    // than destroying it here.
    mImported = imported;
    mImportedSurface = queued.surface;
    mImportedWidth = queued.width;
    mImportedHeight = queued.height;
    mImportedFormat = queued.format;
    mImportedVersion = queued.version;
    mZeroCopy = true;
    // Keep only the small set of surfaces VideoToolbox is currently rotating through. Every cached
    // MTLTexture keeps its IOSurface at use-count > 0, which freezes a slot in the decoder's
    // CVPixelBufferPool; a 48-entry cache made the pool allocate a fresh surface instead of reusing
    // one. Four entries cover the normal decode/convert/present depth while letting the pool recycle
    // everything older; evicted wrappers are retired until the submission that sampled them finishes.
    if (mImportCache.size() >= 4) {
      for (auto it = mImportCache.begin(); it != mImportCache.end();) {
        if (it->first == queued.surface) {
          ++it;
          continue;
        }
        if (it->second.texture.valid()) {
          // Keep the evicted wrapper alive until the submission that may still sample it has
          // completed; pollRetired destroys it then.
          Retired retired;
          retired.texture = it->second.texture;
          retired.submission = mLastSubmission;
          mRetired.push_back(std::move(retired));
        }
        it = mImportCache.erase(it);
        break;
      }
    }
    mImportCache[queued.surface] = CachedImport{ imported, queued.width, queued.height, queued.format };

    view.texture = mImported;
    view.width = queued.width;
    view.height = queued.height;
    view.format = queued.format;
    view.colorSpace = EffectColorSpace::SRGB;
    view.timestamp = timestamp;
    view.external = true;
    metadata = detail::FrameAccess::make(detail::allocateFrameId(context), queued.width, queued.height,
            queued.format, EffectColorSpace::SRGB, timestamp);
    return true;
  }

  bool produceMetalNv12(detail::FrameContext& context,
                        const AppleIOSurfaceInputNode::State::Queued& queued,
                        const RenderTime timestamp, detail::FrameView& view, EffectFrame& metadata,
                        std::string& error, const EffectPixelFormat gpuOutputFormat) {
    if (!mDevice->supportsNativeTextureImport(backend::NativeTextureKind::IOSurface)) {
      error = "this Metal device cannot import an IOSurface";
      return false;
    }
    if (queued.surface == nullptr || !isNv12Surface(queued.surface)) {
      error = "the submitted IOSurface is not bi-planar 4:2:0";
      return false;
    }

    // The engine renders faster than the producer. Once the surface behind the current version has been
    // converted, later ticks repeat that image; running the conversion again would add a needless
    // full-screen pass per refresh and make the preview look irregular.
    if (mConverted.isValid() && mConvertedVersion == queued.version &&
        mConvertedSurface == queued.surface) {
      view = mConverted.view();
      view.timestamp = timestamp;
      view.external = false;
      metadata = detail::FrameAccess::make(detail::allocateFrameId(context), queued.width, queued.height,
              EffectPixelFormat::RGBA8, EffectColorSpace::SRGB, timestamp);
      return true;
    }

    const uint32_t chromaWidth = (queued.width + 1) / 2;
    const uint32_t chromaHeight = (queued.height + 1) / 2;

    backend::TextureHandle luma = backend::TextureHandle::invalid();
    backend::NativeTextureDescriptor lumaDescriptor;
    lumaDescriptor.kind = backend::NativeTextureKind::IOSurface;
    lumaDescriptor.platformHandle = queued.surface;
    lumaDescriptor.width = queued.width;
    lumaDescriptor.height = queued.height;
    lumaDescriptor.format = queued.p010 ? backend::PixelFormat::R16_UNORM
                                        : backend::PixelFormat::R8_UNORM;
    lumaDescriptor.plane = 0;
    backend::Result result = mDevice->importNativeTexture(lumaDescriptor, &luma);
    if (!backend::isSuccess(result) || !luma.valid()) {
      error = "the NV12 luma plane could not be imported";
      return false;
    }

    backend::TextureHandle chroma = backend::TextureHandle::invalid();
    backend::NativeTextureDescriptor chromaDescriptor;
    chromaDescriptor.kind = backend::NativeTextureKind::IOSurface;
    chromaDescriptor.platformHandle = queued.surface;
    chromaDescriptor.width = chromaWidth;
    chromaDescriptor.height = chromaHeight;
    chromaDescriptor.format = queued.p010 ? backend::PixelFormat::R16G16_UNORM
                                          : backend::PixelFormat::R8G8_UNORM;
    chromaDescriptor.plane = 1;
    result = mDevice->importNativeTexture(chromaDescriptor, &chroma);
    if (!backend::isSuccess(result) || !chroma.valid()) {
      if (luma.valid()) mDevice->destroyTexture(luma);
      error = "the NV12 chroma plane could not be imported";
      return false;
    }

    // The previous frame's plane textures and the decoder buffer behind them may still be read by its
    // commands; retire them now that the new import is ready, exactly as the single-plane path does.
    retireNv12(mLastSubmission);
    mNv12Textures[0] = luma;
    mNv12Textures[1] = chroma;
    mNv12Lifetime = queued.lifetime;

    if (!context.core->convertYuvNv12Textures(context.commands, luma, chroma,
            backend::TextureViewHandle::invalid(), backend::TextureViewHandle::invalid(),
            queued.width, queued.height, queued.bt709, !queued.bt709, queued.fullRange, queued.p010,
            queued.hdr, queued.hdrTransfer, gpuOutputFormat, EffectToneMapMode::Auto, 1.0f, 0.0f,
            queued.maxCll, queued.maxFall, mConverted, error)) {
      return false;
    }
    mConvertedVersion = queued.version;
    mConvertedSurface = queued.surface;
    mZeroCopy = true;

    view = mConverted.view();
    view.timestamp = timestamp;
    view.external = false;
    metadata = detail::FrameAccess::make(detail::allocateFrameId(context), queued.width, queued.height,
            gpuOutputFormat, EffectColorSpace::SRGB, timestamp);
    return true;
  }

  void retireNv12(const std::shared_ptr<detail::GpuSubmission>& submission) {
    bool lifetimeAttached = false;
    for (backend::TextureHandle& texture : mNv12Textures) {
      if (!texture.valid()) continue;
      if (mDevice == nullptr || submission == nullptr) {
        if (mDevice != nullptr) mDevice->destroyTexture(texture);
      } else {
        Retired retired;
        retired.texture = texture;
        retired.submission = submission;
        if (!lifetimeAttached) {
          retired.lifetime = std::move(mNv12Lifetime);
          lifetimeAttached = true;
        }
        mRetired.push_back(std::move(retired));
      }
      texture = backend::TextureHandle::invalid();
    }
    mNv12Lifetime.reset();
    mConvertedVersion = 0;
    mConvertedSurface = nullptr;
  }

  bool produceOpenGL(detail::FrameContext& context, const AppleIOSurfaceInputNode::State::Queued& queued,
                     const RenderTime timestamp, detail::FrameView& view, EffectFrame& metadata,
                     std::string& error) {
    if (mBridge == nullptr || mBridgeSurface != queued.surface || mBridgeWidth != queued.width ||
        mBridgeHeight != queued.height || mBridgeFormat != queued.format) {
      std::string bridgeError;
      auto bridge = detail::AppleGLIOSurfaceBridge::create(queued.surface, queued.width, queued.height,
              queued.format, false, bridgeError);
      if (bridge == nullptr) {
        error = bridgeError;
        return false;
      }
      // Replace the previous bridge only after the new one exists, and retire it against the last submission
      // so its GL textures are not deleted under an in-flight frame.
      retireCurrent(mLastSubmission, true);
      mBridge = std::move(bridge);
      mBridgeSurface = queued.surface;
      mBridgeWidth = queued.width;
      mBridgeHeight = queued.height;
      mBridgeFormat = queued.format;
      mZeroCopy = mBridge->isZeroCopy();
    }

    if (!mImported.valid()) {
      backend::NativeTextureDescriptor descriptor;
      descriptor.kind = backend::NativeTextureKind::OpenGlTexture;
      descriptor.glTexture = mBridge->texture();
      descriptor.glTarget = 0x0DE1; // GL_TEXTURE_2D; the bridge only exposes a 2D name to the engine
      descriptor.width = queued.width;
      descriptor.height = queued.height;
      descriptor.format = toBackendFormat(queued.format);
      backend::TextureHandle imported = backend::TextureHandle::invalid();
      const backend::Result result = mDevice->importNativeTexture(descriptor, &imported);
      if (!backend::isSuccess(result) || !imported.valid()) {
        error = "the OpenGL IOSurface texture could not be imported";
        return false;
      }
      mImported = imported;
      mZeroCopy = mBridge->isZeroCopy();
    }

    // On macOS the 2D image is a copy of the surface and has to be refreshed for the current contents. On iOS the
    // texture is the surface itself and this is a cache flush.
    std::string refreshError;
    if (!mBridge->refresh(refreshError)) {
      error = refreshError;
      return false;
    }

    view.texture = mImported;
    view.width = queued.width;
    view.height = queued.height;
    view.format = queued.format;
    view.colorSpace = EffectColorSpace::SRGB;
    view.timestamp = timestamp;
    view.external = true;
    metadata = detail::FrameAccess::make(detail::allocateFrameId(context), queued.width, queued.height,
            queued.format, EffectColorSpace::SRGB, timestamp);
    return true;
  }

  void retireCurrent(const std::shared_ptr<detail::GpuSubmission>& submission, const bool destroyBridge) {
    if (!mImported.valid() && mBridge == nullptr) return;
    Retired retired;
    retired.texture = mImported;
    if (destroyBridge) retired.bridge = std::move(mBridge);
    retired.submission = submission;
    mImported = backend::TextureHandle::invalid();
    mImportedSurface = nullptr;
    mImportedVersion = 0;
    mBridge.reset();
    mBridgeSurface = nullptr;
    mBridgeWidth = 0;
    mBridgeHeight = 0;
    if (mDevice == nullptr || submission == nullptr) {
      if (mDevice != nullptr && retired.texture.valid()) mDevice->destroyTexture(retired.texture);
      return;
    }
    mRetired.push_back(std::move(retired));
  }

  void pollRetired() {
    if (mDevice == nullptr) return;
    for (auto it = mRetired.begin(); it != mRetired.end();) {
      if (it->submission == nullptr || it->submission->isDone()) {
        if (it->texture.valid()) mDevice->destroyTexture(it->texture);
        it = mRetired.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::shared_ptr<AppleIOSurfaceInputNode::State> mState;
  backend::Device* mDevice = nullptr;
  backend::TextureHandle mImported = backend::TextureHandle::invalid();
  IOSurfaceRef mImportedSurface = nullptr;
  uint32_t mImportedWidth = 0;
  uint32_t mImportedHeight = 0;
  EffectPixelFormat mImportedFormat = EffectPixelFormat::BGRA8;
  uint64_t mImportedVersion = 0;
  std::shared_ptr<detail::AppleGLIOSurfaceBridge> mBridge;
  IOSurfaceRef mBridgeSurface = nullptr;
  uint32_t mBridgeWidth = 0;
  uint32_t mBridgeHeight = 0;
  EffectPixelFormat mBridgeFormat = EffectPixelFormat::BGRA8;
  bool mZeroCopy = false;
  std::shared_ptr<detail::GpuSubmission> mLastSubmission;
  /** The producer token of the image the graph is currently sampling and may repeat. */
  std::shared_ptr<void> mFrameLifetime;
  /** The image this frame replaced; retired after the submission it was replaced by. */
  std::shared_ptr<void> mPreviousLifetime;
  detail::FrameLease mConverted;
  uint64_t mConvertedVersion = 0;
  IOSurfaceRef mConvertedSurface = nullptr;
  std::shared_ptr<void> mNv12Lifetime;
  backend::TextureHandle mNv12Textures[2] = { backend::TextureHandle::invalid(),
                                               backend::TextureHandle::invalid() };
  std::vector<Retired> mRetired;
  /** One imported Metal wrapper per decoder surface, reused while that CVPixelBuffer is recycled. */
  std::unordered_map<IOSurfaceRef, CachedImport> mImportCache;
};

} // namespace anonymous

AppleIOSurfaceInputNode::AppleIOSurfaceInputNode(IOSurfaceRef const surface, const uint32_t width,
                                                 const uint32_t height, const EffectPixelFormat format,
                                                 const uint32_t queueDepth)
        : EffectInputNode(), mState(std::make_shared<State>(surface, width, height, format, queueDepth)) {
  setInputRuntime(std::make_shared<AppleIOSurfaceRuntime>(mState));
}

AppleIOSurfaceInputNode::~AppleIOSurfaceInputNode() = default;

std::shared_ptr<AppleIOSurfaceInputNode> AppleIOSurfaceInputNode::create(IOSurfaceRef const surface,
                                                                         const uint32_t width,
                                                                         const uint32_t height,
                                                                         const EffectPixelFormat format,
                                                                         const uint32_t queueDepth) {
  if (surface == nullptr) return nullptr;
  const uint32_t resolvedWidth = width != 0 ? width : surfaceDimension(surface, true);
  const uint32_t resolvedHeight = height != 0 ? height : surfaceDimension(surface, false);
  if (!validDescription(surface, resolvedWidth, resolvedHeight, format)) return nullptr;
  return std::shared_ptr<AppleIOSurfaceInputNode>(
          new AppleIOSurfaceInputNode(surface, resolvedWidth, resolvedHeight, format, queueDepth));
}

std::shared_ptr<AppleIOSurfaceInputNode> AppleIOSurfaceInputNode::create(const uint32_t width,
                                                                         const uint32_t height,
                                                                         const EffectPixelFormat format,
                                                                         const uint32_t queueDepth) {
  if (width == 0 || height == 0 || !isSupportedFormat(format)) return nullptr;
  return std::shared_ptr<AppleIOSurfaceInputNode>(
          new AppleIOSurfaceInputNode(nullptr, width, height, format, queueDepth));
}

bool AppleIOSurfaceInputNode::hasFrame() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->surface != nullptr;
}

bool AppleIOSurfaceInputNode::repeatLastFrame() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->repeat;
}

void AppleIOSurfaceInputNode::setRepeatLastFrame(const bool repeat) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->repeat = repeat;
}

uint32_t AppleIOSurfaceInputNode::width() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->width;
}

uint32_t AppleIOSurfaceInputNode::height() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->height;
}

EffectResult AppleIOSurfaceInputNode::submitSurface(
    IOSurfaceRef const surface, const uint32_t width, const uint32_t height,
    const EffectPixelFormat format, const RenderTime timestamp, std::shared_ptr<void> lifetime,
    const bool bt709, const bool fullRange, const bool p010, const bool hdr,
    const EffectHdrTransfer hdrTransfer, const uint32_t maxCll, const uint32_t maxFall) {
  if (!isSupportedFormat(format)) return EffectResult::Unsupported;
  if (!validDescription(surface, width, height, format)) return EffectResult::InvalidArgument;

  const std::lock_guard<std::mutex> lock(mState->mutex);
  if (mState->queue.size() >= mState->capacity) {
    if (mState->backpressure == EffectBackpressureMode::Block) return EffectResult::Busy;
    State::Queued& oldest = mState->queue.front();
    if (oldest.surface != nullptr) CFRelease(oldest.surface);
    mState->queue.pop_front();
  }
  CFRetain(surface);
  State::Queued queued;
  queued.surface = surface;
  queued.width = width;
  queued.height = height;
  queued.format = format;
  queued.bt709 = bt709;
  queued.fullRange = fullRange;
  queued.p010 = p010 || isP010Surface(surface);
  queued.hdr = hdr;
  queued.hdrTransfer = hdrTransfer;
  queued.maxCll = maxCll;
  queued.maxFall = maxFall;
  queued.version = ++mState->version;
  queued.timestamp = timestamp;
  queued.hasTimestamp = timestamp.isValid();
  queued.lifetime = std::move(lifetime);
  mState->queue.push_back(std::move(queued));

  // The most recent submission is also the "current" surface, exactly as `AndroidHardwareBufferInputNode` keeps
  // its buffer and `WindowsD3D11InputNode` keeps its texture: after the queue drains, a frame still samples the
  // newest image instead of reporting "no frame", and the metadata getters answer with the newest description.
  CFRetain(surface);
  if (mState->surface != nullptr) CFRelease(mState->surface);
  mState->surface = surface;
  mState->width = width;
  mState->height = height;
  mState->format = format;
  mState->bt709 = bt709;
  mState->fullRange = fullRange;
  mState->timestamp = timestamp;
  mState->hasTimestamp = timestamp.isValid();
  return EffectResult::Success;
}

EffectResult AppleIOSurfaceInputNode::setSurface(IOSurfaceRef const surface, const uint32_t width,
                                                const uint32_t height, const EffectPixelFormat format) {
  if (!isSupportedFormat(format)) return EffectResult::Unsupported;
  const uint32_t resolvedWidth = width != 0 ? width : surfaceDimension(surface, true);
  const uint32_t resolvedHeight = height != 0 ? height : surfaceDimension(surface, false);
  if (!validDescription(surface, resolvedWidth, resolvedHeight, format)) return EffectResult::InvalidArgument;
  // A surface alone carries no colour metadata; the bi-planar convention is BT.709, full range for 420f.
  const bool bt709 = true;
  const bool fullRange = format == EffectPixelFormat::YUV420 && isFullRangeNv12(surface);

  const std::lock_guard<std::mutex> lock(mState->mutex);
  CFRetain(surface);
  for (const State::Queued& entry : mState->queue) {
    if (entry.surface != nullptr) CFRelease(entry.surface);
  }
  mState->queue.clear();
  if (mState->surface != nullptr) CFRelease(mState->surface);
  mState->surface = surface;
  mState->width = resolvedWidth;
  mState->height = resolvedHeight;
  mState->format = format;
  mState->bt709 = bt709;
  mState->fullRange = fullRange;
  ++mState->version;
  mState->timestamp = {};
  mState->hasTimestamp = false;
  return EffectResult::Success;
}

EffectResult AppleIOSurfaceInputNode::submit(IOSurfaceRef const surface, const uint32_t width,
                                             const uint32_t height, const EffectPixelFormat format,
                                             const RenderTime timestamp, std::shared_ptr<void> lifetime) {
  const bool bt709 = true;
  const bool fullRange = format == EffectPixelFormat::YUV420 && isFullRangeNv12(surface);
  return submitSurface(surface, width, height, format, timestamp, std::move(lifetime), bt709,
                       fullRange);
}

void AppleIOSurfaceInputNode::setGpuOutputFormat(const EffectPixelFormat format) {
  if (format != EffectPixelFormat::RGBA8 && format != EffectPixelFormat::RGBA16F) return;
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->gpuOutputFormat = format;
}

EffectPixelFormat AppleIOSurfaceInputNode::gpuOutputFormat() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->gpuOutputFormat;
}

EffectResult AppleIOSurfaceInputNode::submit(const PixelBufferView& view) {
  if (view.nativeKind != NativeHandleKind::IOSurface || view.nativeHandle == nullptr) {
    return EffectResult::Unsupported;
  }
  if (view.waitToken != nullptr && !view.waitToken->wait(2000000000ull)) {
    return EffectResult::Busy;
  }
  return submitSurface(static_cast<IOSurfaceRef>(view.nativeHandle), view.width, view.height,
    view.format, view.timestamp, view.lifetime, view.bt709, view.fullRange, view.p010, view.hdr,
    view.hdrTransfer, view.hdrMaxContentLightLevel, view.hdrMaxFrameAverageLightLevel);
}

void AppleIOSurfaceInputNode::setTimestamp(const RenderTime timestamp) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->timestamp = timestamp;
  mState->hasTimestamp = timestamp.isValid();
}

bool AppleIOSurfaceInputNode::isZeroCopy() const noexcept {
  return mState->zeroCopy.load(std::memory_order_relaxed);
}

} // namespace coral
