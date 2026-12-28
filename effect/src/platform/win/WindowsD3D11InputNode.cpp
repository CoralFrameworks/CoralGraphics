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
 * @file WindowsD3D11InputNode.cpp
 *
 * A shared D3D11 texture as an engine input. The fast path imports the shared NT handle into the engine's
 * Vulkan device; the fallback copies through a D3D11 staging texture and uploads the pixels, which is
 * what keeps the node usable on the OpenGL backend.
 */

#include "effect/EffectInternal.h"
#include "effect/EffectRenderCore.h"

#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <coral/effect/platform/win/WindowsD3D11InputNode.h>

#include <minilog/log.h>

#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace coral {

struct WindowsD3D11InputNode::State {
  struct QueuedTexture {
    ComPtr<ID3D11Texture2D> texture;
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::RGBA8;
    uint32_t subresource = 0;
    RenderTime timestamp;
    uint32_t version = 0;
    std::shared_ptr<void> lifetime;
    bool p010 = false;
    bool fullRange = false;
    bool bt709 = false;
    bool bt2020 = false;
    bool hdr = false;
    EffectHdrTransfer hdrTransfer = EffectHdrTransfer::PQ;
    uint32_t maxCll = 0;
    uint32_t maxFall = 0;
  };

  State(ID3D11Texture2D* source, const uint32_t w, const uint32_t h, const EffectPixelFormat f,
        const uint32_t depth)
          : texture(source), width(w), height(h), format(f), capacity(depth == 0 ? 1 : depth) {
    if (texture != nullptr) texture->AddRef();
  }

  ~State() {
    if (texture != nullptr) texture->Release();
  }

  mutable std::mutex mutex;
  ID3D11Texture2D* texture = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  EffectPixelFormat format = EffectPixelFormat::RGBA8;
  uint32_t version = 1;
  bool repeat = true;
  RenderTime timestamp;
  bool hasTimestamp = false;
  EffectToneMapMode toneMapMode = EffectToneMapMode::Auto;
  float exposure = 1.0f;
  float paperWhiteNits = 0.0f;
  bool lastP010 = false;
  bool lastFullRange = false;
  bool lastBt709 = false;
  uint32_t lastSubresource = 0;
  bool lastBt2020 = false;
  bool lastHdr = false;
  EffectHdrTransfer lastHdrTransfer = EffectHdrTransfer::PQ;
  uint32_t lastMaxCll = 0;
  uint32_t lastMaxFall = 0;
  EffectPixelFormat gpuOutputFormat = EffectPixelFormat::RGBA8;
  std::deque<QueuedTexture> queue;
  uint32_t capacity = 4;
  EffectBackpressureMode backpressure = EffectBackpressureMode::DropOldest;
  std::atomic_bool zeroCopy { false };
  /** Optional producer device for a texture that cannot be shared by handle. */
  ComPtr<ID3D11Device> borrowedDevice;
  ComPtr<ID3D11DeviceContext> borrowedContext;
};

