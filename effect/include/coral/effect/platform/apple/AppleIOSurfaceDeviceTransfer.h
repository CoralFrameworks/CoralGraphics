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

#ifndef CORAL_APPLE_IOSURFACE_DEVICE_TRANSFER_H
#define CORAL_APPLE_IOSURFACE_DEVICE_TRANSFER_H

#include <coral/effect/EffectDeviceTransfer.h>

#include <IOSurface/IOSurfaceRef.h>

#include <cstdint>
#include <memory>

namespace coral {

/** An IOSurface-backed producer texture usable as an EffectDeviceFrame source. */
class AppleIOSurfaceExternalTexture final : public EffectExternalTexture {
public:
  static std::shared_ptr<AppleIOSurfaceExternalTexture> create(IOSurfaceRef surface,
    uint32_t width, uint32_t height, EffectPixelFormat format);
  ~AppleIOSurfaceExternalTexture() override;

  [[nodiscard]] uint64_t version() const noexcept override { return 1; }
  [[nodiscard]] void* nativeHandle() const noexcept override;
  [[nodiscard]] uint32_t nativeKind() const noexcept override { return 4; }

  [[nodiscard]] IOSurfaceRef surface() const noexcept { return mSurface; }
  [[nodiscard]] uint32_t width() const noexcept { return mWidth; }
  [[nodiscard]] uint32_t height() const noexcept { return mHeight; }
  [[nodiscard]] EffectPixelFormat format() const noexcept { return mFormat; }

private:
  AppleIOSurfaceExternalTexture(IOSurfaceRef surface, uint32_t width, uint32_t height,
    EffectPixelFormat format);
  IOSurfaceRef mSurface = nullptr;
  uint32_t mWidth = 0;
  uint32_t mHeight = 0;
  EffectPixelFormat mFormat = EffectPixelFormat::BGRA8;
};

/**
 * Metal-side EffectDeviceTransfer for IOSurface-backed producer frames. IOSurface is the Apple
 * cross-device sharing mechanism (a Metal texture on either device wraps the same storage); this is
 * not a pixel blit. The result is an AppleIOSurfaceInputNode imported on the destination engine's
 * device. source.ready must already be complete (IOSurface has no producer fence semantics); the
 * returned completion fence is null because there is no asynchronous copy to wait for.
 */
class AppleIOSurfaceDeviceTransfer final : public EffectDeviceTransfer {
public:
  [[nodiscard]] EffectDeviceTransferSupport support(const EffectDeviceFrame& source,
    const EffectDeviceIdentity& destination) const override;

  [[nodiscard]] EffectResult transfer(const EffectDeviceFrame& source,
    const EffectDeviceIdentity& destination, std::shared_ptr<EffectInputNode>& result,
    std::shared_ptr<Fence>& completion, std::string& diagnostic) override;

  [[nodiscard]] EffectResult createTarget(const EffectDeviceIdentity& destination,
    uint32_t width, uint32_t height, EffectPixelFormat format,
    std::shared_ptr<EffectDeviceTransferTarget>& target, std::string& diagnostic) override;
};

} // namespace coral

#endif // CORAL_APPLE_IOSURFACE_DEVICE_TRANSFER_H
