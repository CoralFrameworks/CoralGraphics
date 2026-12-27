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

#include <coral/effect/platform/apple/AppleIOSurfaceDeviceTransfer.h>

#include <coral/effect/platform/apple/AppleIOSurfaceInputNode.h>

#include <CoreFoundation/CoreFoundation.h>

namespace coral {

AppleIOSurfaceExternalTexture::AppleIOSurfaceExternalTexture(IOSurfaceRef const surface,
  const uint32_t width, const uint32_t height, const EffectPixelFormat format)
  : mSurface(surface), mWidth(width), mHeight(height), mFormat(format) {
  if (mSurface != nullptr) CFRetain(mSurface);
}

AppleIOSurfaceExternalTexture::~AppleIOSurfaceExternalTexture() {
  if (mSurface != nullptr) CFRelease(mSurface);
}

std::shared_ptr<AppleIOSurfaceExternalTexture> AppleIOSurfaceExternalTexture::create(
  IOSurfaceRef const surface, const uint32_t width, const uint32_t height,
  const EffectPixelFormat format) {
  if (surface == nullptr || width == 0 || height == 0) return nullptr;
  return std::shared_ptr<AppleIOSurfaceExternalTexture>(
    new AppleIOSurfaceExternalTexture(surface, width, height, format));
}

void* AppleIOSurfaceExternalTexture::nativeHandle() const noexcept {
  return static_cast<void*>(mSurface);
}

EffectDeviceTransferSupport AppleIOSurfaceDeviceTransfer::support(const EffectDeviceFrame& source,
  const EffectDeviceIdentity& destination) const {
  if (destination.backend != EffectBackend::Metal) {
    return EffectDeviceTransferSupport::kUnsupported;
  }
  if (dynamic_cast<const AppleIOSurfaceExternalTexture*>(source.texture.get()) == nullptr) {
    return EffectDeviceTransferSupport::kUnsupported;
  }
  return EffectDeviceTransferSupport::kCopy;
}

namespace {

class AppleIOSurfaceTransferTarget final : public EffectDeviceTransferTarget {
public:
  explicit AppleIOSurfaceTransferTarget(std::shared_ptr<AppleIOSurfaceInputNode> node)
    : mNode(std::move(node)) {}

  [[nodiscard]] std::shared_ptr<EffectInputNode> inputNode() const override { return mNode; }

  [[nodiscard]] EffectResult submit(const EffectDeviceFrame& source,
    std::shared_ptr<Fence>& completion, std::string& diagnostic) override {
    const auto texture =
      dynamic_cast<const AppleIOSurfaceExternalTexture*>(source.texture.get());
    if (texture == nullptr) {
      diagnostic = "the source IOSurface texture is missing";
      return EffectResult::InvalidArgument;
    }
    const auto result = mNode->setSurface(texture->surface(),
      source.width == 0 ? texture->width() : static_cast<uint32_t>(source.width),
      source.height == 0 ? texture->height() : static_cast<uint32_t>(source.height),
      source.format);
    if (result != EffectResult::Success) {
      diagnostic = "the destination Metal device refused the IOSurface import";
      return result;
    }
    completion.reset();
    diagnostic.clear();
    return EffectResult::Success;
  }

private:
  std::shared_ptr<AppleIOSurfaceInputNode> mNode;
};

} // namespace

EffectResult AppleIOSurfaceDeviceTransfer::createTarget(const EffectDeviceIdentity& destination,
  const uint32_t width, const uint32_t height, const EffectPixelFormat format,
  std::shared_ptr<EffectDeviceTransferTarget>& target, std::string& diagnostic) {
  if (destination.backend != EffectBackend::Metal) {
    diagnostic = "the IOSurface transfer target is only implemented for Metal destinations";
    return EffectResult::Unsupported;
  }
  auto node = AppleIOSurfaceInputNode::create(width, height, format);
  if (node == nullptr) {
    diagnostic = "the IOSurface transfer target dimensions/format are not supported";
    return EffectResult::InvalidArgument;
  }
  target = std::make_shared<AppleIOSurfaceTransferTarget>(std::move(node));
  diagnostic.clear();
  return EffectResult::Success;
}

EffectResult AppleIOSurfaceDeviceTransfer::transfer(const EffectDeviceFrame& source,
  const EffectDeviceIdentity& destination, std::shared_ptr<EffectInputNode>& result,
  std::shared_ptr<Fence>& completion, std::string& diagnostic) {
  if (support(source, destination) != EffectDeviceTransferSupport::kCopy) {
    diagnostic = "the source is not an IOSurface-backed frame for a Metal destination";
    return EffectResult::Unsupported;
  }
  const auto texture =
    dynamic_cast<const AppleIOSurfaceExternalTexture*>(source.texture.get());
  if (texture == nullptr) {
    diagnostic = "the source IOSurface texture is missing";
    return EffectResult::InvalidArgument;
  }
  std::shared_ptr<EffectDeviceTransferTarget> targetNode;
  const uint32_t width = source.width == 0 ? texture->width() : static_cast<uint32_t>(source.width);
  const uint32_t height = source.height == 0 ? texture->height() : static_cast<uint32_t>(source.height);
  if (const auto created = createTarget(destination, width, height, source.format, targetNode,
        diagnostic); created != EffectResult::Success) {
    return created;
  }
  const auto submitted = targetNode->submit(source, completion, diagnostic);
  if (submitted != EffectResult::Success) return submitted;
  result = targetNode->inputNode();
  return result != nullptr ? EffectResult::Success : EffectResult::Unsupported;
}

} // namespace coral