namespace {

backend::PixelFormat toPixelFormat(const EffectPixelFormat format) noexcept {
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

uint32_t bytesPerPixel(const EffectPixelFormat format) noexcept {
  return format == EffectPixelFormat::RGBA16F ? 8u : 4u;
}

/** True for the two bi-planar decoder layouts the effect's YUV conversion understands. */
bool isBiPlanarFormat(const DXGI_FORMAT format) noexcept {
  return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
}

backend::YuvFormat yuvFormatFor(const DXGI_FORMAT format) noexcept {
  if (format == DXGI_FORMAT_P010) return backend::YuvFormat::P010;
  if (format == DXGI_FORMAT_NV12) return backend::YuvFormat::Nv12;
  return backend::YuvFormat::Undefined;
}

class WindowsD3D11Runtime final : public detail::InputRuntime {
public:
  explicit WindowsD3D11Runtime(std::shared_ptr<WindowsD3D11InputNode::State> state) : mState(std::move(state)) {}

  ~WindowsD3D11Runtime() override { releaseResources(); }

  bool produce(detail::FrameContext& context, detail::FrameView& view, EffectFrame& metadata,
               std::string& error) override {
    if (context.core == nullptr || context.commands == nullptr) {
      error = "the D3D11 input has no render context";
      return false;
    }
    ComPtr<ID3D11Texture2D> source;
    uint32_t width = 0;
    uint32_t height = 0;
    EffectPixelFormat format = EffectPixelFormat::RGBA8;
    uint32_t version = 0;
    uint32_t subresource = 0;
    RenderTime timestamp;
    bool hasTimestamp = false;
    std::shared_ptr<void> lifetime;
    bool fromQueue = false;
    bool p010 = false;
    bool fullRange = false;
    bool bt709 = false;
    bool bt2020 = false;
    bool hdr = false;
    EffectHdrTransfer hdrTransfer = EffectHdrTransfer::PQ;
    uint32_t maxCll = 0;
    uint32_t maxFall = 0;
    EffectPixelFormat gpuOutputFormat = EffectPixelFormat::RGBA8;
    EffectToneMapMode toneMapMode = EffectToneMapMode::Auto;
    float exposure = 1.0f;
    float paperWhiteNits = 0.0f;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      toneMapMode = mState->toneMapMode;
      exposure = mState->exposure;
      paperWhiteNits = mState->paperWhiteNits;
      gpuOutputFormat = mState->gpuOutputFormat;
      if (!mState->queue.empty()) {
        WindowsD3D11InputNode::State::QueuedTexture queued = std::move(mState->queue.front());
        mState->queue.pop_front();
        source = std::move(queued.texture);
        width = queued.width;
        height = queued.height;
        format = queued.format;
        subresource = queued.subresource;
        version = queued.version;
        timestamp = queued.timestamp;
        hasTimestamp = true;
        lifetime = std::move(queued.lifetime);
        fromQueue = true;
        p010 = queued.p010;
        fullRange = queued.fullRange;
        bt709 = queued.bt709;
        bt2020 = queued.bt2020;
        hdr = queued.hdr;
        hdrTransfer = queued.hdrTransfer;
        maxCll = queued.maxCll;
        maxFall = queued.maxFall;
      } else {
        source = mState->texture;
        width = mState->width;
        height = mState->height;
        format = mState->format;
        subresource = mState->lastSubresource;
        version = mState->version;
        timestamp = mState->timestamp;
        hasTimestamp = mState->hasTimestamp;
        p010 = mState->lastP010;
        fullRange = mState->lastFullRange;
        bt709 = mState->lastBt709;
        bt2020 = mState->lastBt2020;
        hdr = mState->lastHdr;
        hdrTransfer = mState->lastHdrTransfer;
        maxCll = mState->lastMaxCll;
        maxFall = mState->lastMaxFall;
      }
    }
    if (source == nullptr || width == 0 || height == 0) {
      error = "the D3D11 input has no source texture";
      return false;
    }
    D3D11_TEXTURE2D_DESC sourceDescription{};
    source->GetDesc(&sourceDescription);
    const bool yuvFrame = isBiPlanarFormat(sourceDescription.Format);
    if (yuvFrame) {
      // The texture's own DXGI format is authoritative: a decoder can hand back P010 even when the
      // producer labelled the frame RGBA, and treating it as RGBA would read one plane as colour.
      format = EffectPixelFormat::YUV420;
      p010 = sourceDescription.Format == DXGI_FORMAT_P010;
    } else if (format == EffectPixelFormat::YUV420) {
      error = "the D3D11 input was told YUV420 but the texture is not NV12/P010";
      return false;
    }
    mDevice = context.core->device();
    mOwner = context.core;

    if (!ensureResources(context, source.Get(), width, height, format, version, bt2020, fullRange, error)) {
      return false;
    }
    if (fromQueue) {
      // The producer's token for the previous "current" image is retired now, with the submission that
      // last sampled it; a continuous engine keeps handing that image back through `repeatLastFrame`, so
      // it must stay alive until a new frame replaces it. The new token keeps this frame's texture (and
      // the decoder slot behind it) alive for as long as the graph may repeat it.
      //
      // Only a produced frame touches the token. A repeat (the queue was empty) keeps both the token and
      // the repeat texture it protects; retiring them when no new frame arrived would free the slot
      // while the engine keeps sampling the image that lives in it.
      if (mFrameLifetime != nullptr) {
        mRetired.push_back(Retired{ mLastSubmission, std::move(mFrameLifetime) });
        mFrameLifetime.reset();
      }
      mFrameLifetime = std::move(lifetime);
      // A repeat samples these fields, so they name the image the current token protects - the last
      // produced frame, not the last one that was submitted.
      const std::lock_guard<std::mutex> lock(mState->mutex);
      if (mState->texture != source.Get()) {
        source->AddRef();
        if (mState->texture != nullptr) {
          mState->texture->Release();
        }
        mState->texture = source.Get();
      }
      mState->width = width;
      mState->height = height;
      mState->format = format;
      mState->version = version;
      mState->lastSubresource = subresource;
      mState->timestamp = timestamp;
      mState->hasTimestamp = hasTimestamp;
      mState->lastP010 = p010;
      mState->lastFullRange = fullRange;
      mState->lastBt709 = bt709;
      mState->lastBt2020 = bt2020;
      mState->lastHdr = hdr;
      mState->lastHdrTransfer = hdrTransfer;
      mState->lastMaxCll = maxCll;
      mState->lastMaxFall = maxFall;
    }
    mState->zeroCopy.store(mImported.valid() ||
                               (mImportedYuvFormat != backend::YuvFormat::Undefined &&
                                   nativeD3D11ImportAllowed()),
                           std::memory_order_relaxed);

    if (mImportedYuvFormat != backend::YuvFormat::Undefined) {
      const RenderTime effectiveTimestamp = hasTimestamp ? timestamp : context.timestamp;
      if (!runYuvCompute(width, height, subresource, error)) return false;
      if (mYuvUploadPending) {
        backend::TextureCopyRegion lumaRegion;
        lumaRegion.size = { width, height, 1 };
        lumaRegion.arrayLayerCount = 1;
        backend::TextureCopyRegion chromaRegion;
        chromaRegion.size = { (width + 1) / 2, (height + 1) / 2, 1 };
        chromaRegion.arrayLayerCount = 1;
        if (!backend::isSuccess(context.commands->writeTexture(mYuvLuma, lumaRegion,
                mYuvLumaPixels.data(), mYuvLumaPixels.size(), width * 2)) ||
            !backend::isSuccess(context.commands->writeTexture(mYuvChroma, chromaRegion,
                mYuvChromaPixels.data(), mYuvChromaPixels.size(), ((width + 1) / 2) * 4))) {
          error = "the staged P010 conversion planes could not be uploaded";
          return false;
        }
        mYuvUploadPending = false;
      }
      // Full-range camera HLG carries more highlight energy than a limited-range phone file; the
      // same ACES exposure darkens/desaturates it too far otherwise.
      const float frameExposure = exposure;
      if (!context.core->convertYuvNv12Textures(context.commands, mYuvLuma, mYuvChroma,
              backend::TextureViewHandle::invalid(), backend::TextureViewHandle::invalid(), width, height,
              bt709, bt2020, fullRange, p010, hdr, hdrTransfer, gpuOutputFormat,
              toneMapMode, frameExposure, paperWhiteNits, maxCll, maxFall, mConverted, error)) {
        return false;
      }
      view = mConverted.view();
      view.format = gpuOutputFormat;
      view.timestamp = effectiveTimestamp;
      metadata = detail::FrameAccess::make(detail::allocateFrameId(context), width, height,
              gpuOutputFormat, EffectColorSpace::SRGB, effectiveTimestamp);
      return true;
    }

    if (mImported.valid()) {
      view.texture = mImported;
      view.width = width;
      view.height = height;
      view.format = format;
      view.colorSpace = EffectColorSpace::SRGB;
      view.external = true;
    } else {
      if (!copyToCpu(width, height, format, error)) return false;
      backend::TextureCopyRegion region;
      region.textureOrigin = { 0, 0, 0 };
      region.size = { width, height, 1 };
      region.mipLevel = 0;
      region.baseArrayLayer = 0;
      region.arrayLayerCount = 1;
      if (!backend::isSuccess(context.commands->writeTexture(mFallback, region, mPixels.data(),
                                                             mPixels.size(),
                                                             width * bytesPerPixel(format)))) {
        error = "the D3D11 input pixels could not be uploaded";
        return false;
      }
      view.texture = mFallback;
      view.width = width;
      view.height = height;
      view.format = format;
      view.colorSpace = EffectColorSpace::SRGB;
      view.external = true;
    }

    const RenderTime effectiveTimestamp = hasTimestamp ? timestamp : context.timestamp;
    view.timestamp = effectiveTimestamp;
    metadata = detail::FrameAccess::make(detail::allocateFrameId(context), width, height, format, EffectColorSpace::SRGB,
                                         effectiveTimestamp);
    return true;
  }

  void setBackpressure(const EffectBackpressureMode mode) override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    mState->backpressure = mode;
  }

