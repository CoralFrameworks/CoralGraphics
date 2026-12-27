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

#ifndef CORAL_EFFECT_EFFECT_DEVICE_TRANSFER_H
#define CORAL_EFFECT_EFFECT_DEVICE_TRANSFER_H

#include <coral/effect/EffectInputNode.h>
#include <coral/effect/EffectTexture.h>
#include <coral/effect/EffectTypes.h>
#include <coral/effect/Fence.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace coral {

/** Stable, comparable identity of a CoralGraphics device sharing domain. */
struct EffectDeviceIdentity {
  EffectBackend backend = EffectBackend::Default;
  std::array<uint8_t, 16> uuid{};
  uint64_t adapterLuid = 0;
  uint32_t nodeIndex = 0;

  [[nodiscard]] bool isValid() const noexcept {
    for (const auto byte : uuid) {
      if (byte != 0) return true;
    }
    return false;
  }
  friend constexpr bool operator==(const EffectDeviceIdentity& lhs,
    const EffectDeviceIdentity& rhs) noexcept {
    return lhs.backend == rhs.backend && lhs.uuid == rhs.uuid &&
           lhs.adapterLuid == rhs.adapterLuid && lhs.nodeIndex == rhs.nodeIndex;
  }
};

/** A producer-device texture plus the metadata needed to transfer it. */
struct EffectDeviceFrame {
  EffectDeviceIdentity device;
  std::shared_ptr<EffectExternalTexture> texture;
  uint64_t width = 0;
  uint64_t height = 0;
  EffectPixelFormat format = EffectPixelFormat::RGBA8;
  /** Producer work for this frame must complete before a transfer can sample it. */
  std::shared_ptr<Fence> ready;
};

/**
 * A destination-device input that can receive multiple producer frames. A source creates one
 * target in its device-selection hook, returns inputNode() from RenderSourceInstance::inputNode(),
 * and calls submit() with each newly decoded EffectDeviceFrame. This avoids replacing the graph
 * input on every frame.
 */
class EffectDeviceTransferTarget {
public:
  virtual ~EffectDeviceTransferTarget() = default;
  [[nodiscard]] virtual std::shared_ptr<EffectInputNode> inputNode() const = 0;
  [[nodiscard]] virtual EffectResult submit(const EffectDeviceFrame& source,
    std::shared_ptr<Fence>& completion, std::string& diagnostic) = 0;
};

enum class EffectDeviceTransferSupport : uint8_t {
  kUnsupported = 0,
  kCopy = 1,
  kCpuStaging = 2,
};

/**
 * Backend-level cross-device texture transfer service. This is the CoralGraphics surface required
 * by RenderComposition's kDeviceCopy source route; it is independent of the same-device
 * backend::Device::copyTextureToTexture operation.
 */
class EffectDeviceTransfer {
public:
  virtual ~EffectDeviceTransfer() = default;

  /** Capability query for a concrete source frame, destination sharing domain and frame format. */
  [[nodiscard]] virtual EffectDeviceTransferSupport support(
    const EffectDeviceFrame& source, const EffectDeviceIdentity& destination) const = 0;

  /**
   * Creates a persistent destination input for repeated frames of the given extent/format. On
   * success callers keep inputNode() stable in the source instance and call submit() per frame.
   * The default answers Unsupported so older implementations remain valid.
   */
  [[nodiscard]] virtual EffectResult createTarget(const EffectDeviceIdentity& destination,
    uint32_t width, uint32_t height, EffectPixelFormat format,
    std::shared_ptr<EffectDeviceTransferTarget>& target, std::string& diagnostic) {
    static_cast<void>(destination);
    static_cast<void>(width);
    static_cast<void>(height);
    static_cast<void>(format);
    static_cast<void>(target);
    diagnostic = "the transfer service does not support persistent targets";
    return EffectResult::Unsupported;
  }

  /**
   * Records or starts a transfer into @p destination. On success @p result is an EffectInputNode on
   * the destination device that can be returned from RenderSourceInstance::inputNode() directly, and
   * @p completion signals when it may first be sampled. Both the source texture and @p result must
   * remain alive until @p completion has completed. On failure @p result must remain unchanged and
   * @p diagnostic describes the error.
   *
   * The result is an input node rather than an EffectExternalTexture because the generic external
   * texture is not itself sampleable through an EffectInputNode on every backend.
   */
  [[nodiscard]] virtual EffectResult transfer(const EffectDeviceFrame& source,
    const EffectDeviceIdentity& destination, std::shared_ptr<EffectInputNode>& result,
    std::shared_ptr<Fence>& completion, std::string& diagnostic) = 0;
};

} // namespace coral

#endif // CORAL_EFFECT_EFFECT_DEVICE_TRANSFER_H
