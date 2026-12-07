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
 * @file test_WindowsD3D11Input.cpp
 *
 * The Windows D3D11 shared-texture input, end to end: a D3D11 texture is cleared to green, handed to the
 * engine as a shared NT handle, sampled by a pass, and read back. On the Vulkan backend this exercises the
 * zero-copy import; on the OpenGL backend it exercises the staging fallback.
 */

#include <coral/backend/Device.h>
#include <coral/backend/Handles.h>
#include <coral/effect/EffectEngine.h>
#include <coral/effect/EffectPassNode.h>
#include <coral/effect/NullOutputNode.h>
#include <coral/effect/PixelBufferView.h>
#include <coral/effect/ReadbackOutputNode.h>
#include <coral/effect/platform/win/WindowsD3D11InputNode.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <memory>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kSize = 16;

struct D3D11Texture {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> texture;

  bool create(const float rgba[4]) {
    // 11_1 is deliberately absent: requesting it on a runtime without the 11.1 interface makes the
    // whole D3D11CreateDevice call fail with E_INVALIDARG.
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(created)) {
      // A headless/remote session has no hardware D3D11 device; WARP can still produce and share a texture.
      const HRESULT hardware = created;
      created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                  static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, &level, &context);
      if (FAILED(created)) {
        std::fprintf(stderr, "D3D11CreateDevice hardware=0x%08X warp=0x%08X\n", static_cast<unsigned>(hardware),
                     static_cast<unsigned>(created));
        return false;
      }
    }

    D3D11_TEXTURE2D_DESC description{};
    description.Width = kSize;
    description.Height = kSize;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    // A shared NT handle is what the Vulkan import consumes; the node turns it into one itself, but the
    // resource has to be created shareable. WARP/headless devices reject NT handles, so the test falls
    // back to the legacy shared handle, which still exercises the node's staging/upload path.
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    HRESULT textureResult = device->CreateTexture2D(&description, nullptr, &texture);
    if (FAILED(textureResult) || texture == nullptr) {
      std::fprintf(stderr, "CreateTexture2D shared NT failed: 0x%08X; trying the legacy shared handle\n",
                   static_cast<unsigned>(textureResult));
      texture.Reset();
      description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      textureResult = device->CreateTexture2D(&description, nullptr, &texture);
    }
    if (FAILED(textureResult) || texture == nullptr) {
      std::fprintf(stderr, "CreateTexture2D legacy shared failed: 0x%08X\n", static_cast<unsigned>(textureResult));
      return false;
    }

    ComPtr<ID3D11RenderTargetView> view;
    const HRESULT viewResult = device->CreateRenderTargetView(texture.Get(), nullptr, &view);
    if (FAILED(viewResult) || view == nullptr) {
      std::fprintf(stderr, "CreateRenderTargetView failed: 0x%08X\n", static_cast<unsigned>(viewResult));
      return false;
    }
    context->ClearRenderTargetView(view.Get(), rgba);
    context->Flush();
    return true;
  }
};

/**
 * A shared P010 surface with a flat limited-range picture: 10-bit luma and chroma code @p code.
 *
 * P010 stores its ten significant bits in the high bits of each 16-bit word, which is why the values
 * written here are `code << 6`.
 */
struct P010Texture {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> texture;

  bool create(const uint16_t code, const uint32_t size) { return create(code, code, size); }

  bool create(const uint16_t lumaCode, const uint16_t chromaCode, const uint32_t size) {
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(created)) {
      created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                  static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, &level, &context);
    }
    if (FAILED(created) || device == nullptr || context == nullptr) return false;

    // D3D11 aligns a P010 row to 128 bytes. At a width whose luma row already meets that alignment the
    // D3D11 and Vulkan plane pitches agree; a 16-pixel test surface is the pathological case where they
    // do not, and its chroma plane is not representative of a real video surface.
    const uint32_t rowPitch = ((size * 2 + 127) / 128) * 128;
    const uint32_t rowWords = rowPitch / 2;
    const uint32_t chromaRows = size / 2;
    std::vector<uint16_t> pixels(static_cast<size_t>(rowWords) * (size + chromaRows));
    const uint16_t luma = static_cast<uint16_t>(lumaCode << 6);
    const uint16_t chroma = static_cast<uint16_t>(chromaCode << 6);
    for (uint32_t row = 0; row < size; ++row) {
      for (uint32_t column = 0; column < rowWords; ++column) {
        pixels[static_cast<size_t>(row) * rowWords + column] = luma;
      }
    }
    for (uint32_t row = 0; row < chromaRows; ++row) {
      for (uint32_t column = 0; column < rowWords; ++column) {
        pixels[static_cast<size_t>(size) * rowWords + static_cast<size_t>(row) * rowWords + column] = chroma;
      }
    }

    D3D11_TEXTURE2D_DESC description{};
    description.Width = size;
    description.Height = size;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_P010;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // A P010 texture rejects SHARED_NTHANDLE on its own; the keyed mutex is what the driver requires for
    // an NT-shared planar surface.
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    if (FAILED(device->CreateTexture2D(&description, nullptr, &texture)) || texture == nullptr) return false;

    ComPtr<IDXGIKeyedMutex> mutex;
    if (SUCCEEDED(texture.As(&mutex)) && mutex != nullptr && FAILED(mutex->AcquireSync(0, 1000))) return false;
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), rowPitch,
                               static_cast<UINT>(pixels.size() * sizeof(uint16_t)));
    if (mutex != nullptr) mutex->ReleaseSync(0);
    context->Flush();
    return true;
  }
};

