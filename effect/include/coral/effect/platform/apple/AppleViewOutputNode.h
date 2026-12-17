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

#ifndef CORAL_APPLE_VIEW_OUTPUT_NODE_H
#define CORAL_APPLE_VIEW_OUTPUT_NODE_H

#include <coral/effect/EffectOutputNode.h>

#include <memory>

namespace coral {

/**
 * Presents the graph's final frame in an Apple native view or layer.
 *
 * This is the Apple counterpart of `WindowsSwapChainOutputNode` and `LinuxX11OutputNode`.
 * `create()` accepts any of:
 *
 *  - an `NSView*` (macOS) or `UIView*` (iOS);
 *  - a `CAMetalLayer*`, which is used directly;
 *  - any other `CALayer*`, including `AVPlayerLayer*`, in which case a `CAMetalLayer` child is
 *    added and kept sized to the host layer.
 *
 * The node retains the layer it presents into and borrows the view/layer passed to `create()`.
 * A view's layer is created or exposed on the main thread, so prefer calling `create()` from the
 * main thread (or from a thread that is not waiting for the main thread).
 *
 * Presentation uses the Metal backend, the platform default on Apple. The layer's drawable size
 * follows its bounds and `contentsScale`, or the configured output size when non-zero. The host
 * layer itself is not resized by this node; `VideoLayer` owns that geometry.
 */
class AppleViewOutputNode final : public EffectOutputNode {
public:
  /**
   * Creates a presentation node for @p nativeViewOrLayer.
   *
   * @param nativeViewOrLayer an `NSView*`/`UIView*`, `CAMetalLayer*` or other `CALayer*`.
   * @return the node, or null when the handle is null or not a view/layer object.
   */
  static std::shared_ptr<AppleViewOutputNode> create(void* nativeViewOrLayer);

  ~AppleViewOutputNode() override;

  bool isReady() const noexcept override;
  EffectResult configure(const EffectOutputConfig& config) override;

  /** The view or layer passed to `create()`. Borrowed. */
  [[nodiscard]] void* nativeView() const noexcept;

  /** The `CAMetalLayer*` the node renders into. Retained by the node for its lifetime. */
  [[nodiscard]] void* metalLayer() const noexcept;

  /** Implementation detail; opaque to a client. */
  struct State;

private:
  explicit AppleViewOutputNode(void* nativeViewOrLayer);

  std::shared_ptr<State> mState;
};

} // namespace coral

#endif // CORAL_APPLE_VIEW_OUTPUT_NODE_H