  void afterSubmit(const std::shared_ptr<detail::GpuSubmission>& submission) override {
    // The imported texture is cached by its D3D11 source and outlives this frame: importing the same
    // shared memory again while an earlier image is alive makes some drivers lose the device.
    //
    // The current frame's producer token is not dropped here; `produce` retires it when a new frame
    // replaces the image, because the graph repeats the current image until then. The retired list
    // holds each token until the submission that sampled its texture has completed, which is the
    // "until the graph is done with the texture" contract the lifetime parameter promises.
    mLastSubmission = submission;
    for (auto it = mRetired.begin(); it != mRetired.end();) {
      if (it->submission == nullptr || it->submission->isDone()) {
        it = mRetired.erase(it);
      } else {
        ++it;
      }
    }
  }

  void afterAbort() override {
    mFrameLifetime.reset();
    mRetired.clear();
    mLastSubmission.reset();
    destroyCachedImports();
    mConverted.reset();
    clearImported();
  }

  void releaseResources() override {
    mFrameLifetime.reset();
    mRetired.clear();
    mLastSubmission.reset();
    destroyCachedImports();
    if (mDevice != nullptr && mFallback.valid()) mDevice->destroyTexture(mFallback);
    if (mDevice != nullptr && mYuvLuma.valid()) mDevice->destroyTexture(mYuvLuma);
    if (mDevice != nullptr && mYuvChroma.valid()) mDevice->destroyTexture(mYuvChroma);
    mConverted.reset();
    clearImported();
    mFallback = backend::TextureHandle::invalid();
    mYuvLuma = backend::TextureHandle::invalid();
    mYuvChroma = backend::TextureHandle::invalid();
    mYuvWidth = 0;
    mYuvHeight = 0;
    mYuvLumaTexture.Reset();
    mYuvChromaTexture.Reset();
    mYuvLumaStaging.Reset();
    mYuvChromaStaging.Reset();
    mYuvLumaPixels.clear();
    mYuvChromaPixels.clear();
    mYuvImportActive = false;
    mYuvUploadPending = false;
    mYuvLumaUav.Reset();
    mYuvChromaUav.Reset();
    mSourceYView.Reset();
    mSourceUVView.Reset();
    mYuvShader.Reset();
    mYuvQuery.Reset();
    mFallbackWidth = 0;
    mFallbackHeight = 0;
    mSource.Reset();
    mStaging.Reset();
    mD3DDevice.Reset();
    mD3DContext.Reset();
    mDevice = nullptr;
    mOwner = nullptr;
    mPixels.clear();
    mVersion = 0;
  }

private:
  bool nativeD3D11ImportAllowed() const {
    if (mDevice == nullptr) {
      return false;
    }
    const auto& info = mDevice->getInfo();
    if (info.backend != backend::Backend::Vulkan || info.vendor == nullptr ||
        std::strcmp(info.vendor, "NVIDIA") != 0) {
      return true;
    }
    // NVIDIA's Vulkan driver does not release the underlying D3D11 allocation when an imported
    // memory object is freed, even though the Vulkan handle has been closed per the specification.
    // Keep the hardware decode and stage the transfer through a normal Vulkan texture until that
    // driver behaviour is fixed; an explicit opt-in remains for validating a newer driver or for
    // the zero-copy regression test.
    return std::getenv("CORAL_ALLOW_D3D11_VULKAN_IMPORT") != nullptr;
  }

  void clearImported() {
    mImported = backend::TextureHandle::invalid();
    mImportedYuvFormat = backend::YuvFormat::Undefined;
    mImportedView = backend::TextureViewHandle::invalid();
    mImportedSampler = backend::TextureSamplerHandle::invalid();
  }

  void destroyCachedImports() {
    if (mDevice != nullptr) {
      for (auto& entry: mImports) {
        if (entry.second.view.valid()) mDevice->destroyTextureView(entry.second.view);
        if (entry.second.sampler.valid()) mDevice->destroySampler(entry.second.sampler);
        if (entry.second.texture.valid()) mDevice->destroyTexture(entry.second.texture);
      }
    }
    mImports.clear();
  }

  bool ensureResources(detail::FrameContext& context, ID3D11Texture2D* const texture, const uint32_t width,
                       const uint32_t height, const EffectPixelFormat format, const uint32_t version,
                       const bool bt2020, const bool fullRange, std::string& error) {
    if (version == mVersion && (mImported.valid() || mFallback.valid() || mYuvLuma.valid())) return true;

    mVersion = version;
    mWidth = width;
    mHeight = height;
    mFormat = format;
    mDevice = context.core->device();
    mOwner = context.core;

    if (mImported.valid()) clearImported();
    const auto cached = mImports.find(texture);
    if (cached != mImports.end()) {
      mImported = cached->second.texture;
      mImportedYuvFormat = cached->second.yuvFormat;
      mImportedView = cached->second.view;
      mImportedSampler = cached->second.sampler;
      return true;
    }

    D3D11_TEXTURE2D_DESC textureDescription{};
    texture->GetDesc(&textureDescription);
    ComPtr<ID3D11Device> textureDevice;
    texture->GetDevice(&textureDevice);
    bool directSource = false;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      directSource = mState->borrowedDevice != nullptr && textureDevice == mState->borrowedDevice;
    }
    if (directSource) {
      if (!ensureD3D11Device(error)) return false;
      if (mSource.Get() != texture) {
        mSource = texture;
        mSourceYView.Reset();
        mSourceUVView.Reset();
      }
      const backend::YuvFormat directFormat = yuvFormatFor(textureDescription.Format);
      if (directFormat != backend::YuvFormat::Undefined) {
        if (!mLoggedDirectP010) {
          mLoggedDirectP010 = true;
          MINILOG_INFO("the D3D11 input reads the decoder's {} texture in place: array={} bind={}",
                       directFormat == backend::YuvFormat::P010 ? "P010" : "NV12",
                       textureDescription.ArraySize, textureDescription.BindFlags);
        }
        if (!ensureYuvGpuResources(width, height, error)) return false;
        mFallback = backend::TextureHandle::invalid();
        mImportedYuvFormat = directFormat;
        return true;
      }
    }

