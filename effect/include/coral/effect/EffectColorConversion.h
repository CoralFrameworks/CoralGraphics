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

#include <iomanip>
#include <sstream>
#include <string>

namespace coral {

/**
 * A linear-light colour conversion between the SDR/HDR graph spaces.
 *
 * `linear` is true when the caller must decode SDR-encoded values to linear light, multiply by
 * `rows`, and encode the result again. `pq` selects an HDR10 PQ target encoding at the SDR diffuse
 * white level in `sdrWhiteNits` (SDR-in-HDR presentation) and `hlg` selects an HLG target encoding;
 * with neither the result is SDR-encoded. When `linear` is false the conversion is the identity and
 * the encoded values can be passed through unchanged.
 */
struct EffectColorConversion {
  bool linear = false;
  bool pq = false;
  /** Encode an HLG target from linear light. */
  bool hlg = false;
  /** The source is already linear HDR (normalized to 10000 nits), not SDR-encoded. */
  bool sourceLinear = false;
  /** Tone-map a linear HDR source to SDR instead of applying a primary conversion. */
  bool toneMap = false;
  /** The target is linear HDR (BT.2020 normalized to 10000 nits), not SDR-encoded. */
  bool linearTarget = false;
  float sdrWhiteNits = 203.0f;
  float rows[3][3] = {
    { 1.0f, 0.0f, 0.0f },
    { 0.0f, 1.0f, 0.0f },
    { 0.0f, 0.0f, 1.0f },
  };
};

/**
 * Returns the colour conversion from @p source to @p target.
 *
 * BT.2020 SDR and sRGB are understood as sources, Display P3/sRGB as SDR targets, and BT.2020
 * PQ/HLG as HDR targets for an SDR graph (SDR-in-HDR presentation). A linear HDR source (the
 * RGBA16F graph, normalized to 10000 nits) maps to BT.2020 PQ or HLG directly or tone-maps to sRGB.
 * Any other pair returns the identity.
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
  if ((source == EffectColorSpace::SRGB || source == EffectColorSpace::BT2020SDR) &&
      target == EffectColorSpace::Linear) {
    conversion.linear = true;
    conversion.linearTarget = true;
    if (source == EffectColorSpace::SRGB) {
      conversion.rows[0][0] = 0.627404f;
      conversion.rows[0][1] = 0.329282f;
      conversion.rows[0][2] = 0.043314f;
      conversion.rows[1][0] = 0.069097f;
      conversion.rows[1][1] = 0.919540f;
      conversion.rows[1][2] = 0.011363f;
      conversion.rows[2][0] = 0.016392f;
      conversion.rows[2][1] = 0.088013f;
      conversion.rows[2][2] = 0.895595f;
    }
    return conversion;
  }
  if (source == EffectColorSpace::Linear) {
    if (target == EffectColorSpace::BT2020PQ) {
      conversion.linear = true;
      conversion.pq = true;
      conversion.sourceLinear = true;
      conversion.sdrWhiteNits = 10000.0f;
      return conversion;
    }
    if (target == EffectColorSpace::BT2020HLG) {
      conversion.linear = true;
      conversion.hlg = true;
      conversion.sourceLinear = true;
      conversion.sdrWhiteNits = 10000.0f;
      return conversion;
    }
    if (target == EffectColorSpace::SRGB) {
      conversion.linear = true;
      conversion.sourceLinear = true;
      conversion.toneMap = true;
      return conversion;
    }
    return conversion;
  }
  if ((target == EffectColorSpace::BT2020PQ || target == EffectColorSpace::BT2020HLG) &&
      (source == EffectColorSpace::SRGB || source == EffectColorSpace::BT2020SDR)) {
    conversion.linear = true;
    if (target == EffectColorSpace::BT2020PQ) {
      conversion.pq = true;
    } else {
      conversion.hlg = true;
    }
    if (source == EffectColorSpace::SRGB) {
      conversion.rows[0][0] = 0.627404f;
      conversion.rows[0][1] = 0.329282f;
      conversion.rows[0][2] = 0.043314f;
      conversion.rows[1][0] = 0.069097f;
      conversion.rows[1][1] = 0.919540f;
      conversion.rows[1][2] = 0.011363f;
      conversion.rows[2][0] = 0.016392f;
      conversion.rows[2][1] = 0.088013f;
      conversion.rows[2][2] = 0.895595f;
    }
    return conversion;
  }
  return conversion;
}

/**
 * Returns the fragment-shader body that applies the colour conversion to `uInput0` at `uv`.
 *
 * The body is suitable for an effect pass or a present program. Unsupported pairs return the plain
 * passthrough body. An SDR source is linearized and converted to BT.2020 HDR; the target selects
 * ST.2084 at the conversion's SDR white level, linear HDR at that white level, or tone-mapped sRGB
 * for a linear HDR source.
 */
[[nodiscard]] inline std::string effectColorConversionFragmentSource(const EffectColorSpace source,
    const EffectColorSpace target) {
  const auto conversion = effectColorConversion(source, target);
  if (!conversion.linear) {
    return "  return texture(uInput0, uv);";
  }
  if (conversion.toneMap) {
    return "  vec4 c = texture(uInput0, uv);\n"
           "  return vec4(effectToneMapSdr(max(c.rgb, vec3(0.0)) * 10000.0, 3, 203.0, 1.0), c.a);";
  }
  const auto row = [&conversion](const int index) {
    std::ostringstream out;
    out << std::setprecision(9) << "vec3(" << conversion.rows[index][0] << ", "
        << conversion.rows[index][1] << ", " << conversion.rows[index][2] << ")";
    return out.str();
  };
  std::string base;
  if (conversion.sourceLinear) {
    base = "  vec4 c = texture(uInput0, uv);\n"
           "  vec3 rgb = max(c.rgb, vec3(0.0));\n"
           "  vec3 converted = vec3(dot(rgb, " + row(0) + "), dot(rgb, " + row(1) +
           "), dot(rgb, " + row(2) + "));\n";
  } else {
    base = "  vec4 c = texture(uInput0, uv);\n"
           "  vec3 rgb = c.rgb;\n"
           "  vec3 linear = mix(rgb / 12.92, pow((rgb + 0.055) / 1.055, vec3(2.4)), "
           "step(vec3(0.04045), rgb));\n"
           "  vec3 converted = vec3(dot(linear, " + row(0) + "), dot(linear, " + row(1) +
           "), dot(linear, " + row(2) + "));\n";
  }
  if (conversion.pq) {
    std::ostringstream scale;
    scale << std::fixed << std::setprecision(9) << (conversion.sdrWhiteNits / 10000.0f);
    return base + "  vec3 scaled = max(converted, vec3(0.0)) * " + scale.str() + ";\n"
                  "  vec3 y = pow(scaled, vec3(0.1593017578125));\n"
                  "  vec3 pq = pow((vec3(0.8359375) + vec3(18.8515625) * y) / "
                  "(vec3(1.0) + vec3(18.6875) * y), vec3(78.84375));\n"
                  "  return vec4(clamp(pq, 0.0, 1.0), c.a);";
  }
  if (conversion.hlg) {
    std::ostringstream scale;
    scale << std::fixed << std::setprecision(9) << (conversion.sdrWhiteNits / 10000.0f);
    return base + "  vec3 scaled = max(converted, vec3(0.0)) * " + scale.str() + ";\n"
                  "  vec3 e = clamp(scaled * 10.0, 0.0, 1.0);\n"
                  "  vec3 low = sqrt(3.0 * e);\n"
                  "  vec3 high = 0.17883277 * log(max(12.0 * e - 0.28466892, vec3(1.0e-6))) + 0.55991073;\n"
                  "  return vec4(mix(low, high, step(vec3(1.0 / 12.0), e)), c.a);";
  }
  if (conversion.linearTarget) {
    std::ostringstream scale;
    scale << std::fixed << std::setprecision(9) << (conversion.sdrWhiteNits / 10000.0f);
    return base + "  return vec4(max(converted, vec3(0.0)) * " + scale.str() + ", c.a);";
  }
  return base + "  vec3 encoded = mix(converted * 12.92, 1.055 * pow(max(converted, vec3(0.0)), "
                "vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), converted));\n"
                "  return vec4(clamp(encoded, 0.0, 1.0), c.a);";
}

} // namespace coral

#endif // CORAL_EFFECT_EFFECT_COLOR_CONVERSION_H