TEST(WindowsD3D11Input, QueuedTexturesKeepTheirOwnTimestamps) {
  const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
  const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
  D3D11Texture first;
  D3D11Texture second;
  if (!first.create(red) || !second.create(green)) GTEST_SKIP() << "no D3D11 device on this machine";

  coral::EffectEngineConfig config;
  config.renderWidth = kSize;
  config.renderHeight = kSize;
  config.renderMode = coral::EffectRenderMode::Manual;

  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::WindowsD3D11InputNode::create(first.texture.Get(), kSize, kSize,
                                                          coral::EffectPixelFormat::RGBA8, 2);
  const auto pass = engine->createEffectNode("queue");
  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);
  ASSERT_EQ(input->submit(first.texture.Get(), kSize, kSize, coral::EffectPixelFormat::RGBA8,
                          coral::RenderTime::fromTicks(10, 60)),
            coral::EffectResult::Success);
  ASSERT_EQ(input->submit(second.texture.Get(), kSize, kSize, coral::EffectPixelFormat::RGBA8,
                          coral::RenderTime::fromTicks(20, 60)),
            coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-queue";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();

  std::vector<uint8_t> pixels;
  coral::EffectFrame delivered;
  for (uint32_t frame = 0; frame < 2; ++frame) {
    ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();
    ASSERT_TRUE(output->waitForFrame(&delivered, &pixels));
    const size_t centre = (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
    if (frame == 0) {
      EXPECT_EQ(delivered.timestamp().value, 10);
      EXPECT_NEAR(pixels[centre + 0], 255, 4);
      EXPECT_NEAR(pixels[centre + 1], 0, 4);
    } else {
      EXPECT_EQ(delivered.timestamp().value, 20);
      EXPECT_NEAR(pixels[centre + 0], 0, 4);
      EXPECT_NEAR(pixels[centre + 1], 255, 4);
    }
  }
  engine->stop();
}

} // namespace

TEST(WindowsD3D11Input, ASharedTextureReachesTheReadback) {
  const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
  D3D11Texture producer;
  if (!producer.create(green)) GTEST_SKIP() << "no D3D11 device on this machine";

  coral::EffectEngineConfig config;
  config.renderWidth = kSize;
  config.renderHeight = kSize;
  config.renderMode = coral::EffectRenderMode::Manual;
  config.timeBase = 60;

  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::WindowsD3D11InputNode::create(producer.texture.Get(), kSize, kSize);
  const auto pass = engine->createEffectNode("copy");
  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);
  ASSERT_EQ(input->submit(producer.texture.Get(), kSize, kSize, coral::EffectPixelFormat::RGBA8,
                          coral::RenderTime::fromTicks(77, 60)),
            coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-copy";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();
  ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();

  std::vector<uint8_t> pixels;
  coral::EffectFrame delivered;
  ASSERT_TRUE(output->waitForFrame(&delivered, &pixels)) << engine->diagnostics();
  ASSERT_TRUE(delivered.isValid());
  EXPECT_EQ(delivered.timestamp().value, 77);
  EXPECT_EQ(delivered.timestamp().timescale, 60u);
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kSize) * kSize * 4);
  const size_t centre = (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
  EXPECT_NEAR(pixels[centre + 0], 0, 4);
  EXPECT_NEAR(pixels[centre + 1], 255, 4);
  EXPECT_NEAR(pixels[centre + 2], 0, 4);
  EXPECT_NEAR(pixels[centre + 3], 255, 4);
  engine->stop();
}