    HANDLE handle = nullptr;
    bool ntHandle = false;
    ComPtr<IDXGIResource1> resource1;
    if (SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&resource1))) && resource1 != nullptr &&
        SUCCEEDED(resource1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)) && handle != nullptr) {
      ntHandle = true;
    } else {
      // Older producers share with the legacy handle (D3D11_RESOURCE_MISC_SHARED). It cannot be imported
      // into Vulkan, but the staging fallback can still open it; accept it rather than failing the node.
      ComPtr<IDXGIResource> resource;
      if (SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&resource))) && resource != nullptr) {
        HANDLE legacy = nullptr;
        if (SUCCEEDED(resource->GetSharedHandle(&legacy))) handle = legacy;
      }
    }
    if (handle == nullptr) {
      error = "the D3D11 texture is not shared; create it with D3D11_RESOURCE_MISC_SHARED_NTHANDLE or "
              "D3D11_RESOURCE_MISC_SHARED";
      return false;
    }

    const backend::YuvFormat yuvFormat = yuvFormatFor(textureDescription.Format);
    if (format == EffectPixelFormat::YUV420 && yuvFormat == backend::YuvFormat::Undefined) {
      if (ntHandle) CloseHandle(handle);
      error = "the D3D11 texture is not NV12 or P010";
      return false;
    }
    if (yuvFormat != backend::YuvFormat::Undefined) {
      // The D3D11 NT handle's multi-planar image imports, but neither NVIDIA's plane views nor its
      // sampler-YCbCr conversion return the chroma plane for a D3D11-imported P010 surface. Upload the
      // two planes into ordinary R16/R16G16 textures instead; the effect conversion then reads them
      // with the shader it already uses for an imported NV12 pair.
      if (!mLoggedYuvPath) {
        mLoggedYuvPath = true;
        MINILOG_INFO("the D3D11 input will deinterleave the {}x{} {} planes on the GPU", width, height,
          yuvFormat == backend::YuvFormat::P010 ? "P010" : "NV12");
      }
    }

    if (nativeD3D11ImportAllowed() && yuvFormat == backend::YuvFormat::Undefined && ntHandle &&
        mDevice != nullptr &&
        mDevice->supportsNativeTextureImport(backend::NativeTextureKind::Direct3D11Texture)) {
      backend::NativeTextureDescriptor descriptor;
      descriptor.kind = backend::NativeTextureKind::Direct3D11Texture;
      descriptor.platformHandle = handle;
      descriptor.width = width;
      descriptor.height = height;
      descriptor.format = toPixelFormat(format);
      if (backend::isSuccess(mDevice->importNativeTexture(descriptor, &mImported))) {
        CloseHandle(handle);
        texture->AddRef();
        mImports.emplace(texture, CachedImport{ ComPtr<ID3D11Texture2D>(texture), mImported });
        MINILOG_INFO("the D3D11 input imported the shared texture {}x{} (zero-copy)", width, height);
        return true;
      }
      mImported = backend::TextureHandle::invalid();
      MINILOG_WARN("the D3D11 input could not import the shared texture {}x{}; using staging",
        width, height);
    }

    // The import is unavailable (OpenGL), the handle is legacy, or the driver refused the format: copy
    // through D3D11.
    if (!ensureD3D11Device(error)) {
      if (ntHandle) CloseHandle(handle);
      return false;
    }
    ComPtr<ID3D11Device1> device1;
    const HRESULT opened =
        ntHandle
            ? (SUCCEEDED(mD3DDevice.As(&device1)) && device1 != nullptr
                   ? device1->OpenSharedResource1(handle, IID_PPV_ARGS(&mSource))
                   : E_NOINTERFACE)
            : mD3DDevice->OpenSharedResource(handle, IID_PPV_ARGS(&mSource));
    if (FAILED(opened) || mSource == nullptr) {
      if (ntHandle) CloseHandle(handle);
      error = "the shared D3D11 texture could not be opened";
      return false;
    }
    if (ntHandle) CloseHandle(handle);

    D3D11_TEXTURE2D_DESC sourceDescription{};
    mSource->GetDesc(&sourceDescription);
    if (yuvFormat == backend::YuvFormat::Undefined) {
      D3D11_TEXTURE2D_DESC staging = sourceDescription;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      if (FAILED(mD3DDevice->CreateTexture2D(&staging, nullptr, &mStaging)) || mStaging == nullptr) {
        error = "the D3D11 staging texture could not be created";
        return false;
      }
    }

    if (yuvFormat != backend::YuvFormat::Undefined) {
      // A new source texture needs new P010 plane views; the output ring is reused when the size matches.
      mSourceYView.Reset();
      mSourceUVView.Reset();
      if (!ensureYuvGpuResources(width, height, error)) return false;
      mFallback = backend::TextureHandle::invalid();
      mImportedYuvFormat = yuvFormat;
      return true;
    }

    const bool reuseFallback = mFallback.valid() && mFallbackWidth == width && mFallbackHeight == height &&
                               mFallbackFormat == format;
    if (!reuseFallback) {
      if (mFallback.valid()) mDevice->destroyTexture(mFallback);
      backend::TextureDescriptor descriptor = backend::TextureDescriptor::texture2D(
          width, height, toPixelFormat(format),
          static_cast<backend::TextureUsages>(backend::TextureUsage::Sampled));
      descriptor.label = "effect/win-d3d11-input";
      if (!backend::isSuccess(mDevice->createTexture(descriptor, &mFallback))) {
        error = "the engine texture for the D3D11 input could not be created";
        return false;
      }
      mFallbackWidth = width;
      mFallbackHeight = height;
      mFallbackFormat = format;
    }
    mPixels.resize(static_cast<size_t>(width) * height * bytesPerPixel(format));
    return true;
  }

  bool ensureD3D11Device(std::string& error) {
    if (mD3DDevice != nullptr) return true;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      if (mState->borrowedDevice != nullptr) {
        mD3DDevice = mState->borrowedDevice;
        mD3DContext = mState->borrowedContext;
        return true;
      }
    }
    // Do not request 11_1: on a runtime without the 11.1 interface D3D11CreateDevice rejects the whole
    // call with E_INVALIDARG, which would turn a usable 11.0 device into "no D3D11 here".
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &mD3DDevice,
                                        &level, &mD3DContext);
    if (FAILED(created)) {
      created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                  static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &mD3DDevice, &level,
                                  &mD3DContext);
    }
    if (FAILED(created) || mD3DDevice == nullptr || mD3DContext == nullptr) {
      error = "a D3D11 device for the staging fallback could not be created";
      return false;
    }
    return true;
  }

  bool createSharedImport(ID3D11Texture2D* texture, const backend::PixelFormat format,
          const uint32_t width, const uint32_t height, backend::TextureHandle* out,
          std::string& error) {
    ComPtr<IDXGIResource1> resource;
    HANDLE handle = nullptr;
    if (FAILED(texture->QueryInterface(IID_PPV_ARGS(&resource))) || resource == nullptr ||
        FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)) || handle == nullptr) {
      error = "a P010 conversion texture could not be shared with the engine";
      return false;
    }
    backend::NativeTextureDescriptor descriptor;
    descriptor.kind = backend::NativeTextureKind::Direct3D11Texture;
    descriptor.platformHandle = handle;
    descriptor.width = width;
    descriptor.height = height;
    descriptor.format = format;
    const backend::Result imported = mDevice->importNativeTexture(descriptor, out);
    CloseHandle(handle);
    if (!backend::isSuccess(imported) || !out->valid()) {
      error = "a P010 conversion texture could not be imported into the engine";
      return false;
    }
    return true;
  }

  bool ensureYuvGpuResources(const uint32_t width, const uint32_t height, std::string& error) {
    if (!ensureD3D11Device(error)) return false;
    if (mDevice == nullptr) {
      error = "the P010 compute path has no engine device";
      return false;
    }
    const bool importAllowed = nativeD3D11ImportAllowed();
    if (mYuvShader == nullptr) {
      static constexpr char kShader[] = R"(
Texture2DArray<float> Luma : register(t0);
Texture2DArray<float2> Chroma : register(t1);
RWTexture2D<float> OutLuma : register(u0);
RWTexture2D<float2> OutChroma : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint lumaWidth, lumaHeight, lumaLayers;
  Luma.GetDimensions(lumaWidth, lumaHeight, lumaLayers);
  if (id.x >= lumaWidth || id.y >= lumaHeight) return;
  OutLuma[id.xy] = Luma.Load(int4(id.xy, 0, 0));
  if ((id.x & 1u) == 0u && (id.y & 1u) == 0u) {
    OutChroma[id.xy / 2u] = Chroma.Load(int4(id.xy / 2u, 0, 0));
  }
}
)";
      ComPtr<ID3DBlob> code;
      ComPtr<ID3DBlob> diagnostics;
      const HRESULT compiled = D3DCompile(kShader, sizeof(kShader) - 1, "p010-deinterleave", nullptr,
          nullptr, "main", "cs_5_0", 0, 0, &code, &diagnostics);
      if (FAILED(compiled) || code == nullptr) {
        error = "the P010 deinterleave shader could not be compiled";
        return false;
      }
      if (FAILED(mD3DDevice->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
              &mYuvShader))) {
        error = "the P010 deinterleave compute shader could not be created";
        return false;
      }
    }
    if (mYuvQuery == nullptr) {
      D3D11_QUERY_DESC query{};
      query.Query = D3D11_QUERY_EVENT;
      if (FAILED(mD3DDevice->CreateQuery(&query, &mYuvQuery)) || mYuvQuery == nullptr) {
        error = "the P010 compute completion query could not be created";
        return false;
      }
    }
    if (mYuvLumaTexture != nullptr && mYuvWidth == width && mYuvHeight == height &&
        mYuvImportActive == importAllowed) {
      return true;
    }

    if (mYuvLuma.valid()) mDevice->destroyTexture(mYuvLuma);
    if (mYuvChroma.valid()) mDevice->destroyTexture(mYuvChroma);
    mYuvLuma = backend::TextureHandle::invalid();
    mYuvChroma = backend::TextureHandle::invalid();
    mYuvLumaTexture.Reset();
    mYuvChromaTexture.Reset();
    mYuvLumaStaging.Reset();
    mYuvChromaStaging.Reset();
    mYuvLumaPixels.clear();
    mYuvChromaPixels.clear();
    mYuvUploadPending = false;
    mYuvLumaUav.Reset();
    mYuvChromaUav.Reset();
    mSourceYView.Reset();
    mSourceUVView.Reset();
    mSourceSubresource = 0;

    D3D11_TEXTURE2D_DESC lumaDescription{};
    lumaDescription.Width = width;
    lumaDescription.Height = height;
    lumaDescription.MipLevels = 1;
    lumaDescription.ArraySize = 1;
    lumaDescription.Format = DXGI_FORMAT_R16_UNORM;
    lumaDescription.SampleDesc.Count = 1;
    lumaDescription.Usage = D3D11_USAGE_DEFAULT;
    lumaDescription.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    lumaDescription.MiscFlags = importAllowed
                                  ? D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX
                                  : 0;
    if (FAILED(mD3DDevice->CreateTexture2D(&lumaDescription, nullptr, &mYuvLumaTexture)) ||
        mYuvLumaTexture == nullptr) {
      error = "the P010 luma conversion texture could not be created";
      return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC lumaUav{};
    lumaUav.Format = DXGI_FORMAT_R16_UNORM;
    lumaUav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(mD3DDevice->CreateUnorderedAccessView(mYuvLumaTexture.Get(), &lumaUav, &mYuvLumaUav))) {
      error = "the P010 luma UAV could not be created";
      return false;
    }

    D3D11_TEXTURE2D_DESC chromaDescription = lumaDescription;
    chromaDescription.Width = (width + 1) / 2;
    chromaDescription.Height = (height + 1) / 2;
    chromaDescription.Format = DXGI_FORMAT_R16G16_UNORM;
    if (FAILED(mD3DDevice->CreateTexture2D(&chromaDescription, nullptr, &mYuvChromaTexture)) ||
        mYuvChromaTexture == nullptr) {
      error = "the P010 chroma conversion texture could not be created";
      return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC chromaUav{};
    chromaUav.Format = DXGI_FORMAT_R16G16_UNORM;
    chromaUav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(mD3DDevice->CreateUnorderedAccessView(mYuvChromaTexture.Get(), &chromaUav, &mYuvChromaUav))) {
      error = "the P010 chroma UAV could not be created";
      return false;
    }

    if (importAllowed) {
      if (!createSharedImport(mYuvLumaTexture.Get(), backend::PixelFormat::R16_UNORM, width, height, &mYuvLuma,
              error) ||
          !createSharedImport(mYuvChromaTexture.Get(), backend::PixelFormat::R16G16_UNORM, (width + 1) / 2,
              (height + 1) / 2, &mYuvChroma, error)) {
        return false;
      }
    } else {
      const auto usage = static_cast<backend::TextureUsages>(backend::TextureUsage::Sampled);
      backend::TextureDescriptor luma = backend::TextureDescriptor::texture2D(
        width, height, backend::PixelFormat::R16_UNORM, usage);
      luma.label = "effect/win-d3d11-yuv-luma";
      if (!backend::isSuccess(mDevice->createTexture(luma, &mYuvLuma))) {
        error = "the staged P010 luma texture could not be created";
        return false;
      }
      backend::TextureDescriptor chroma = backend::TextureDescriptor::texture2D(
        (width + 1) / 2, (height + 1) / 2, backend::PixelFormat::R16G16_UNORM, usage);
      chroma.label = "effect/win-d3d11-yuv-chroma";
      if (!backend::isSuccess(mDevice->createTexture(chroma, &mYuvChroma))) {
        mDevice->destroyTexture(mYuvLuma);
        mYuvLuma = backend::TextureHandle::invalid();
        error = "the staged P010 chroma texture could not be created";
        return false;
      }
      D3D11_TEXTURE2D_DESC lumaStaging = lumaDescription;
      lumaStaging.Usage = D3D11_USAGE_STAGING;
      lumaStaging.BindFlags = 0;
      lumaStaging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      lumaStaging.MiscFlags = 0;
      if (FAILED(mD3DDevice->CreateTexture2D(&lumaStaging, nullptr, &mYuvLumaStaging)) ||
          mYuvLumaStaging == nullptr) {
        error = "the staged P010 luma staging texture could not be created";
        return false;
      }
      D3D11_TEXTURE2D_DESC chromaStaging = chromaDescription;
      chromaStaging.Usage = D3D11_USAGE_STAGING;
      chromaStaging.BindFlags = 0;
      chromaStaging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      chromaStaging.MiscFlags = 0;
      if (FAILED(mD3DDevice->CreateTexture2D(&chromaStaging, nullptr, &mYuvChromaStaging)) ||
          mYuvChromaStaging == nullptr) {
        error = "the staged P010 chroma staging texture could not be created";
        return false;
      }
      mYuvLumaPixels.resize(static_cast<size_t>(width) * height * 2);
      mYuvChromaPixels.resize(static_cast<size_t>((width + 1) / 2) * ((height + 1) / 2) * 4);
    }
    mYuvImportActive = importAllowed;
    mYuvWidth = width;
    mYuvHeight = height;
    return true;
  }

  bool runYuvCompute(const uint32_t width, const uint32_t height, const uint32_t subresource,
      std::string& error) {
    if (!ensureYuvGpuResources(width, height, error)) return false;
    if (mSourceYView == nullptr || mSourceUVView == nullptr ||
        mSourceSubresource != subresource) {
      const bool p010 = mImportedYuvFormat == backend::YuvFormat::P010;
      mSourceYView.Reset();
      mSourceUVView.Reset();
      D3D11_SHADER_RESOURCE_VIEW_DESC lumaView{};
      lumaView.Format = p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
      lumaView.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
      lumaView.Texture2DArray.MostDetailedMip = 0;
      lumaView.Texture2DArray.MipLevels = 1;
      lumaView.Texture2DArray.FirstArraySlice = subresource;
      lumaView.Texture2DArray.ArraySize = 1;
      if (FAILED(mD3DDevice->CreateShaderResourceView(mSource.Get(), &lumaView, &mSourceYView)) ||
          mSourceYView == nullptr) {
        error = "the P010 luma plane view could not be created";
        return false;
      }
      D3D11_SHADER_RESOURCE_VIEW_DESC chromaView = lumaView;
      chromaView.Format = p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
      if (FAILED(mD3DDevice->CreateShaderResourceView(mSource.Get(), &chromaView, &mSourceUVView)) ||
          mSourceUVView == nullptr) {
        error = "the P010 chroma plane view could not be created";
        return false;
      }
      mSourceSubresource = subresource;
    }

    ComPtr<IDXGIKeyedMutex> sourceMutex;
    const bool sourceShared = SUCCEEDED(mSource.As(&sourceMutex)) && sourceMutex != nullptr;
    if (sourceShared && sourceMutex->AcquireSync(0, 1000) != S_OK) {
      error = "the P010 source texture is still busy";
      return false;
    }
    ComPtr<IDXGIKeyedMutex> lumaMutex;
    ComPtr<IDXGIKeyedMutex> chromaMutex;
    const bool lumaShared = SUCCEEDED(mYuvLumaTexture.As(&lumaMutex)) && lumaMutex != nullptr;
    const bool chromaShared = SUCCEEDED(mYuvChromaTexture.As(&chromaMutex)) && chromaMutex != nullptr;
    if (lumaShared && lumaMutex->AcquireSync(0, 1000) != S_OK) {
      if (sourceShared) sourceMutex->ReleaseSync(0);
      error = "the P010 luma conversion texture is still busy";
      return false;
    }
    if (chromaShared && chromaMutex->AcquireSync(0, 1000) != S_OK) {
      if (lumaShared) lumaMutex->ReleaseSync(0);
      if (sourceShared) sourceMutex->ReleaseSync(0);
      error = "the P010 chroma conversion texture is still busy";
      return false;
    }

    ID3D11ShaderResourceView* views[] = { mSourceYView.Get(), mSourceUVView.Get() };
    ID3D11UnorderedAccessView* uavs[] = { mYuvLumaUav.Get(), mYuvChromaUav.Get() };
    mD3DContext->CSSetShader(mYuvShader.Get(), nullptr, 0);
    mD3DContext->CSSetShaderResources(0, 2, views);
    mD3DContext->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    mD3DContext->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    ID3D11UnorderedAccessView* nullUavs[2] = { nullptr, nullptr };
    mD3DContext->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
    ID3D11ShaderResourceView* nullViews[2] = { nullptr, nullptr };
    mD3DContext->CSSetShaderResources(0, 2, nullViews);
    mD3DContext->End(mYuvQuery.Get());
    mD3DContext->Flush();
    while (mD3DContext->GetData(mYuvQuery.Get(), nullptr, 0, 0) == S_FALSE) {
      std::this_thread::yield();
    }
    if (!mYuvImportActive) {
      // The NVIDIA Vulkan driver leaks the imported allocation when the external-memory import is
      // released, so upload through normal Vulkan textures instead of sharing the D3D11 planes.
      mD3DContext->CopyResource(mYuvLumaStaging.Get(), mYuvLumaTexture.Get());
      mD3DContext->CopyResource(mYuvChromaStaging.Get(), mYuvChromaTexture.Get());
      const auto readPlane = [this](ID3D11Texture2D* staging, std::vector<uint8_t>& pixels,
                                   const uint32_t rowBytes, const uint32_t rows) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (staging == nullptr ||
            FAILED(mD3DContext->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) ||
            mapped.pData == nullptr) {
          return false;
        }
        for (uint32_t row = 0; row < rows; ++row) {
          std::memcpy(pixels.data() + static_cast<size_t>(row) * rowBytes,
                      static_cast<const uint8_t*>(mapped.pData) +
                          static_cast<size_t>(row) * mapped.RowPitch,
                      rowBytes);
        }
        mD3DContext->Unmap(staging, 0);
        return true;
      };
      const bool lumaRead = readPlane(mYuvLumaStaging.Get(), mYuvLumaPixels, width * 2, height);
      const bool chromaRead = readPlane(mYuvChromaStaging.Get(), mYuvChromaPixels,
                                        ((width + 1) / 2) * 4, (height + 1) / 2);
      if (!lumaRead || !chromaRead) {
        if (lumaShared) lumaMutex->ReleaseSync(0);
        if (chromaShared) chromaMutex->ReleaseSync(0);
        if (sourceShared) sourceMutex->ReleaseSync(0);
        error = "the staged P010 conversion planes could not be read back";
        return false;
      }
      mYuvUploadPending = true;
    }
    if (lumaShared) lumaMutex->ReleaseSync(0);
    if (chromaShared) chromaMutex->ReleaseSync(0);
    if (sourceShared) sourceMutex->ReleaseSync(0);

    return true;
  }

  bool copyToCpu(const uint32_t width, const uint32_t height, const EffectPixelFormat format, std::string& error) {
    if (mD3DContext == nullptr || mSource == nullptr || mStaging == nullptr) {
      error = "the D3D11 staging path is not initialised";
      return false;
    }
    mD3DContext->CopyResource(mStaging.Get(), mSource.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(mD3DContext->Map(mStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || mapped.pData == nullptr) {
      error = "the D3D11 staging texture could not be mapped";
      return false;
    }
    const uint32_t rowBytes = width * bytesPerPixel(format);
    for (uint32_t row = 0; row < height; ++row) {
      std::memcpy(mPixels.data() + static_cast<size_t>(row) * rowBytes,
                  static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch, rowBytes);
    }
    mD3DContext->Unmap(mStaging.Get(), 0);
    return true;
  }

  std::shared_ptr<WindowsD3D11InputNode::State> mState;
  backend::Device* mDevice = nullptr;
  detail::RenderCore* mOwner = nullptr;
  ComPtr<ID3D11Device> mD3DDevice;
  ComPtr<ID3D11DeviceContext> mD3DContext;
  ComPtr<ID3D11Texture2D> mSource;
  ComPtr<ID3D11Texture2D> mStaging;
  struct CachedImport {
    ComPtr<ID3D11Texture2D> source;
    backend::TextureHandle texture = backend::TextureHandle::invalid();
    backend::YuvFormat yuvFormat = backend::YuvFormat::Undefined;
    backend::TextureViewHandle view = backend::TextureViewHandle::invalid();
    backend::TextureSamplerHandle sampler = backend::TextureSamplerHandle::invalid();
  };

  backend::TextureHandle mImported = backend::TextureHandle::invalid();
  backend::YuvFormat mImportedYuvFormat = backend::YuvFormat::Undefined;
  backend::TextureViewHandle mImportedView = backend::TextureViewHandle::invalid();
  backend::TextureSamplerHandle mImportedSampler = backend::TextureSamplerHandle::invalid();
  detail::FrameLease mConverted;
  backend::TextureHandle mFallback = backend::TextureHandle::invalid();
  uint32_t mFallbackWidth = 0;
  uint32_t mFallbackHeight = 0;
  EffectPixelFormat mFallbackFormat = EffectPixelFormat::RGBA8;
  backend::TextureHandle mYuvLuma = backend::TextureHandle::invalid();
  backend::TextureHandle mYuvChroma = backend::TextureHandle::invalid();
  uint32_t mYuvWidth = 0;
  uint32_t mYuvHeight = 0;
  bool mLoggedYuvPath = false;
  bool mLoggedDirectP010 = false;
  ComPtr<ID3D11ComputeShader> mYuvShader;
  ComPtr<ID3D11Query> mYuvQuery;
  ComPtr<ID3D11Texture2D> mYuvLumaTexture;
  ComPtr<ID3D11Texture2D> mYuvChromaTexture;
  ComPtr<ID3D11Texture2D> mYuvLumaStaging;
  ComPtr<ID3D11Texture2D> mYuvChromaStaging;
  std::vector<uint8_t> mYuvLumaPixels;
  std::vector<uint8_t> mYuvChromaPixels;
  bool mYuvImportActive = false;
  bool mYuvUploadPending = false;
  ComPtr<ID3D11UnorderedAccessView> mYuvLumaUav;
  ComPtr<ID3D11UnorderedAccessView> mYuvChromaUav;
  ComPtr<ID3D11ShaderResourceView> mSourceYView;
  ComPtr<ID3D11ShaderResourceView> mSourceUVView;
  uint32_t mSourceSubresource = 0;
  std::unordered_map<ID3D11Texture2D*, CachedImport> mImports;
  std::shared_ptr<void> mFrameLifetime;
  /** Producer tokens held until the submission that sampled their texture completes. */
  struct Retired {
    std::shared_ptr<detail::GpuSubmission> submission;
    std::shared_ptr<void> lifetime;
  };
  std::vector<Retired> mRetired;
  /** The submission that last sampled the current image, for the retirement of its token. */
  std::shared_ptr<detail::GpuSubmission> mLastSubmission;
  std::vector<uint8_t> mPixels;
  uint32_t mVersion = 0;
  uint32_t mWidth = 0;
  uint32_t mHeight = 0;
  EffectPixelFormat mFormat = EffectPixelFormat::RGBA8;
};

} // namespace anonymous

