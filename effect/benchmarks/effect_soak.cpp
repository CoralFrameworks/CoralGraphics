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

#include <coral/effect/EffectEngine.h>
#include <coral/effect/EffectPassNode.h>
#include <coral/effect/NullOutputNode.h>
#include <coral/effect/TestPatternInputNode.h>

#include <coral/backend/TestHooks.h>

#include <coral/backend/Device.h>
#include <coral/gpu/Surface.h>
#include <coral/effect/platform/apple/AppleIOSurfaceInputNode.h>
#include <coral/effect/platform/apple/AppleIOSurfaceOutputNode.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach.h>

namespace {

constexpr uint32_t fourCC(const char a, const char b, const char c, const char d) noexcept {
  return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) |
         (static_cast<uint32_t>(c) << 8) | static_cast<uint32_t>(d);
}

IOSurfaceRef createSurface(const int width, const int height, const uint8_t value) {
  CFMutableDictionaryRef properties = CFDictionaryCreateMutable(
    kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (properties == nullptr) return nullptr;
  const int32_t values[] = { width, height, width * 4, static_cast<int32_t>(fourCC('B', 'G', 'R', 'A')),
    width * height * 4 };
  const CFStringRef keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow,
    kIOSurfacePixelFormat, kIOSurfaceAllocSize };
  for (size_t index = 0; index < 5; ++index) {
    const CFNumberRef number = CFNumberCreate(
      kCFAllocatorDefault, kCFNumberSInt32Type, &values[index]);
    if (number == nullptr) continue;
    CFDictionarySetValue(properties, keys[index], number);
    CFRelease(number);
  }
  IOSurfaceRef surface = IOSurfaceCreate(properties);
  CFRelease(properties);
  if (surface == nullptr) return nullptr;
  IOSurfaceLock(surface, 0, nullptr);
  std::memset(IOSurfaceGetBaseAddress(surface), value,
    static_cast<size_t>(IOSurfaceGetBytesPerRow(surface)) * static_cast<size_t>(height));
  IOSurfaceUnlock(surface, 0, nullptr);
  return surface;
}

struct Surface {
  IOSurfaceRef ref = nullptr;
  explicit Surface(IOSurfaceRef surface) : ref(surface) {}
  ~Surface() { if (ref != nullptr) CFRelease(ref); }
  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;
};

double footprintMiB() {
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0.0;
  }
  return static_cast<double>(info.phys_footprint) / (1024.0 * 1024.0);
}

struct Slot {
  std::shared_ptr<coral::EffectEngine> engine;
  std::shared_ptr<coral::EffectPassNode> pass;
  std::shared_ptr<coral::TestPatternInputNode> input;
  std::shared_ptr<coral::EffectOutputNode> output;
  /** Per-engine IOSurface preview: one source and a three-slot output ring. */
  std::shared_ptr<coral::AppleIOSurfaceInputNode> appleInput;
  std::unique_ptr<Surface> inputSurface;
  std::vector<std::unique_ptr<Surface>> outputSurfaces;
  int width = 0;
  int height = 0;

  [[nodiscard]] bool submit(const int frame) {
    if (appleInput == nullptr || inputSurface == nullptr) return true;
    coral::EffectResult submitted = appleInput->submit(inputSurface->ref, width, height,
      coral::EffectPixelFormat::BGRA8, coral::RenderTime::fromTicks(frame, 60));
    if (submitted == coral::EffectResult::Busy) {
      engine->flushAndWait();
      submitted = appleInput->submit(inputSurface->ref, width, height,
        coral::EffectPixelFormat::BGRA8, coral::RenderTime::fromTicks(frame, 60));
    }
    return submitted == coral::EffectResult::Success;
  }
};