TEST(WindowsD3D11Input, P010SurfaceReachesTheReadbackThroughTwoPlanes) {
  // The decoder's P010 surface is one two-plane resource. The node maps its two planes into R16/R16G16
  // textures; the effect's NV12 conversion applies the BT.2020 matrix and writes the SDR RGBA8 frame.
  constexpr uint32_t kP010Size = 256;
  P010Texture producer;
  if (!producer.create(512, kP010Size)) GTEST_SKIP() << "no D3D11 device that can create a shared P010 texture";

  coral::EffectEngineConfig config;
  config.renderWidth = kP010Size;
  config.renderHeight = kP010Size;
  config.renderMode = coral::EffectRenderMode::Manual;

  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);

  const auto input = coral::WindowsD3D11InputNode::create(producer.texture.Get(), kP010Size, kP010Size,
                                                          coral::EffectPixelFormat::YUV420);
  const auto pass = engine->createEffectNode("p010-copy");
  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);

  input->setHdrToneMap(coral::EffectToneMapMode::Reinhard, 1.0f, 100.0f);
  coral::PixelBufferView view;
  view.width = kP010Size;
  view.height = kP010Size;
  view.format = coral::EffectPixelFormat::YUV420;
  view.storage = coral::PixelBufferStorageKind::D3D11Texture;
  view.nativeKind = coral::NativeHandleKind::D3D11Texture2D;
  view.nativeHandle = producer.texture.Get();
  view.p010 = true;
  view.bt2020 = true;
  view.timestamp = coral::RenderTime::fromTicks(31, 60);
  ASSERT_EQ(input->submit(view), coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-p010-copy";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();

  ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();

  std::vector<uint8_t> pixels;
  coral::EffectFrame delivered;
  ASSERT_TRUE(output->waitForFrame(&delivered, &pixels)) << engine->diagnostics();
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kP010Size) * kP010Size * 4);
  const size_t centre = (static_cast<size_t>(kP010Size / 2) * kP010Size + kP010Size / 2) * 4;
  // P010 code 512 in limited range is 0.511 after the 64..940 expansion, and the grey has no chroma.
  EXPECT_NEAR(pixels[centre + 0], 130, 5);
  EXPECT_NEAR(pixels[centre + 1], 130, 5);
  EXPECT_NEAR(pixels[centre + 2], 130, 5);
  EXPECT_NEAR(pixels[centre + 3], 255, 4);
  EXPECT_TRUE(input->isZeroCopy()) << "the P010 surface should stay on the GPU";
  engine->stop();
}

TEST(WindowsD3D11Input, P010HlgSurfaceToneMapsToSdr) {
  constexpr uint32_t kP010Size = 128;
  P010Texture producer;
  // A mid-grey HLG signal: 10-bit code 512 in limited range.
  if (!producer.create(512, kP010Size)) GTEST_SKIP() << "no D3D11 device that can create a shared P010 texture";

  coral::EffectEngineConfig config;
  config.renderWidth = kP010Size;
  config.renderHeight = kP010Size;
  config.renderMode = coral::EffectRenderMode::Manual;

  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::WindowsD3D11InputNode::create(producer.texture.Get(), kP010Size, kP010Size,
                                                          coral::EffectPixelFormat::YUV420);
  const auto pass = engine->createEffectNode("p010-hlg-copy");
  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);

  input->setHdrToneMap(coral::EffectToneMapMode::Auto, 1.0f, 0.0f);
  coral::PixelBufferView view;
  view.width = kP010Size;
  view.height = kP010Size;
  view.format = coral::EffectPixelFormat::YUV420;
  view.storage = coral::PixelBufferStorageKind::D3D11Texture;
  view.nativeKind = coral::NativeHandleKind::D3D11Texture2D;
  view.nativeHandle = producer.texture.Get();
  view.p010 = true;
  view.bt2020 = true;
  view.hdr = true;
  view.hdrTransfer = coral::EffectHdrTransfer::HLG;
  view.timestamp = coral::RenderTime::fromTicks(7, 60);
  ASSERT_EQ(input->submit(view), coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-p010-hlg-copy";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();
  ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();

  std::vector<uint8_t> pixels;
  coral::EffectFrame delivered;
  ASSERT_TRUE(output->waitForFrame(&delivered, &pixels)) << engine->diagnostics();
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kP010Size) * kP010Size * 4);
  const size_t centre = (static_cast<size_t>(kP010Size / 2) * kP010Size + kP010Size / 2) * 4;
  EXPECT_GT(pixels[centre + 0], 10);
  EXPECT_LT(pixels[centre + 0], 245);
  EXPECT_NEAR(pixels[centre + 0], pixels[centre + 1], 6);
  EXPECT_NEAR(pixels[centre + 1], pixels[centre + 2], 6);
  EXPECT_NEAR(pixels[centre + 3], 255, 4);
  engine->stop();
}

