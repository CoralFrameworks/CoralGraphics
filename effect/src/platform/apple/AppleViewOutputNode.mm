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
 * @file AppleViewOutputNode.mm
 *
 * Apple presentation for the effect engine: the Metal swapchain is attached to a `CAMetalLayer`
 * (supplied directly, found on a view, or created as a child of another layer) and one full-screen
 * copy pass turns the graph's final pooled frame into the acquired drawable.
 *
 * A `CAMetalLayer` is the one Apple surface type the Metal RHI accepts. Views and generic layers
 * are therefore resolved once in `create()`, before the engine asks for the surface descriptor.
 */

#include <coral/effect/platform/apple/AppleViewOutputNode.h>

#include <coral/effect/EffectColorConversion.h>

#include "effect/EffectInternal.h"
#include "effect/EffectRenderCore.h"

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

#include <TargetConditionals.h>

#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif

#include <algorithm>
#include <cmath>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>

namespace coral {
namespace {

using detail::FrameView;
using detail::OutputBlitVertex;
using detail::ProgramSnapshot;
using detail::RenderProgram;

constexpr uint32_t kBlitVertexCount = 6;

/**
 * Returns the layer of a view, creating/waking it if necessary.
 *
 * AppKit and UIKit both require their view geometry to be touched on the main thread; the call is
 * synchronised to the main queue when reached from another thread. The caller normally invokes
 * `create()` from the main thread, in which case this is a direct call.
 */
CALayer* layerForView(id object) {
#if TARGET_OS_IPHONE
  if (![object isKindOfClass:[UIView class]]) return nil;
  return ((UIView*) object).layer;
#else
  if (![object isKindOfClass:[NSView class]]) return nil;
  NSView* view = (NSView*) object;
  if (![NSThread isMainThread]) {
    __block CALayer* result = nil;
    dispatch_sync(dispatch_get_main_queue(), ^{
      if (!view.wantsLayer) view.wantsLayer = YES;
      if (view.layer == nil) view.layer = [CALayer layer];
      result = view.layer;
    });
    return result;
  }
  if (!view.wantsLayer) view.wantsLayer = YES;
  if (view.layer == nil) view.layer = [CALayer layer];
  return view.layer;
#endif
}

struct ResolvedAppleLayer {
  void* metalLayer = nullptr;
  bool ownsSublayer = false;
};

/**
 * Resolves a native view/layer handle to the `CAMetalLayer` the node presents through.
 *
 * The returned layer is retained for the caller (`CFBridgingRetain`); a layer created as a child is
 * flagged so its destructor can remove it from its host.
 */
ResolvedAppleLayer resolveAppleLayer(void* handle) {
  ResolvedAppleLayer resolved;
  if (handle == nullptr) return resolved;
  id object = (__bridge id) handle;
  if (object == nil) return resolved;

  if ([object isKindOfClass:[CAMetalLayer class]]) {
    resolved.metalLayer = (void*) CFBridgingRetain(object);
    return resolved;
  }

  CALayer* host = nil;
  if ([object isKindOfClass:[CALayer class]]) {
    host = (CALayer*) object;
  } else {
    host = layerForView(object);
  }
  if (host == nil) return resolved;

  CAMetalLayer* layer = [CAMetalLayer layer];
  layer.frame = host.bounds;
#if TARGET_OS_OSX
  layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
#endif
  layer.contentsScale = host.contentsScale > 0.0 ? host.contentsScale : 1.0;
  layer.opaque = YES;
  [host addSublayer:layer];
  resolved.metalLayer = (void*) CFBridgingRetain(layer);
  resolved.ownsSublayer = true;
  return resolved;
}

bool layerClientSize(CAMetalLayer* layer, uint32_t& width, uint32_t& height) {
  if (layer == nil) return false;
  CGSize size = layer.bounds.size;
  const CGFloat scale = layer.contentsScale > 0.0 ? layer.contentsScale : 1.0;
  double pixelWidth = static_cast<double>(size.width) * static_cast<double>(scale);
  double pixelHeight = static_cast<double>(size.height) * static_cast<double>(scale);
  if (pixelWidth <= 0.0 || pixelHeight <= 0.0) {
    const CGSize drawable = layer.drawableSize;
    pixelWidth = static_cast<double>(drawable.width);
    pixelHeight = static_cast<double>(drawable.height);
  }
  if (pixelWidth <= 0.0 || pixelHeight <= 0.0) return false;
  width = static_cast<uint32_t>(std::lround(pixelWidth));
  height = static_cast<uint32_t>(std::lround(pixelHeight));
  return width > 0 && height > 0;
}

backend::SwapchainColorSpace requestedSwapchainColorSpace(const EffectOutputConfig& config) {
  if (config.colorSpace == EffectColorSpace::DisplayP3) {
    return backend::SwapchainColorSpace::DisplayP3;
  }
  if (config.colorSpace == EffectColorSpace::BT2020PQ) {
    return backend::SwapchainColorSpace::Hdr10Pq;
  }
  if (config.colorSpace == EffectColorSpace::BT2020HLG) {
    return backend::SwapchainColorSpace::Hdr10Hlg;
  }
  return backend::SwapchainColorSpace::Srgb;
}

EffectColorSpace grantedEffectColorSpace(const backend::SwapchainColorSpace colorSpace) {
  if (colorSpace == backend::SwapchainColorSpace::DisplayP3) {
    return EffectColorSpace::DisplayP3;
  }
  if (colorSpace == backend::SwapchainColorSpace::Hdr10Pq) {
    return EffectColorSpace::BT2020PQ;
  }
  if (colorSpace == backend::SwapchainColorSpace::Hdr10Hlg) {
    return EffectColorSpace::BT2020HLG;
  }
  return EffectColorSpace::SRGB;
}

} // namespace anonymous

struct AppleViewOutputNode::State {
  State(void* view, void* layer, const bool ownsSublayerValue)
    : nativeViewHandle(view),
      metalLayerHandle(layer),
      ownsSublayer(ownsSublayerValue) {
  }