bool makeSlot(Slot& slot, backend::Device* device, const int salt, const bool externalDrive,
    const int width, const int height, const bool iosurface) {
  coral::EffectEngineConfig config;
  const char* backendName = std::getenv("EFFECT_SOAK_BACKEND");
  config.backend = backendName != nullptr && std::string(backendName) == "opengl"
    ? coral::EffectBackend::OpenGL : coral::EffectBackend::Metal;
  config.renderWidth = static_cast<uint32_t>(width);
  config.renderHeight = static_cast<uint32_t>(height);
  config.renderMode = coral::EffectRenderMode::Manual;
  config.timeBase = 60;
  config.maxFramesInFlight = 2;
  config.framePoolBudgetBytes = 16u * 1024u * 1024u;
  config.externalDevice = device;
  config.externalDrive = externalDrive;
  slot.engine = coral::EffectEngine::create(config);
  if (slot.engine == nullptr) return false;
  slot.width = width;
  slot.height = height;
  slot.pass = slot.engine->createEffectNode("pass" + std::to_string(salt));
  if (iosurface) {
    slot.inputSurface = std::make_unique<Surface>(
      createSurface(width, height, static_cast<uint8_t>(0x40 + salt)));
    if (slot.inputSurface->ref == nullptr) return false;
    slot.appleInput = coral::AppleIOSurfaceInputNode::create(slot.inputSurface->ref, width, height,
      coral::EffectPixelFormat::BGRA8);
    std::vector<IOSurfaceRef> targets;
    for (int index = 0; index < 3; ++index) {
      slot.outputSurfaces.emplace_back(std::make_unique<Surface>(
        createSurface(width, height, static_cast<uint8_t>(0x70 + salt + index))));
      if (slot.outputSurfaces.back()->ref == nullptr) return false;
      targets.push_back(slot.outputSurfaces.back()->ref);
    }
    slot.output = coral::AppleIOSurfaceOutputNode::createRing(std::move(targets), width, height,
      coral::EffectPixelFormat::BGRA8, [](uint32_t, IOSurfaceRef, int64_t) {});
  } else {
    slot.input = coral::TestPatternInputNode::create(static_cast<uint32_t>(width),
      static_cast<uint32_t>(height));
    slot.output = coral::NullOutputNode::create();
  }
  if (slot.pass == nullptr || slot.output == nullptr) return false;
  if (!iosurface && slot.input == nullptr) return false;
  coral::EffectShaderDesc shader;
  shader.name = "effect-soak-shared-" + std::to_string(salt);
  shader.fragmentSource = salt % 2 == 0
    ? "  return vec4(1.0, 0.0, 0.0, 1.0);"
    : "  return vec4(0.0, 0.0, 1.0, 1.0);";
  shader.inputCount = 1;
  if (slot.pass->setShader(shader) != coral::EffectResult::Success) return false;
  std::shared_ptr<coral::EffectInputNode> inputNode =
    iosurface ? std::static_pointer_cast<coral::EffectInputNode>(slot.appleInput)
              : std::static_pointer_cast<coral::EffectInputNode>(slot.input);
  if (slot.engine->attach(inputNode) != coral::EffectResult::Success ||
      slot.engine->attach(slot.output) != coral::EffectResult::Success ||
      slot.engine->connect(inputNode, slot.pass) != coral::EffectResult::Success ||
      slot.engine->connect(slot.pass, slot.output) != coral::EffectResult::Success ||
      slot.engine->setOutput(slot.output) != coral::EffectResult::Success) {
    return false;
  }
  return slot.engine->start() == coral::EffectResult::Success;
}

} // namespace

