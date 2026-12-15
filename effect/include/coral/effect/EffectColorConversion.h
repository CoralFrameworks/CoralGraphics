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

#ifndef CORAL_EFFECT_EFFECT_COLOR_CONVERSION_H
#define CORAL_EFFECT_EFFECT_COLOR_CONVERSION_H

#include <coral/effect/EffectTypes.h>

namespace coral {

/**
 * A linear-light primary conversion between SDR colour spaces.
 *
 * `linear` is true when the caller must decode SDR-encoded values to linear light, multiply by
 * `rows`, and encode the result again. When it is false the conversion is the identity and the
 * encoded values can be passed through unchanged.
 */
struct EffectColorConversion {
  bool linear = false;
  float rows[3][3] = {
    { 1.0f, 0.0f, 0.0f },
    { 0.0f, 1.0f, 0.0f },
    { 0.0f, 0.0f, 1.0f },
  };
};

/**
 * Returns the SDR primary conversion from @p source to @p target.
 *
 * Only BT.2020 SDR and sRGB are understood as sources and Display P3/sRGB as targets. Any other
 * pair (including HDR spaces) returns the identity; this helper deliberately does not imply HDR
 * output support.
 */
[[nodiscard]] inline EffectColorConversion effectColorConversion(const EffectColorSpace source,
    const EffectColorSpace target) {
  EffectColorConversion conversion;
  if (source == target) {
    return conversion;
  }
  if (source == EffectColorSpace::BT2020SDR && target == EffectColorSpace::DisplayP3) {
    conversion.linear = true;
    conversion.rows[0][0] = 1.343791f;
    conversion.rows[0][1] = -0.282228f;
    conversion.rows[0][2] = -0.061409f;
    conversion.rows[1][0] = -0.065290f;
    conversion.rows[1][1] = 1.075795f;
    conversion.rows[1][2] = -0.010492f;
    conversion.rows[2][0] = 0.002825f;
    conversion.rows[2][1] = -0.019601f;
    conversion.rows[2][2] = 1.016790f;
    return conversion;
  }
  if (source == EffectColorSpace::BT2020SDR && target == EffectColorSpace::SRGB) {
    conversion.linear = true;
    conversion.rows[0][0] = 1.660490f;
    conversion.rows[0][1] = -0.587639f;
    conversion.rows[0][2] = -0.072851f;
    conversion.rows[1][0] = -0.124550f;
    conversion.rows[1][1] = 1.132900f;
    conversion.rows[1][2] = -0.008350f;
    conversion.rows[2][0] = -0.018152f;
    conversion.rows[2][1] = -0.100578f;
    conversion.rows[2][2] = 1.118730f;
    return conversion;
  }
  if (source == EffectColorSpace::SRGB && target == EffectColorSpace::DisplayP3) {
    conversion.linear = true;
    conversion.rows[0][0] = 0.822592f;
    conversion.rows[0][1] = 0.177561f;
    conversion.rows[0][2] = 0.000000f;
    conversion.rows[1][0] = 0.033199f;
    conversion.rows[1][1] = 0.966814f;
    conversion.rows[1][2] = 0.000000f;
    conversion.rows[2][0] = 0.017085f;
    conversion.rows[2][1] = 0.072397f;
    conversion.rows[2][2] = 0.910532f;
    return conversion;
  }
  return conversion;
}

} // namespace coral

#endif // CORAL_EFFECT_EFFECT_COLOR_CONVERSION_H
