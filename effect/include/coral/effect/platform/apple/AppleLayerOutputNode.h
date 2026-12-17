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

#ifndef CORAL_APPLE_LAYER_OUTPUT_NODE_H
#define CORAL_APPLE_LAYER_OUTPUT_NODE_H

#include <coral/effect/platform/apple/AppleViewOutputNode.h>

namespace coral {

/**
 * Backwards-compatible spelling of {@link AppleViewOutputNode}.
 *
 * The node accepts a view as well as a layer; the `AppleViewOutputNode` name reflects the view/layer
 * union, this alias keeps code that names the layer-targeted node working.
 */
using AppleLayerOutputNode = AppleViewOutputNode;

} // namespace coral

#endif // CORAL_APPLE_LAYER_OUTPUT_NODE_H