int main(int argc, char** argv) {
  std::string mode = "steady";
  int frames = 10000;
  int sampleEvery = 1000;
  int width = 640;
  int height = 360;
  bool repeat = false;
  bool nullOutput = false;
  int sleepMs = 0;
  bool flushEach = false;
  bool testPattern = false;
  int engines = 3;
  int recreateEvery = 300;
  int recoverEvery = 300;
  bool externalDrive = false;
  bool iosurface = false;
  int injectLossEvery = 0;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    const auto next = [&]() -> std::string { return index + 1 < argc ? argv[++index] : std::string(); };
    if (argument == "--mode") mode = next();
    else if (argument == "--frames") frames = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--sample") sampleEvery = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--width") width = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--height") height = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--repeat") repeat = true;
    else if (argument == "--null-output") nullOutput = true;
    else if (argument == "--sleep-ms") sleepMs = std::max(0, std::atoi(next().c_str()));
    else if (argument == "--flush-each") flushEach = true;
    else if (argument == "--test-pattern") testPattern = true;
    else if (argument == "--engines") engines = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--recreate-every") recreateEvery = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--recover-every") recoverEvery = std::max(1, std::atoi(next().c_str()));
    else if (argument == "--external-drive") externalDrive = true;
    else if (argument == "--iosurface") iosurface = true;
    else if (argument == "--inject-loss-every") injectLossEvery = std::max(0, std::atoi(next().c_str()));
    else if (argument == "--help" || argument == "-h") {
      std::printf("effect_soak [--mode steady|churn|ring|shared|recover] [--frames N] [--sample N]\n"
                  "            [--width W] [--height H] [--engines N] [--external-drive]\n"
                  "            [--recreate-every N] [--recover-every N] [--test-pattern] [--iosurface] [--inject-loss-every N]\n"
                  "            [--null-output] [--repeat] [--flush-each] [--sleep-ms N]\n");
      return 0;
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", argument.c_str());
      return 2;
    }
  }

  if (mode == "shared") {
    auto host = graphics::gpu::Surface::make(static_cast<uint32_t>(width),
      static_cast<uint32_t>(height));
    if (host == nullptr) {
      std::fprintf(stderr, "effect_soak: no GPU device is available in this session\n");
      return 1;
    }
    backend::Device* const device = host->device();
    device->releaseCurrent();
    std::vector<Slot> slots(static_cast<size_t>(engines));
    for (int index = 0; index < engines; ++index) {
      if (!makeSlot(slots[static_cast<size_t>(index)], device, index, externalDrive, width, height,
            iosurface)) {
        std::fprintf(stderr, "effect_soak: shared engine %d could not start\n", index);
        return 1;
      }
    }
    double baseline = 0.0;
    int injectedLosses = 0;
    for (int frame = 1; frame <= frames; ++frame) {
      for (int index = 0; index < engines; ++index) {
        Slot& slot = slots[static_cast<size_t>(index)];
        // Arm one real device-loss injection per engine before its frame. One at a time is deliberate:
        // execute() retries once after recovering, and the retry must not see a second armed failure.
        if (injectLossEvery > 0 && frame % injectLossEvery == 0) {
          backend::test::failNextFrameAcquires(1);
          ++injectedLosses;
        }
        if (!slot.submit(frame) ||
            slot.engine->execute() != coral::EffectResult::Success) {
          std::fprintf(stderr, "effect_soak: shared engine %d failed at frame %d: %s\n", index,
            frame, slots[static_cast<size_t>(index)].engine->diagnostics().c_str());
          return 1;
        }
      }
      if (frame % recreateEvery == 0) {
        const size_t victim = static_cast<size_t>(frame / recreateEvery) % slots.size();
        slots[victim].engine->stop();
        slots[victim] = Slot{};
        if (!makeSlot(slots[victim], device, frame, externalDrive, width, height, iosurface)) {
          std::fprintf(stderr, "effect_soak: shared engine recreation failed at frame %d\n", frame);
          return 1;
        }
      }
      if (frame == sampleEvery) baseline = footprintMiB();
      if (frame % sampleEvery == 0) {
        for (Slot& slot : slots) slot.engine->flushAndWait();
        const double now = footprintMiB();
        std::printf("frame %7d footprint %8.2f MiB delta %+7.2f MiB engines %d%s losses %d\n", frame,
          now, baseline > 0.0 ? now - baseline : 0.0, engines, externalDrive ? " external-drive" : "",
          injectedLosses);
        std::fflush(stdout);
      }
    }
    backend::test::clearDeviceLossInjection();
    for (Slot& slot : slots) slot.engine->stop();
    const double end = footprintMiB();
    std::printf("mode=shared frames=%d engines=%d losses=%d growth %.2f MiB (baseline %.2f)\n", frames,
      engines, injectedLosses, baseline > 0.0 ? end - baseline : 0.0, baseline);
    return 0;
  }

  if (mode == "recover") {
    Slot slot;
    if (!makeSlot(slot, nullptr, 0, false, width, height, false)) {
      std::fprintf(stderr, "effect_soak: the recovering engine could not start\n");
      return 1;
    }
    double baseline = 0.0;
    int recoveries = 0;
    for (int frame = 1; frame <= frames; ++frame) {
      if (frame % recoverEvery == 0) {
        const coral::EffectResult recovered = slot.engine->recover();
        ++recoveries;
        if (recovered != coral::EffectResult::Success) {
          std::fprintf(stderr, "effect_soak: recover failed at frame %d: %s\n", frame,
            slot.engine->diagnostics().c_str());
          return 1;
        }
      }
      if (slot.engine->execute() != coral::EffectResult::Success) {
        std::fprintf(stderr, "effect_soak: execute failed after recovery at frame %d: %s\n", frame,
          slot.engine->diagnostics().c_str());
        return 1;
      }
      if (frame == sampleEvery) baseline = footprintMiB();
      if (frame % sampleEvery == 0) {
        slot.engine->flushAndWait();
        const double now = footprintMiB();
        std::printf("frame %7d footprint %8.2f MiB delta %+7.2f MiB recoveries %d\n", frame, now,
          baseline > 0.0 ? now - baseline : 0.0, recoveries);
        std::fflush(stdout);
      }
    }
    slot.engine->stop();
    const double end = footprintMiB();
    std::printf("mode=recover frames=%d recoveries=%d growth %.2f MiB (baseline %.2f)\n", frames,
      recoveries, baseline > 0.0 ? end - baseline : 0.0, baseline);
    return 0;
  }

  coral::EffectEngineConfig config;
  const char* backendName = std::getenv("EFFECT_SOAK_BACKEND");
  config.backend = backendName != nullptr && std::string(backendName) == "opengl"
    ? coral::EffectBackend::OpenGL : coral::EffectBackend::Metal;
  config.renderWidth = static_cast<uint32_t>(width);
  config.renderHeight = static_cast<uint32_t>(height);
  config.renderMode = coral::EffectRenderMode::Manual;
  config.timeBase = 60;
  config.maxFramesInFlight = 2;
  config.framePoolBudgetBytes = 16u * 1024u * 1024u;
  auto engine = coral::EffectEngine::create(config);
  if (engine == nullptr) {
    std::fprintf(stderr, "effect_soak: the engine could not be created\n");
    return 1;
  }

  std::unique_ptr<Surface> inputSurface(new Surface(createSurface(width, height, 0x40)));
  std::unique_ptr<Surface> outputSurface(new Surface(createSurface(width, height, 0x10)));
  if (inputSurface->ref == nullptr || outputSurface->ref == nullptr) return 1;

  std::shared_ptr<coral::EffectInputNode> input;
  std::shared_ptr<coral::AppleIOSurfaceInputNode> appleInput;
  if (testPattern) {
    input = coral::TestPatternInputNode::create(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
  } else {
    appleInput = coral::AppleIOSurfaceInputNode::create(inputSurface->ref, width, height,
      coral::EffectPixelFormat::BGRA8);
    input = appleInput;
  }
  auto pass = engine->createEffectNode("pass");
  coral::EffectShaderDesc shader;
  shader.name = "effect-soak-pass";
  shader.fragmentSource = "  return texture(uInput0, uv);";
  shader.inputCount = 1;
  if (input == nullptr || pass == nullptr || pass->setShader(shader) != coral::EffectResult::Success) {
    return 1;
  }

  std::shared_ptr<coral::AppleIOSurfaceOutputNode> output;
  std::shared_ptr<coral::NullOutputNode> null;
  if (nullOutput) {
    null = coral::NullOutputNode::create();
  } else if (mode == "ring") {
    std::vector<IOSurfaceRef> slots;
    std::vector<std::unique_ptr<Surface>> owned;
    for (int slot = 0; slot < 3; ++slot) {
      owned.emplace_back(new Surface(createSurface(width, height, static_cast<uint8_t>(0x20 + slot))));
      slots.push_back(owned.back()->ref);
    }
    output = coral::AppleIOSurfaceOutputNode::createRing(std::move(slots), width, height,
      coral::EffectPixelFormat::BGRA8, [](uint32_t, IOSurfaceRef, int64_t) {});
    // Keep the slots alive for the node's reference; it took its own reference above.
  } else {
    output = coral::AppleIOSurfaceOutputNode::create(outputSurface->ref, width, height,
      coral::EffectPixelFormat::BGRA8);
  }
  if (!nullOutput && output == nullptr) return 1;

  if (engine->attach(input) != coral::EffectResult::Success ||
      engine->attach(nullOutput ? std::static_pointer_cast<coral::EffectOutputNode>(null) : output) !=
        coral::EffectResult::Success ||
      engine->connect(input, pass) != coral::EffectResult::Success ||
      engine->connect(pass, nullOutput ? std::static_pointer_cast<coral::EffectOutputNode>(null) : output) !=
        coral::EffectResult::Success ||
      engine->setOutput(nullOutput ? std::static_pointer_cast<coral::EffectOutputNode>(null) : output) !=
        coral::EffectResult::Success) {
    return 1;
  }
  const coral::EffectResult started = engine->start();
  if (started != coral::EffectResult::Success) {
    std::fprintf(stderr, "effect_soak: start failed: %s\n", engine->diagnostics().c_str());
    return 1;
  }

  std::unique_ptr<Surface> churn;
  double baseline = 0.0;
  for (int frame = 1; frame <= frames; ++frame) {
    if (mode == "churn" || (mode == "ring" && frame % 2 == 0)) {
      churn.reset(new Surface(createSurface(width, height, static_cast<uint8_t>(frame))));
      if (churn->ref == nullptr) return 1;
    }
    IOSurfaceRef source = (mode == "churn" || mode == "ring") && churn != nullptr
      ? churn->ref : inputSurface->ref;
    coral::EffectResult submitted = coral::EffectResult::Success;
    if (testPattern || (repeat && frame > 1)) {
      submitted = coral::EffectResult::Success;
    } else {
    submitted = appleInput->submit(source, width, height,
      coral::EffectPixelFormat::BGRA8, coral::RenderTime::fromTicks(frame, 60));
    }
    if (submitted == coral::EffectResult::Busy) {
      engine->flushAndWait();
      submitted = appleInput->submit(source, width, height, coral::EffectPixelFormat::BGRA8,
        coral::RenderTime::fromTicks(frame, 60));
    }
    if (submitted != coral::EffectResult::Success) {
      std::fprintf(stderr, "effect_soak: submit failed at frame %d\n", frame);
      return 1;
    }
    if (engine->execute() != coral::EffectResult::Success) {
      std::fprintf(stderr, "effect_soak: execute failed at frame %d: %s\n", frame,
        engine->diagnostics().c_str());
      return 1;
    }
    if (sleepMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    if (flushEach) engine->flushAndWait();
    if (frame == sampleEvery) {
      engine->flushAndWait();
      baseline = footprintMiB();
    }
    if (frame % sampleEvery == 0) {
      engine->flushAndWait();
      const double now = footprintMiB();
      std::printf("frame %7d footprint %8.2f MiB delta %+7.2f MiB\n", frame, now,
        baseline > 0.0 ? now - baseline : 0.0);
      std::fflush(stdout);
    }
  }
  engine->flushAndWait();
  const double end = footprintMiB();
  std::printf("mode=%s frames=%d growth %.2f MiB (baseline %.2f)\n", mode.c_str(), frames,
    baseline > 0.0 ? end - baseline : 0.0, baseline);
  engine->stop();
  return 0;
}

#else

int main() {
  std::printf("effect_soak: Apple-only (IOSurface nodes)\n");
  return 0;
}

#endif
