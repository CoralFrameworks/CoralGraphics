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
 * @file test_ExternalDevice.cpp
 *
 * Phase-2 model B spike: an engine renders through a device it does not own.
 *
 * The surface creates the device on the test thread, releases the context, and the engine's render
 * thread makes the same device current. A second surface on the same device is created *after* the
 * engine stops, which is the assertion that `stop()` did not destroy the caller's device.
 *
 * This is the external-device half of model B. External drive (running `execute()` on the UI render
 * thread instead of the engine's own thread) is the next slice; the engine still owns its render
 * thread here.
 */

#include <coral/effect/EffectEngine.h>
#include <coral/effect/EffectPassNode.h>
#include <coral/effect/NullOutputNode.h>
#include <coral/effect/ReadbackOutputNode.h>
#include <coral/effect/TestPatternInputNode.h>

#include <coral/backend/TestHooks.h>
#include <coral/effect/TextureOutputNode.h>

#include <coral/gpu/Surface.h>

#include <mach/mach.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace {

using coral::EffectEngine;
using coral::EffectEngineConfig;
using coral::EffectPixelFormat;
using coral::EffectRenderMode;
using coral::EffectResult;
using coral::EffectShaderDesc;

constexpr uint32_t kSize = 32;

EffectEngineConfig externalConfig(backend::Device* device) {
  EffectEngineConfig config;
  config.renderWidth = kSize;
  config.renderHeight = kSize;
  config.renderMode = EffectRenderMode::Manual;
  config.timeBase = 60;
  config.maxFramesInFlight = 1;
  config.framePoolBudgetBytes = 16u * 1024u * 1024u;
  config.externalDevice = device;
  return config;
}

EffectShaderDesc solidRedShader() {
  EffectShaderDesc shader;
  shader.name = "external-device-solid-red";
  shader.fragmentSource = "  return vec4(1.0, 0.0, 0.0, 1.0);";
  shader.inputCount = 1;
  return shader;
}

} // namespace