  ~State() {
    if (metalLayerHandle != nullptr) {
      CAMetalLayer* layer = (__bridge CAMetalLayer*) metalLayerHandle;
      if (ownsSublayer) {
        [layer removeFromSuperlayer];
      }
      NSObject* released = CFBridgingRelease(metalLayerHandle);
      (void) released;
      metalLayerHandle = nullptr;
    }
  }

  void* nativeViewHandle = nullptr;
  void* metalLayerHandle = nullptr;
  bool ownsSublayer = false;
  mutable std::mutex mutex;
  EffectOutputConfig config;
  mutable bool engineHasWindow = false;
  backend::SwapchainHandle swapchain = backend::SwapchainHandle::invalid();
};

namespace {

class AppleViewOutputRuntime final : public detail::OutputRuntime {
public:
  explicit AppleViewOutputRuntime(std::shared_ptr<AppleViewOutputNode::State> state)
    : mState(std::move(state)) {
  }

  ~AppleViewOutputRuntime() override { releaseResources(); }

  bool surfaceDescriptor(backend::SurfaceDescriptor& descriptor) const override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    if (mState->metalLayerHandle == nullptr) return false;
    CAMetalLayer* const layer = (__bridge CAMetalLayer*) mState->metalLayerHandle;
    uint32_t width = mState->config.width;
    uint32_t height = mState->config.height;
    if (width == 0 || height == 0) {
      uint32_t layerWidth = 0;
      uint32_t layerHeight = 0;
      if (!layerClientSize(layer, layerWidth, layerHeight)) return false;
      if (width == 0) width = layerWidth;
      if (height == 0) height = layerHeight;
    }
    mState->engineHasWindow = true;

    descriptor = backend::SurfaceDescriptor {};
    descriptor.nativeWindow = mState->metalLayerHandle;
    descriptor.nativeWindowSystem = backend::NativeWindowSystem::Metal;
    descriptor.width = width;
    descriptor.height = height;
    descriptor.presentMode = detail::toBackendPresentMode(mState->config.presentMode);
    descriptor.label = "coral/effect-apple-view-output";
    return true;
  }

