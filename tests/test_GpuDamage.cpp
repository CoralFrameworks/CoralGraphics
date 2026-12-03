// Copyright (c) Coral. All rights reserved.
//
// A damage update is normally recorded from the full page, so every pixel has a draw behind it. A window that only
// redraws the video rectangle records a partial list instead; the pixels outside the damage have no command in that
// frame and must come from the previous submit. This isolates that difference from the UI and the video pipeline.

#include <coral/graphics/Bitmap.h>
#include <coral/graphics/Canvas.h>
#include <coral/graphics/Paint.h>
#include <coral/graphics/Pixmap.h>
#include <coral/gpu/Surface.h>

#include <gtest/gtest.h>

TEST(GpuSurface, DamageUpdateFromAPartialRecordingKeepsTheOtherPixels) {
  auto surface = graphics::gpu::Surface::make(64, 64);
  if (surface == nullptr) {
    GTEST_SKIP() << "no GPU device could be brought up in this environment";
  }

  {
    graphics::Canvas* canvas = surface->beginFrame();
    ASSERT_NE(canvas, nullptr);
    canvas->clear(graphics::Color::MakeRGBA8(0, 0, 255, 255));
    ASSERT_TRUE(surface->submit());
  }

  {
    graphics::Canvas* canvas = surface->beginFrame();
    ASSERT_NE(canvas, nullptr);
    graphics::Paint paint;
    paint.color = graphics::Color::Red();
    paint.style = graphics::Paint::Style::kFill;
    canvas->drawRect(graphics::Rect::MakeWH(16.0f, 16.0f), paint);
    ASSERT_TRUE(surface->submitDamage(graphics::Rect::MakeWH(16.0f, 16.0f)));
  }

  const graphics::Bitmap bitmap = surface->snapshot();
  ASSERT_FALSE(bitmap.isEmpty());
  const graphics::Pixmap pixels = bitmap.makePixmap();
  EXPECT_EQ(pixels.getPixelARGB32(8, 8) & 0x00FFFFFFu, 0x00FF0000u) << "the damage is red";
  EXPECT_EQ(pixels.getPixelARGB32(40, 40) & 0x00FFFFFFu, 0x000000FFu)
    << "pixels outside the damage keep the previous submit";
}

TEST(GpuSurface, ADamageUpdateKeepsAnOffscreenLayerWhoseLocalBoxMissesTheDamage) {
  // A layer target is layer-sized and layer-local, while the damage rectangle is expressed in the pixels
  // of the caller's target. Intersecting the two emptied the scissor for a layer whose local box did not
  // reach the damage's origin, so a partial frame dropped the whole layer: a rounded strip near the top
  // of a full-screen window disappeared until a full repaint. The layer's window position is inside the
  // damage; only its local box is not.
  auto surface = graphics::gpu::Surface::make(128, 64);
  if (surface == nullptr) {
    GTEST_SKIP() << "no GPU device could be brought up in this environment";
  }

  {
    graphics::Canvas* canvas = surface->beginFrame();
    ASSERT_NE(canvas, nullptr);
    canvas->clear(graphics::Color::MakeRGBA8(0, 0, 255, 255));
    ASSERT_TRUE(surface->submit());
  }

  {
    graphics::Canvas* canvas = surface->beginFrame();
    ASSERT_NE(canvas, nullptr);
    // A composited group: it renders into a bounded offscreen target before it is composited.
    canvas->saveLayerAlpha(graphics::Rect::MakeXYWH(20.0f, 20.0f, 80.0f, 8.0f), 255);
    graphics::Paint red;
    red.color = graphics::Color::Red();
    red.style = graphics::Paint::Style::kFill;
    // A hard-edged fill records as a plain rectangle; an antialiased one becomes a coverage field, which
    // keeps the layer full-target and would hide the sizing path this test needs.
    red.antiAlias = false;
    canvas->drawRect(graphics::Rect::MakeXYWH(20.0f, 20.0f, 80.0f, 8.0f), red);
    canvas->restore();
    ASSERT_TRUE(surface->submitDamage(graphics::Rect::MakeLTRB(16.0f, 16.0f, 120.0f, 48.0f)));
  }

  const graphics::Bitmap bitmap = surface->snapshot();
  ASSERT_FALSE(bitmap.isEmpty());
  const graphics::Pixmap pixels = bitmap.makePixmap();
  EXPECT_EQ(pixels.getPixelARGB32(30, 24) & 0x00FFFFFFu, 0x00FF0000u)
    << "the offscreen group was dropped by the damage scissor";
  EXPECT_EQ(pixels.getPixelARGB32(4, 4) & 0x00FFFFFFu, 0x000000FFu)
    << "pixels outside the damage keep the previous submit";
}