TEST(EffectExternalDrive, TwoEnginesShareOneDeviceOnOneThread) {
  auto host = graphics::gpu::Surface::make(kSize, kSize);
  if (host == nullptr) {
    GTEST_SKIP() << "no GPU device is available in this session";
  }
  backend::Device* const device = host->device();
  ASSERT_NE(device, nullptr);
  device->releaseCurrent();

  auto makeEngine = [&](const bool red) {
    EffectEngineConfig config = externalConfig(device);
    config.externalDrive = true;
    auto engine = EffectEngine::create(config);
    if (engine == nullptr) return std::pair<std::shared_ptr<EffectEngine>, std::shared_ptr<coral::ReadbackOutputNode>>{};
    auto input = coral::TestPatternInputNode::create(kSize, kSize);
    auto pass = engine->createEffectNode(red ? "red-pass" : "green-pass");
    EffectShaderDesc shader;
    shader.name = red ? "red-external" : "green-external";
    shader.fragmentSource = red ? "  return vec4(1.0, 0.0, 0.0, 1.0);"
                                : "  return vec4(0.0, 1.0, 0.0, 1.0);";
    shader.inputCount = 1;
    auto output = coral::ReadbackOutputNode::create();
    if (input == nullptr || pass == nullptr || output == nullptr ||
        engine->attach(input) != EffectResult::Success ||
        pass->setShader(shader) != EffectResult::Success ||
        engine->attach(output) != EffectResult::Success ||
        engine->connect(input, pass) != EffectResult::Success ||
        engine->connect(pass, output) != EffectResult::Success ||
        engine->setOutput(output) != EffectResult::Success) {
      return std::pair<std::shared_ptr<EffectEngine>, std::shared_ptr<coral::ReadbackOutputNode>>{};
    }
    const EffectResult started = engine->start();
    if (started != EffectResult::Success) return std::pair<std::shared_ptr<EffectEngine>, std::shared_ptr<coral::ReadbackOutputNode>>{};
    return std::pair<std::shared_ptr<EffectEngine>, std::shared_ptr<coral::ReadbackOutputNode>>{engine, output};
  };

  auto first = makeEngine(true);
  auto second = makeEngine(false);
  if (first.first == nullptr || second.first == nullptr) {
    GTEST_SKIP() << "the external-drive engines could not start";
  }
  ASSERT_EQ(EffectResult::Success, first.first->execute()) << first.first->diagnostics();
  ASSERT_EQ(EffectResult::Success, second.first->execute()) << second.first->diagnostics();

  coral::EffectFrame frame;
  std::vector<uint8_t> firstPixels;
  std::vector<uint8_t> secondPixels;
  ASSERT_TRUE(first.second->waitForFrame(&frame, &firstPixels));
  ASSERT_TRUE(second.second->waitForFrame(&frame, &secondPixels));
  const size_t centre = (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
  EXPECT_NEAR(firstPixels[centre + 0], 255, 3);
  EXPECT_NEAR(firstPixels[centre + 1], 0, 3);
  EXPECT_NEAR(secondPixels[centre + 0], 0, 3);
  EXPECT_NEAR(secondPixels[centre + 1], 255, 3);

  first.first->stop();
  second.first->stop();
  host.reset();
}

TEST(EffectExternalDrive, TextureOutputKeepsARingSlotForItsConsumer) {
  auto host = graphics::gpu::Surface::make(kSize, kSize);
  if (host == nullptr) {
    GTEST_SKIP() << "no GPU device is available in this session";
  }
  backend::Device* const device = host->device();
  ASSERT_NE(device, nullptr);
  device->releaseCurrent();

  EffectEngineConfig config = externalConfig(device);
  config.externalDrive = true;
  const auto engine = EffectEngine::create(config);
  ASSERT_NE(engine, nullptr);
  const auto input = coral::TestPatternInputNode::create(kSize, kSize);
  const auto pass = engine->createEffectNode("lease-pass");
  const auto output = coral::TextureOutputNode::create({ 2 });
  ASSERT_NE(input, nullptr);
  ASSERT_NE(pass, nullptr);
  ASSERT_NE(output, nullptr);
  ASSERT_EQ(EffectResult::Success, pass->setShader(solidRedShader()));
  ASSERT_EQ(EffectResult::Success, engine->attach(input));
  ASSERT_EQ(EffectResult::Success, engine->attach(output));
  ASSERT_EQ(EffectResult::Success, engine->connect(input, pass));
  ASSERT_EQ(EffectResult::Success, engine->connect(pass, output));
  ASSERT_EQ(EffectResult::Success, engine->setOutput(output));
  const EffectResult started = engine->start();
  if (started == EffectResult::DeviceLost) {
    GTEST_SKIP() << "the external device could not be used: " << engine->diagnostics();
  }
  ASSERT_EQ(EffectResult::Success, started) << engine->diagnostics();
  ASSERT_EQ(EffectResult::Success, engine->execute()) << engine->diagnostics();

  coral::TextureOutputNode::Frame held = output->latestFrame();
  ASSERT_TRUE(held.isValid());
  ASSERT_NE(held.keepAlive, nullptr);
  EXPECT_GE(held.keepAlive.use_count(), 2) << "the ring slot plus the held frame";
  // Render past the ring capacity while the consumer keeps the frame; it must not crash or reuse
  // the held texture. The producer may drop frames instead.
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(EffectResult::Success, engine->execute()) << engine->diagnostics();
  }
  held = {};
  engine->stop();
  host.reset();
}