  bool isReady() const noexcept override {
    const std::lock_guard<std::mutex> lock(mState->mutex);
    return mState->metalLayerHandle != nullptr;
  }

  bool prepare(detail::RenderCore& core, std::string& error) override {
    backend::Device* const device = core.device();
    if (device == nullptr) {
      error = "the Apple view output has no device";
      return false;
    }
    EffectOutputConfig config;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      config = mState->config;
    }
    if (!config.present) return true;

    mDevice = device;
    mOwner = &core;
    if (!ensureSwapchain(device, error)) return false;

    backend::SwapchainInfo info;
    if (!backend::isSuccess(device->getSwapchainInfo(mState->swapchain, &info))) {
      error = "the Apple swapchain did not report its format for the presentation program";
      return false;
    }
    return ensurePresentResources(device, info, error);
  }

  bool consume(detail::FrameContext& context, const FrameView& view, std::string& error) override {
    EffectOutputConfig config;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      if (mState->metalLayerHandle == nullptr) {
        error = "the Apple view output layer is gone";
        return false;
      }
      config = mState->config;
    }
    if (!config.present) return true;
    if (mPresentFailed) {
      error = "the Apple view swapchain lost its presentable surface";
      return false;
    }
    if (!view.isValid()) {
      error = "the Apple view output received an invalid frame";
      return false;
    }

    backend::Device* const device = context.core->device();
    if (device == nullptr) {
      error = "the engine has no device";
      return false;
    }
    mDevice = device;
    mOwner = context.core;
    if (!ensureSwapchain(device, error)) return false;

    CAMetalLayer* const layer = (__bridge CAMetalLayer*) mState->metalLayerHandle;
    uint32_t desiredWidth = config.width;
    uint32_t desiredHeight = config.height;
    {
      uint32_t layerWidth = 0;
      uint32_t layerHeight = 0;
      if (!layerClientSize(layer, layerWidth, layerHeight)) {
        error = "the Apple layer has no client area";
        return false;
      }
      if (desiredWidth == 0) desiredWidth = layerWidth;
      if (desiredHeight == 0) desiredHeight = layerHeight;
    }
    if (desiredWidth != mSwapchainWidth || desiredHeight != mSwapchainHeight) {
      if (!backend::isSuccess(device->resizeSwapchain(mState->swapchain, desiredWidth, desiredHeight))) {
        error = "the Apple swapchain could not be resized";
        return false;
      }
      mSwapchainWidth = desiredWidth;
      mSwapchainHeight = desiredHeight;
    }

    backend::SwapchainInfo info;
    backend::Result acquired = device->beginFrame(mState->swapchain, &info);
    if (acquired == backend::Result::OutOfDate) {
      uint32_t layerWidth = 0;
      uint32_t layerHeight = 0;
      if (layerClientSize(layer, layerWidth, layerHeight)) {
        device->resizeSwapchain(mState->swapchain, layerWidth, layerHeight);
        mSwapchainWidth = layerWidth;
        mSwapchainHeight = layerHeight;
      }
      acquired = device->beginFrame(mState->swapchain, &info);
    }
    if (!backend::isSuccess(acquired)) {
      error = "the Apple swapchain could not hand over a frame (" +
              std::to_string(static_cast<int>(acquired)) + ")";
      return false;
    }
    mFrameAcquired = true;

    if (!ensurePresentResources(device, info, error)) {
      device->endFrame(mState->swapchain);
      mFrameAcquired = false;
      return false;
    }

    OutputBlitVertex vertices[kBlitVertexCount];
    detail::buildOutputBlitVertices(config.scaleMode, config.rotation, config.mirrorHorizontal,
      config.mirrorVertical, view.width, view.height, info.width, info.height, vertices);
    if (!backend::isSuccess(
          context.commands->writeBuffer(mVertexBuffer, 0, vertices, sizeof(vertices)))) {
      device->endFrame(mState->swapchain);
      mFrameAcquired = false;
      error = "the Apple copy quad could not be uploaded";
      return false;
    }