WindowsD3D11InputNode::WindowsD3D11InputNode(ID3D11Texture2D* const texture, const uint32_t width,
                                             const uint32_t height, const EffectPixelFormat format,
                                             const uint32_t queueDepth)
        : EffectInputNode(),
          mState(std::make_shared<State>(texture, width, height, format, queueDepth)) {
  setInputRuntime(std::make_shared<WindowsD3D11Runtime>(mState));
}

WindowsD3D11InputNode::~WindowsD3D11InputNode() = default;

std::shared_ptr<WindowsD3D11InputNode> WindowsD3D11InputNode::create(ID3D11Texture2D* const texture,
                                                                     const uint32_t width, const uint32_t height,
                                                                     const EffectPixelFormat format,
                                                                     const uint32_t queueDepth) {
  if (texture == nullptr || width == 0 || height == 0) return nullptr;
  if (format != EffectPixelFormat::RGBA8 && format != EffectPixelFormat::BGRA8 &&
      format != EffectPixelFormat::RGBA16F && format != EffectPixelFormat::YUV420) {
    return nullptr;
  }
  return std::shared_ptr<WindowsD3D11InputNode>(
          new WindowsD3D11InputNode(texture, width, height, format, queueDepth));
}

EffectResult WindowsD3D11InputNode::setTexture(ID3D11Texture2D* const texture, const uint32_t width,
                                               const uint32_t height, const EffectPixelFormat format) {
  if (texture == nullptr || width == 0 || height == 0) return EffectResult::InvalidArgument;
  if (format != EffectPixelFormat::RGBA8 && format != EffectPixelFormat::BGRA8 &&
      format != EffectPixelFormat::RGBA16F && format != EffectPixelFormat::YUV420) {
    return EffectResult::Unsupported;
  }

  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->queue.clear();
  texture->AddRef();
  if (mState->texture != nullptr) mState->texture->Release();
  mState->texture = texture;
  mState->width = width;
  mState->height = height;
  mState->format = format;
  ++mState->version;
  return EffectResult::Success;
}

