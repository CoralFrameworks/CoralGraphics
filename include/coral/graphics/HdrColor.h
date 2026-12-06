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

#ifndef CORAL_GRAPHICS_HDRCOLOR_H
#define CORAL_GRAPHICS_HDRCOLOR_H

#include <cstdint>

namespace graphics {

/** The primaries of an HDR texture or background image. */
enum class HdrPrimaries : uint8_t {
  Srgb = 0,
  DisplayP3 = 1,
  Bt2020 = 2,
};

/** The transfer function of an HDR texture or background image. */
enum class HdrTransfer : uint8_t {
  Srgb = 0,
  Linear = 1,
  Pq = 2,
  Hlg = 3,
};

/**
 * The colour description of an HDR background image.
 *
 * `headroom` is the linear value of diffuse white in the compositor; 1.0 is SDR content. For PQ/HLG
 * it is the peak display luminance the producer encoded for, in cd/m^2, when known; 0 asks the
 * compositor to use its BT.2408 reference.
 */
struct HdrColorInfo {
  HdrPrimaries primaries = HdrPrimaries::Srgb;
  HdrTransfer transfer = HdrTransfer::Srgb;
  float headroom = 1.0f;

  [[nodiscard]] bool isHdr() const noexcept {
    return transfer == HdrTransfer::Pq || transfer == HdrTransfer::Hlg || headroom > 1.0f;
  }
};

} // namespace graphics

#endif // CORAL_GRAPHICS_HDRCOLOR_H