    bool pipelineCreated = false;
    const backend::RenderPipelineHandle pipeline =
      mProgram->pipelineFor(info.format, mPass, &pipelineCreated);
    if (!pipeline.valid()) {
      device->endFrame(mState->swapchain);
      mFrameAcquired = false;
      error = "the copy program has no pipeline for the Apple swapchain format";
      return false;
    }
    const backend::DescriptorSetHandle set = mProgram->setFor(
      { view.texture }, context.core->parameterTexture(), context.core->linearSampler(), {},
      nullptr);
    if (!set.valid()) {
      device->endFrame(mState->swapchain);
      mFrameAcquired = false;
      error = "the copy program could not bind the final frame";
      return false;
    }

    backend::RenderPassBeginInfo begin;
    begin.renderPass = mPass;
    begin.colorAttachmentCount = 1;
    begin.colorAttachments[0].view = backend::defaultFramebufferView();
    begin.colorAttachments[0].loadOp = backend::LoadOp::Clear;
    begin.colorAttachments[0].storeOp = backend::StoreOp::Store;
    begin.colorAttachments[0].clearColor = backend::Color { config.letterboxColor.r,
      config.letterboxColor.g, config.letterboxColor.b, config.letterboxColor.a };
    begin.renderArea = { info.width, info.height };

    const bool recorded =
      backend::isSuccess(context.commands->beginRenderPass(begin)) &&
      backend::isSuccess(context.commands->setViewport({ 0.0f, 0.0f,
        static_cast<float>(info.width), static_cast<float>(info.height), 0.0f, 1.0f })) &&
      backend::isSuccess(context.commands->bindRenderPipeline(pipeline)) &&
      backend::isSuccess(context.commands->bindDescriptorSet(0, set)) &&
      backend::isSuccess(context.commands->setVertexBuffer(0, mVertexBuffer, 0)) &&
      backend::isSuccess(context.commands->draw(kBlitVertexCount, 1, 0, 0)) &&
      backend::isSuccess(context.commands->endRenderPass());
    if (!recorded) {
      device->endFrame(mState->swapchain);
      mFrameAcquired = false;
      error = "the Apple copy pass could not be recorded";
      return false;
    }
    return true;
  }

  void afterSubmit(const std::shared_ptr<detail::GpuSubmission>& submission) override {
    if (submission != nullptr) submission->wait();
    if (!mFrameAcquired || mDevice == nullptr) return;
    if (!backend::isSuccess(mDevice->endFrame(mState->swapchain))) mPresentFailed = true;
    mFrameAcquired = false;
  }

  void afterAbort() override {
    if (mFrameAcquired && mDevice != nullptr) {
      if (!backend::isSuccess(mDevice->endFrame(mState->swapchain))) mPresentFailed = true;
    }
    mFrameAcquired = false;
  }

  void releaseResources() override {
    if (mDevice != nullptr) {
      if (mVertexBuffer.valid()) mDevice->destroyBuffer(mVertexBuffer);
      if (mPass.valid()) mDevice->destroyRenderPass(mPass);
      if (mState->swapchain.valid()) mDevice->destroySwapchain(mState->swapchain);
      if (mSurface.valid()) mDevice->destroySurface(mSurface);
    }
    mVertexBuffer = backend::BufferHandle::invalid();
    mPass = backend::RenderPassHandle::invalid();
    mState->swapchain = backend::SwapchainHandle::invalid();
    mSurface = backend::SurfaceHandle::invalid();
    mProgram = nullptr;
    mSnapshot.reset();
    mFormat = backend::PixelFormat::Undefined;
    mColorSignature = 0;
    mRequestedSwapchainColorSpace = backend::SwapchainColorSpace::Srgb;
    mDevice = nullptr;
    mOwner = nullptr;
    mFrameAcquired = false;
    mPresentFailed = false;
    mSwapchainWidth = 0;
    mSwapchainHeight = 0;
  }

