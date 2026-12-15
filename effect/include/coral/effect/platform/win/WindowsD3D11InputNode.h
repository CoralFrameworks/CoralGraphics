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

#ifndef CORAL_WINDOWS_D3D11_INPUT_NODE_H
#define CORAL_WINDOWS_D3D11_INPUT_NODE_H

#include <coral/effect/EffectInputNode.h>
#include <coral/effect/EffectTypes.h>

#include <cstdint>
#include <memory>

// The COM types are only named through pointers, so the public header does not pull in <d3d11.h>.
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace coral {

/**
 * An input node fed by a Direct3D 11 shared texture (a decoder, a capture engine, another compositor).
 *
 * The texture should be created with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE`; the node turns it into an
 * NT handle and either imports it zero-copy into the engine's Vulkan device or, when the backend cannot
 * import, copies it through a D3D11 staging texture and uploads the pixels. A legacy
 * `D3D11_RESOURCE_MISC_SHARED` texture is also accepted, but only through the staging fallback because
 * Vulkan cannot import a legacy handle.
 *
 * A bi-planar P010/NV12 surface takes a third path: a D3D11 compute pass reads its R16/R16G16 plane
 * views and writes two shared R16/R16G16 textures, which Vulkan imports as ordinary two-plane inputs.
 * That keeps the pixels on the GPU; the D3D11 plane view of a P010 surface is readable even where the
 * Vulkan multi-planar import's chroma plane is not.
 *
 * ## Synchronisation
 *
 * The node does not own the producer's device and cannot know when a new frame is complete. The caller
 * must only call `setTexture` or start sampling a texture whose contents are stable; `setTexture` while
 * frames are in flight is refused at the graph level by the engine's frame serialisation only for the
 * node's own state, not for the GPU. This is the same contract the RHI's native-texture import states.
 */
class WindowsD3D11InputNode final : public EffectInputNode {
public:
  /**
   * @param texture a shared D3D11 texture; the node takes its own reference.
   * @param format  the texture's colour layout: RGBA8 (DXGI R8G8B8A8), BGRA8, or YUV420 for a bi-planar
   *                NV12/P010 decoder surface. The bi-planar layout is confirmed from the texture's own
   *                DXGI format, which is what tells P010 from NV12.
   */
  static std::shared_ptr<WindowsD3D11InputNode> create(ID3D11Texture2D* texture, uint32_t width, uint32_t height,
                                                       EffectPixelFormat format = EffectPixelFormat::RGBA8,
                                                       uint32_t queueDepth = 4);

  ~WindowsD3D11InputNode() override;

  /** Replaces the source texture. Takes a reference; the previous one is released. */
  EffectResult setTexture(ID3D11Texture2D* texture, uint32_t width, uint32_t height,
                          EffectPixelFormat format = EffectPixelFormat::RGBA8);

  /**
   * Borrows the producer's D3D11 device and immediate context.
   *
   * <p>A decoder's output texture is usually not shareable, so the node cannot open it by handle. When
   * the host supplies the same device the decoder writes on, the bi-planar P010/NV12 path reads that
   * texture directly and only the compute pass's R16/R16G16 outputs are shared with the engine. The
   * host keeps both objects alive; the node only holds references.
   */
  void setD3D11Device(ID3D11Device* device, ID3D11DeviceContext* context);

  /**
   * Publishes a decoded frame: its texture and source PTS as one atomic update.
   *
   * This is the preferred producer entry point when frames carry timestamps. `setTexture` + `setTimestamp`
   * remain available for callers that set the PTS once and then swap textures.
   */
  EffectResult submit(ID3D11Texture2D* texture, uint32_t width, uint32_t height, EffectPixelFormat format,
                      RenderTime timestamp, std::shared_ptr<void> lifetime = nullptr);

  /**
   * The unified effect input entry point for a D3D11 texture view.
   *
   * A `YUV420` view is the HDR path: its `p010`, `bt2020`, `hdr`, `hdrTransfer` and HDR10 metadata fields
   * drive the import and tone mapping, and the graph receives the converted frame (SDR RGBA8 by
   * default; setGpuOutputFormat(RGBA16F) keeps linear HDR for a later pass, converting an SDR
   * source to linear BT.2020 at BT.2408's 203-nit diffuse white). The non-YUV overloads keep the
   * historical RGBA/BGRA behaviour.
   */
  EffectResult submit(const PixelBufferView& view) override;

  /**
   * Sets the source presentation time carried with subsequent frames.
   *
   * D3D11 textures do not carry a timestamp, so a decoder/capture producer has to pass its PTS here. Until
   * this is called the node uses the engine clock.
   */
  void setTimestamp(RenderTime timestamp);

  /**
   * Configures the HDR tone mapping a bi-planar P010/NV12 frame goes through.
   *
   * The transfer function, BT.2020 flag and HDR10 metadata are per-frame properties and come from
   * `submit(const PixelBufferView&)`; these are the presentation choices a caller makes once. The
   * conversion produces SDR RGBA8, so `paperWhiteNits` is the diffuse-white level the tone curve maps into
   * that range; a non-positive value keeps the transfer's default target. `Auto` resolves to Filament's
   * PBR-neutral compressor for PQ and GT7 for HLG. The controls have no effect on an SDR frame.
   */
  void setHdrToneMap(EffectToneMapMode mode, float exposure, float paperWhiteNits);

  /**
   * GPU output format of the bi-planar YUV conversion: RGBA8 (the SDR default) or RGBA16F.
   *
   * With RGBA16F an HDR P010/NV12 surface is delivered as linear light normalized to 10000 nits
   * instead of the tone-mapped SDR RGBA8 result; an SDR NV12 surface is decoded to linear BT.2020 at
   * 203-nit white. The setting does not convert RGBA/BGRA textures.
   */
  void setGpuOutputFormat(EffectPixelFormat format);
  [[nodiscard]] EffectPixelFormat gpuOutputFormat() const noexcept;

  bool hasFrame() const noexcept override;
  bool repeatLastFrame() const noexcept override;
  void setRepeatLastFrame(bool repeat) override;

  [[nodiscard]] uint32_t width() const noexcept;
  [[nodiscard]] uint32_t height() const noexcept;

  /**
   * Whether the last produced frame stayed in GPU memory.
   *
   * True for a directly imported RGBA/NV12 texture and for a P010 surface deinterleaved by the D3D11
   * compute pass into two Vulkan-imported R16/R16G16 textures. False only when the RGBA staging upload
   * fallback was used.
   */
  [[nodiscard]] bool isZeroCopy() const noexcept;

  /** Implementation detail; opaque to a client. */
  struct State;

private:
  WindowsD3D11InputNode(ID3D11Texture2D* texture, uint32_t width, uint32_t height, EffectPixelFormat format,
                        uint32_t queueDepth);

  EffectResult enqueue(ID3D11Texture2D* texture, uint32_t width, uint32_t height, EffectPixelFormat format,
                       uint32_t subresource, RenderTime timestamp, std::shared_ptr<void> lifetime, bool p010,
                       bool fullRange, bool bt709, bool bt2020, bool hdr, EffectHdrTransfer hdrTransfer,
                       uint32_t maxCll, uint32_t maxFall);

  std::shared_ptr<State> mState;
};

} // namespace coral

#endif // CORAL_WINDOWS_D3D11_INPUT_NODE_H