EffectResult WindowsD3D11InputNode::submit(const PixelBufferView& view) {
  if (view.nativeKind != NativeHandleKind::D3D11Texture2D || view.nativeHandle == nullptr) {
    return EffectResult::Unsupported;
  }
  if (view.waitToken != nullptr && !view.waitToken->wait(2000000000ull)) {
    return EffectResult::Busy;
  }
  return enqueue(static_cast<ID3D11Texture2D*>(view.nativeHandle), view.width, view.height, view.format,
          view.nativeSubresource, view.timestamp, view.lifetime, view.p010, view.fullRange, view.bt709,
          view.bt2020, view.hdr,
          view.hdrTransfer, view.hdrMaxContentLightLevel, view.hdrMaxFrameAverageLightLevel);
}

EffectResult WindowsD3D11InputNode::submit(ID3D11Texture2D* const texture, const uint32_t width,
                                           const uint32_t height, const EffectPixelFormat format,
                                           const RenderTime timestamp,
                                           std::shared_ptr<void> lifetime) {
  return enqueue(texture, width, height, format, 0, timestamp, std::move(lifetime), false, false, true,
          false, false, EffectHdrTransfer::PQ, 0, 0);
}

EffectResult WindowsD3D11InputNode::enqueue(ID3D11Texture2D* const texture, const uint32_t width,
        const uint32_t height, const EffectPixelFormat format, const uint32_t subresource,
        const RenderTime timestamp, std::shared_ptr<void> lifetime, const bool p010,
        const bool fullRange, const bool bt709, const bool bt2020, const bool hdr,
        const EffectHdrTransfer hdrTransfer, const uint32_t maxCll, const uint32_t maxFall) {
  if (texture == nullptr || width == 0 || height == 0) return EffectResult::InvalidArgument;
  if (format != EffectPixelFormat::RGBA8 && format != EffectPixelFormat::BGRA8 &&
      format != EffectPixelFormat::RGBA16F && format != EffectPixelFormat::YUV420) {
    return EffectResult::Unsupported;
  }

  const std::lock_guard<std::mutex> lock(mState->mutex);
  if (mState->queue.size() >= mState->capacity) {
    if (mState->backpressure == EffectBackpressureMode::Block) return EffectResult::Busy;
    mState->queue.pop_front();
  }
  State::QueuedTexture queued;
  queued.texture = texture;
  queued.width = width;
  queued.height = height;
  queued.format = format;
  queued.subresource = subresource;
  queued.timestamp = timestamp;
  queued.version = ++mState->version;
  queued.lifetime = std::move(lifetime);
  queued.p010 = p010;
  queued.fullRange = fullRange;
  queued.bt709 = bt709;
  queued.bt2020 = bt2020;
  queued.hdr = hdr;
  queued.hdrTransfer = hdrTransfer;
  queued.maxCll = maxCll;
  queued.maxFall = maxFall;
  // `produce` repeats the last produced frame when its queue is empty, which is most frames on a
  // continuous engine whose decoder runs slower than the display. It must not repeat a frame that is
  // only *queued*: the sink behind that frame is free to reuse its texture as soon as the frame is
  // produced, and a repeat would then sample the next picture under the old timestamp. The repeat
  // target (`mState->texture`, timestamp and size) is therefore updated by `produce`, together with
  // the token that keeps that texture alive.
  mState->queue.push_back(std::move(queued));
  return EffectResult::Success;
}