private:
  bool ensureSwapchain(backend::Device* device, std::string& error) {
    backend::SwapchainColorSpace requested = backend::SwapchainColorSpace::Srgb;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      requested = requestedSwapchainColorSpace(mState->config);
    }
    if (mState->swapchain.valid()) {
      if (mRequestedSwapchainColorSpace == requested) return true;
      device->destroySwapchain(mState->swapchain);
      mState->swapchain = backend::SwapchainHandle::invalid();
      mSnapshot.reset();
      mProgram = nullptr;
      mColorSignature = 0;
    }
    mRequestedSwapchainColorSpace = requested;

    CAMetalLayer* const layer = (__bridge CAMetalLayer*) mState->metalLayerHandle;
    if (layer == nil) {
      error = "the Apple view output has no layer";
      return false;
    }
    uint32_t width = 0;
    uint32_t height = 0;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      width = mState->config.width;
      height = mState->config.height;
    }
    if (width == 0 || height == 0) {
      uint32_t layerWidth = 0;
      uint32_t layerHeight = 0;
      if (!layerClientSize(layer, layerWidth, layerHeight)) {
        error = "the Apple layer has no client area";
        return false;
      }
      if (width == 0) width = layerWidth;
      if (height == 0) height = layerHeight;
    }

    if (!mSurface.valid()) {
      backend::SurfaceDescriptor descriptor;
      descriptor.nativeWindow = mState->metalLayerHandle;
      descriptor.nativeWindowSystem = backend::NativeWindowSystem::Metal;
      descriptor.width = width;
      descriptor.height = height;
      descriptor.label = "coral/effect-apple-view-output";
      if (!backend::isSuccess(device->createSurface(descriptor, &mSurface))) {
        error = "the Apple Metal surface could not be registered";
        return false;
      }
    }

    backend::SwapchainDescriptor swapchain;
    swapchain.surface = mSurface;
    swapchain.width = width;
    swapchain.height = height;
    swapchain.format = (requested == backend::SwapchainColorSpace::Hdr10Pq ||
                        requested == backend::SwapchainColorSpace::Hdr10Hlg)
                         ? backend::PixelFormat::R10G10B10A2_UNORM
                         : backend::PixelFormat::B8G8R8A8_UNORM;
    swapchain.colorSpace = requested;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      swapchain.presentMode = detail::toBackendPresentMode(mState->config.presentMode);
    }
    swapchain.label = "coral/effect-apple-view-swapchain";
    if (!backend::isSuccess(device->createSwapchain(swapchain, &mState->swapchain))) {
      error = "the Apple Metal swapchain could not be created";
      return false;
    }
    mSwapchainWidth = width;
    mSwapchainHeight = height;
    return true;
  }

  bool ensurePresentResources(backend::Device* device, const backend::SwapchainInfo& info,
      std::string& error) {
    EffectColorSpace sourceColor;
    {
      const std::lock_guard<std::mutex> lock(mState->mutex);
      sourceColor = mState->config.sourceColorSpace;
    }
    const EffectColorSpace targetColor = grantedEffectColorSpace(info.colorSpace);
    const uint32_t colorSignature =
      (static_cast<uint32_t>(sourceColor) << 8) | static_cast<uint32_t>(targetColor);
    if (mColorSignature != colorSignature) {
      mColorSignature = colorSignature;
      mSnapshot.reset();
      mProgram = nullptr;
    }
    if (mSnapshot == nullptr) {
      auto snapshot = std::make_shared<ProgramSnapshot>();
      snapshot->desc.name = "apple/present";
      snapshot->desc.fragmentSource = effectColorConversionFragmentSource(sourceColor, targetColor);
      snapshot->desc.inputCount = 1;
      snapshot->hash = detail::hashProgram(snapshot->desc, snapshot->parameters, snapshot->textureNames);
      mSnapshot = std::move(snapshot);
    }
    if (mProgram == nullptr) {
      const std::shared_ptr<const ProgramSnapshot> stored = mSnapshot;
      std::string diagnostic;
      mProgram = mOwner != nullptr ? mOwner->programFor(stored, diagnostic) : nullptr;
      if (mProgram == nullptr) {
        error = "the Apple presentation program did not compile: " + diagnostic;
        return false;
      }
    }

    if (!mVertexBuffer.valid()) {
      backend::BufferDescriptor descriptor;
      descriptor.size = kBlitVertexCount * sizeof(OutputBlitVertex);
      descriptor.usage = static_cast<backend::BufferUsages>(backend::BufferUsage::Vertex);
      descriptor.memoryUsage = backend::MemoryUsage::CpuToGpuDynamic;
      descriptor.label = "effect/apple-present-vertices";
      if (!backend::isSuccess(device->createBuffer(descriptor, &mVertexBuffer))) {
        error = "the Apple presentation vertex buffer could not be created";
        return false;
      }
    }

    if (mFormat != info.format) {
      if (mPass.valid()) {
        device->destroyRenderPass(mPass);
        mPass = backend::RenderPassHandle::invalid();
      }
      backend::RenderPassDescriptor pass;
      pass.colorFormats[0] = info.format;
      pass.colorAttachmentCount = 1;
      pass.sampleCount = 1;
      pass.label = "coral/effect-apple-view-present";
      if (!backend::isSuccess(device->createRenderPass(pass, &mPass))) {
        error = "the Apple presentation render pass could not be created";
        return false;
      }
      mFormat = info.format;
    }
    return true;
  }

  std::shared_ptr<AppleViewOutputNode::State> mState;
  backend::Device* mDevice = nullptr;
  detail::RenderCore* mOwner = nullptr;
  backend::SurfaceHandle mSurface = backend::SurfaceHandle::invalid();
  backend::BufferHandle mVertexBuffer = backend::BufferHandle::invalid();
  backend::RenderPassHandle mPass = backend::RenderPassHandle::invalid();
  backend::PixelFormat mFormat = backend::PixelFormat::Undefined;
  uint32_t mColorSignature = 0;
  backend::SwapchainColorSpace mRequestedSwapchainColorSpace = backend::SwapchainColorSpace::Srgb;
  std::shared_ptr<const ProgramSnapshot> mSnapshot;
  RenderProgram* mProgram = nullptr;
  bool mFrameAcquired = false;
  bool mPresentFailed = false;
  uint32_t mSwapchainWidth = 0;
  uint32_t mSwapchainHeight = 0;
};

} // namespace anonymous