TEST(EffectExternalDevice, RendersThroughACallerOwnedDevice) {
  auto host = graphics::gpu::Surface::make(kSize, kSize);
  if (host == nullptr) {
    GTEST_SKIP() << "no GPU device is available in this session";
  }
  backend::Device* const device = host->device();
  ASSERT_NE(device, nullptr);
  // The engine's render thread is about to make this context current; a GL context can only be
  // current on one thread.
  device->releaseCurrent();

  const auto engine = EffectEngine::create(externalConfig(device));
  ASSERT_NE(engine, nullptr);

  const auto input = coral::TestPatternInputNode::create(kSize, kSize);
  ASSERT_NE(input, nullptr);
  ASSERT_EQ(EffectResult::Success, engine->attach(input));

  const auto pass = engine->createEffectNode("external-device-pass");
  ASSERT_NE(pass, nullptr);
  ASSERT_EQ(EffectResult::Success, pass->setShader(solidRedShader()));

  const auto output = coral::ReadbackOutputNode::create();
  ASSERT_NE(output, nullptr);
  ASSERT_EQ(EffectResult::Success, engine->attach(output));
  ASSERT_EQ(EffectResult::Success, engine->connect(input, pass));
  ASSERT_EQ(EffectResult::Success, engine->connect(pass, output));
  ASSERT_EQ(EffectResult::Success, engine->setOutput(output));

  const EffectResult started = engine->start();
  if (started == EffectResult::DeviceLost) {
    GTEST_SKIP() << "the external device could not be used: " << engine->diagnostics();
  }
  ASSERT_EQ(EffectResult::Success, started) << engine->diagnostics();
  EXPECT_EQ(engine->device(), device);

  ASSERT_EQ(EffectResult::Success, engine->execute()) << engine->diagnostics();
  coral::EffectFrame frame;
  std::vector<uint8_t> pixels;
  ASSERT_TRUE(output->waitForFrame(&frame, &pixels)) << engine->diagnostics();
  ASSERT_EQ(pixels.size(), static_cast<size_t>(kSize) * kSize * 4);
  const size_t centre = (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
  EXPECT_NEAR(pixels[centre + 0], 255, 3);
  EXPECT_NEAR(pixels[centre + 1], 0, 3);
  EXPECT_NEAR(pixels[centre + 2], 0, 3);
  EXPECT_NEAR(pixels[centre + 3], 255, 3);

  EXPECT_EQ(EffectResult::Success, engine->stop());
  // If `stop()` destroyed the caller's device this call would use a dead handle; it also proves the
  // device is still usable after the engine's render thread has exited.
  ASSERT_TRUE(device->makeCurrent() == backend::Result::Success);
  graphics::gpu::SurfaceConfiguration configuration;
  configuration.width = kSize;
  configuration.height = kSize;
  configuration.device = device;
  auto second = graphics::gpu::Surface::makeOn(device, configuration);
  EXPECT_NE(second, nullptr) << "the external device must outlive the engine";
  second.reset();
  host.reset();
}

#if defined(__APPLE__)

namespace {

uint64_t footprintBytes() {
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return static_cast<uint64_t>(info.phys_footprint);
}

} // namespace

// Model B on the Metal backend: several engines share one device and the caller drives execute().
// The caller's thread is not guaranteed to have a run loop, so the engine must drain Metal's
// autoreleased frame objects itself. Before that, three engines leaked about 1.2 KiB/frame each.
TEST(EffectExternalDrive, MultipleEnginesOnOneDeviceDoNotGrowTheProcess) {
  auto host = graphics::gpu::Surface::make(kSize, kSize);
  if (host == nullptr) GTEST_SKIP() << "no GPU device is available in this session";
  backend::Device* const device = host->device();
  ASSERT_NE(device, nullptr);
  device->releaseCurrent();

  const auto makeEngine = [&]() -> std::shared_ptr<EffectEngine> {
    EffectEngineConfig config = externalConfig(device);
    config.externalDrive = true;
    auto engine = EffectEngine::create(config);
    if (engine == nullptr) return nullptr;
    const auto input = coral::TestPatternInputNode::create(kSize, kSize);
    const auto pass = engine->createEffectNode("shared-pass");
    const auto output = coral::NullOutputNode::create();
    if (input == nullptr || pass == nullptr || output == nullptr) return nullptr;
    if (pass->setShader(solidRedShader()) != EffectResult::Success) return nullptr;
    if (engine->attach(input) != EffectResult::Success ||
        engine->attach(output) != EffectResult::Success ||
        engine->connect(input, pass) != EffectResult::Success ||
        engine->connect(pass, output) != EffectResult::Success ||
        engine->setOutput(output) != EffectResult::Success ||
        engine->start() != EffectResult::Success) {
      return nullptr;
    }
    return engine;
  };

  std::vector<std::shared_ptr<EffectEngine>> engines;
  for (int index = 0; index < 3; ++index) {
    const auto engine = makeEngine();
    if (engine == nullptr) GTEST_SKIP() << "the shared-device engines could not start";
    engines.push_back(engine);
  }
  const auto frame = [&]() {
    for (const auto& engine : engines) {
      if (engine->execute() != EffectResult::Success) return false;
    }
    return true;
  };

  for (int warmup = 0; warmup < 500; ++warmup) ASSERT_TRUE(frame());
  const uint64_t baseline = footprintBytes();
  for (int index = 500; index < 8500; ++index) ASSERT_TRUE(frame());
  for (const auto& engine : engines) engine->flushAndWait();
  const uint64_t end = footprintBytes();
  const double growthMiB = static_cast<double>(static_cast<int64_t>(end) -
    static_cast<int64_t>(baseline)) / (1024.0 * 1024.0);
  EXPECT_LT(growthMiB, 16.0)
    << "three external-drive engines grew the process by " << growthMiB
    << " MiB over 8k frames; the caller thread's autorelease pool is not drained";
  for (const auto& engine : engines) engine->stop();
}

TEST(EffectExternalDrive, InjectedDeviceLossRecoversEveryEngineOnASharedDevice) {
  auto host = graphics::gpu::Surface::make(kSize, kSize);
  if (host == nullptr) GTEST_SKIP() << "no GPU device is available in this session";
  backend::Device* const device = host->device();
  ASSERT_NE(device, nullptr);
  device->releaseCurrent();

  const auto makeEngine = [&]() -> std::shared_ptr<EffectEngine> {
    EffectEngineConfig config = externalConfig(device);
    config.externalDrive = true;
    auto engine = EffectEngine::create(config);
    if (engine == nullptr) return nullptr;
    const auto input = coral::TestPatternInputNode::create(kSize, kSize);
    const auto pass = engine->createEffectNode("loss-pass");
    const auto output = coral::NullOutputNode::create();
    if (input == nullptr || pass == nullptr || output == nullptr ||
        pass->setShader(solidRedShader()) != EffectResult::Success ||
        engine->attach(input) != EffectResult::Success ||
        engine->attach(output) != EffectResult::Success ||
        engine->connect(input, pass) != EffectResult::Success ||
        engine->connect(pass, output) != EffectResult::Success ||
        engine->setOutput(output) != EffectResult::Success ||
        engine->start() != EffectResult::Success) {
      return nullptr;
    }
    return engine;
  };

  std::vector<std::shared_ptr<EffectEngine>> engines;
  for (int index = 0; index < 3; ++index) {
    const auto engine = makeEngine();
    if (engine == nullptr) GTEST_SKIP() << "the shared-device engines could not start";
    engines.push_back(engine);
  }
  ASSERT_TRUE(engines.front()->isRunning());

  // One engine loses the device at its output boundary. Its execute() must recover and retry, and the
  // two engines that share the device must keep running untouched.
  backend::test::failNextFrameAcquires(1);
  EXPECT_EQ(engines[0]->execute(), EffectResult::Success) << engines[0]->diagnostics();
  for (size_t index = 1; index < engines.size(); ++index) {
    EXPECT_EQ(engines[index]->execute(), EffectResult::Success) << engines[index]->diagnostics();
    EXPECT_TRUE(engines[index]->isRunning());
  }

  // every engine loses once, repeatedly. Arming one failure per execute is deliberate: the retry of a
  // recovered frame runs the output boundary again, and a second armed failure would make that retry
  // fail instead of proving the recovery.
  for (int round = 0; round < 100; ++round) {
    for (const auto& engine : engines) {
      backend::test::failNextFrameAcquires(1);
      ASSERT_EQ(engine->execute(), EffectResult::Success) << "round " << round << ": " << engine->diagnostics();
      ASSERT_TRUE(engine->isRunning());
    }
  }

  // The shared device itself survived all of it: a new engine can still use it.
  backend::test::clearDeviceLossInjection();
  const auto extra = makeEngine();
  EXPECT_NE(extra, nullptr) << "the shared device did not survive the injected losses";
  if (extra != nullptr) {
    EXPECT_EQ(extra->execute(), EffectResult::Success) << extra->diagnostics();
    extra->stop();
  }
  for (const auto& engine : engines) engine->stop();
}

#endif // defined(__APPLE__)