void WindowsD3D11InputNode::setTimestamp(const RenderTime timestamp) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->timestamp = timestamp;
  mState->hasTimestamp = timestamp.isValid();
}

void WindowsD3D11InputNode::setD3D11Device(ID3D11Device* const device, ID3D11DeviceContext* const context) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->borrowedDevice = device;
  mState->borrowedContext = context;
}

void WindowsD3D11InputNode::setHdrToneMap(const EffectToneMapMode mode, const float exposure,
        const float paperWhiteNits) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->toneMapMode = mode;
  mState->exposure = exposure;
  mState->paperWhiteNits = paperWhiteNits;
}

void WindowsD3D11InputNode::setGpuOutputFormat(const EffectPixelFormat format) {
  if (format != EffectPixelFormat::RGBA8 && format != EffectPixelFormat::RGBA16F) {
    return;
  }
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->gpuOutputFormat = format;
}

EffectPixelFormat WindowsD3D11InputNode::gpuOutputFormat() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->gpuOutputFormat;
}

bool WindowsD3D11InputNode::hasFrame() const noexcept { return true; }

bool WindowsD3D11InputNode::repeatLastFrame() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->repeat;
}

void WindowsD3D11InputNode::setRepeatLastFrame(const bool repeat) {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->repeat = repeat;
}

uint32_t WindowsD3D11InputNode::width() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->width;
}

uint32_t WindowsD3D11InputNode::height() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->height;
}

bool WindowsD3D11InputNode::isZeroCopy() const noexcept {
  return mState->zeroCopy.load(std::memory_order_relaxed);
}

} // namespace coral