AppleViewOutputNode::AppleViewOutputNode(void* nativeViewOrLayer) : EffectOutputNode() {
  ResolvedAppleLayer resolved = resolveAppleLayer(nativeViewOrLayer);
  mState = std::make_shared<State>(nativeViewOrLayer, resolved.metalLayer, resolved.ownsSublayer);
  setOutputRuntime(std::make_shared<AppleViewOutputRuntime>(mState));
}

AppleViewOutputNode::~AppleViewOutputNode() = default;

std::shared_ptr<AppleViewOutputNode> AppleViewOutputNode::create(void* nativeViewOrLayer) {
  if (nativeViewOrLayer == nullptr) return nullptr;
  NSObject* object = (__bridge NSObject*) nativeViewOrLayer;
#if TARGET_OS_IPHONE
  const bool supported = [object isKindOfClass:[UIView class]] ||
                         [object isKindOfClass:[CALayer class]];
#else
  const bool supported = [object isKindOfClass:[NSView class]] ||
                         [object isKindOfClass:[CALayer class]];
#endif
  if (!supported) return nullptr;
  return std::shared_ptr<AppleViewOutputNode>(new AppleViewOutputNode(nativeViewOrLayer));
}

bool AppleViewOutputNode::isReady() const noexcept {
  const std::lock_guard<std::mutex> lock(mState->mutex);
  return mState->metalLayerHandle != nullptr;
}

EffectResult AppleViewOutputNode::configure(const EffectOutputConfig& config) {
  if (config.format != EffectPixelFormat::RGBA8 && config.format != EffectPixelFormat::RGBA16F) {
    detail::NodeAccess::setDiagnostics(*this,
      "the Apple view output accepts RGBA8/RGBA16F frames only");
    return EffectResult::Unsupported;
  }
  const std::lock_guard<std::mutex> lock(mState->mutex);
  mState->config = config;
  return EffectResult::Success;
}

void* AppleViewOutputNode::nativeView() const noexcept {
  return mState->nativeViewHandle;
}

void* AppleViewOutputNode::metalLayer() const noexcept {
  return mState->metalLayerHandle;
}

} // namespace coral