TEST(WindowsD3D11Input, P010PqSurfaceToneMapsToSdr) {
  constexpr uint32_t kP010Size = 128;
  // A mid-bright PQ code, the luma of the sky in the HDR10 fixture.
  P010Texture producer;
  if (!producer.create(590, 512, kP010Size)) GTEST_SKIP() << "no D3D11 device that can create a shared P010 texture";

  coral::EffectEngineConfig config;
  config.renderWidth = kP010Size;
  config.renderHeight = kP010Size;
  config.renderMode = coral::EffectRenderMode::Manual;

  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::WindowsD3D11InputNode::create(producer.texture.Get(), kP010Size, kP010Size,
                                                          coral::EffectPixelFormat::YUV420);
  const auto pass = engine->createEffectNode("p010-pq-copy");
  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);

  input->setHdrToneMap(coral::EffectToneMapMode::Auto, 1.0f, 0.0f);
  coral::PixelBufferView view;
  view.width = kP010Size;
  view.height = kP010Size;
  view.format = coral::EffectPixelFormat::YUV420;
  view.storage = coral::PixelBufferStorageKind::D3D11Texture;
  view.nativeKind = coral::NativeHandleKind::D3D11Texture2D;
  view.nativeHandle = producer.texture.Get();
  view.p010 = true;
  view.bt2020 = true;
  view.hdr = true;
  view.hdrTransfer = coral::EffectHdrTransfer::PQ;
  view.timestamp = coral::RenderTime::fromTicks(7, 60);
  ASSERT_EQ(input->submit(view), coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-p010-pq-copy";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();
  ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();

  std::vector<uint8_t> pixels;
  coral::EffectFrame delivered;
  ASSERT_TRUE(output->waitForFrame(&delivered, &pixels)) << engine->diagnostics();
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kP010Size) * kP010Size * 4);
  const size_t centre = (static_cast<size_t>(kP010Size / 2) * kP010Size + kP010Size / 2) * 4;
  EXPECT_GT(pixels[centre + 0], 10);
  EXPECT_NEAR(pixels[centre + 0], pixels[centre + 1], 6);
  EXPECT_NEAR(pixels[centre + 1], pixels[centre + 2], 6);
  engine->stop();
}

TEST(WindowsD3D11Input, P0104KComputeBenchmark) {
  constexpr uint32_t kBenchmarkSize = 3840;
  P010Texture producer;
  if (!producer.create(512, kBenchmarkSize)) GTEST_SKIP() << "no D3D11 device for the 4K benchmark";

  coral::EffectEngineConfig config;
  config.renderWidth = kBenchmarkSize;
  config.renderHeight = kBenchmarkSize;
  config.renderMode = coral::EffectRenderMode::Manual;
  config.framePoolBudgetBytes = 1024u * 1024u * 1024u;
  const auto engine = coral::EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::WindowsD3D11InputNode::create(producer.texture.Get(), kBenchmarkSize,
                                                          kBenchmarkSize, coral::EffectPixelFormat::YUV420);
  const auto pass = engine->createEffectNode("p010-4k");
  const auto output = coral::NullOutputNode::create();
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);

  input->setHdrToneMap(coral::EffectToneMapMode::Aces, 1.0f, 100.0f);
  coral::PixelBufferView view;
  view.width = kBenchmarkSize;
  view.height = kBenchmarkSize;
  view.format = coral::EffectPixelFormat::YUV420;
  view.storage = coral::PixelBufferStorageKind::D3D11Texture;
  view.nativeKind = coral::NativeHandleKind::D3D11Texture2D;
  view.nativeHandle = producer.texture.Get();
  view.p010 = true;
  view.bt2020 = true;
  view.hdr = true;
  view.hdrTransfer = coral::EffectHdrTransfer::HLG;
  view.timestamp = coral::RenderTime::fromTicks(1, 60);
  ASSERT_EQ(input->submit(view), coral::EffectResult::Success);

  coral::EffectShaderDesc shader;
  shader.name = "test/d3d11-p010-4k";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  ASSERT_EQ(pass->setShader(shader), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(input), coral::EffectResult::Success);
  ASSERT_EQ(engine->attach(output), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(input, pass), coral::EffectResult::Success);
  ASSERT_EQ(engine->connect(pass, output), coral::EffectResult::Success);
  ASSERT_EQ(engine->setOutput(output), coral::EffectResult::Success);

  const coral::EffectResult started = engine->start();
  if (started == coral::EffectResult::DeviceLost) GTEST_SKIP() << engine->diagnostics();
  ASSERT_EQ(started, coral::EffectResult::Success) << engine->diagnostics();
  const auto begin = std::chrono::steady_clock::now();
  for (int frame = 0; frame < 5; ++frame) {
    ASSERT_EQ(engine->execute(), coral::EffectResult::Success) << engine->diagnostics();
  }
  const double milliseconds = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - begin).count() / 5.0;
  std::printf("P010 4K compute+tone-map: %.2f ms/frame (%.1f fps), zero-copy=%d\n", milliseconds,
              1000.0 / milliseconds, input->isZeroCopy() ? 1 : 0);
  EXPECT_TRUE(input->isZeroCopy());
  engine->stop();
}
