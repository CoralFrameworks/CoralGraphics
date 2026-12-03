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
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied. See the License for the specific language governing
 * permissions and limitations under the License.
 */

/**
 * @file test_Bitmap.cpp
 *
 * The cached content key.
 *
 * Two properties matter and they pull in opposite directions: the key must be *stable* for unchanged
 * pixels, because that is what lets the renderer reuse a placement across frames, and it must *change* the
 * moment the pixels do, because serving a stale key is a wrong picture with no error. The tests here pin
 * both, and the second one is why every write path is exercised rather than only the obvious one.
 */

#include <coral/graphics/Bitmap.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace graphics;

namespace {

Bitmap makeBitmap(const int width, const int height) {
  Bitmap bitmap = Bitmap::allocate(width, height);
  Pixmap pixels = bitmap.lockPixels();
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      pixels.setPixelARGB32(x, y, static_cast<uint32_t>(0xff000000u | (y * 16u + x)));
    }
  }
  return bitmap;
}

} // namespace anonymous

TEST(BitmapTest, ContentKeyIsEqualForEqualPixelsAndDiffersOtherwise) {
  const Bitmap first = makeBitmap(4, 3);
  const Bitmap second = makeBitmap(4, 3);
  // Copies share the pixels and the cache state, so this also covers the copy constructor.
  const Bitmap copy = first;

  EXPECT_NE(first.contentHash(), 0u) << "a non-empty bitmap has a key";
  EXPECT_EQ(first.contentHash(), second.contentHash()) << "same pixels, same key";
  EXPECT_EQ(first.contentHash(), copy.contentHash());

  // A single changed pixel has to change the key: a mask that differs in one region is a different mask.
  Bitmap changed = makeBitmap(4, 3);
  {
    Pixmap pixels = changed.lockPixels();
    pixels.setPixelARGB32(2, 1, 0xff00ff00u);
  }
  EXPECT_NE(first.contentHash(), changed.contentHash());

  // Geometry is part of the key even when the bytes that are present coincide.
  const Bitmap otherSize = makeBitmap(3, 4);
  EXPECT_NE(first.contentHash(), otherSize.contentHash());
}

TEST(BitmapTest, ContentKeyIsCachedRatherThanRecomputed) {
  Bitmap bitmap = makeBitmap(8, 8);
  const uint64_t key = bitmap.contentHash();
  ASSERT_NE(key, 0u);

  // Write the raw bytes behind `Data` without going through the writable view. Nothing sanctioned can do
  // this, so the bytes change while the key must *not*: if it did, the cache would be re-hashing on every
  // call and the whole point of caching would be lost. The const cast is the test's way of proving the
  // value came from a cache rather than from the pixels it can see now.
  auto* raw = const_cast<uint8_t*>(bitmap.data().bytes());
  ASSERT_NE(raw, nullptr);
  raw[0] ^= 0xffu;

  EXPECT_EQ(bitmap.contentHash(), key) << "an unsanctioned write must not be visible through the cache, "
                                          "which is what proves the second read did not re-hash";
}

TEST(BitmapTest, AWriteThroughTheWritableViewInvalidatesTheKey) {
  Bitmap bitmap = makeBitmap(8, 8);
  const uint64_t before = bitmap.contentHash();

  {
    Pixmap pixels = bitmap.lockPixels();
    ASSERT_TRUE(pixels.isValid());
    pixels.setPixelARGB32(0, 0, 0xff123456u);
  }

  EXPECT_NE(bitmap.contentHash(), before) << "the pixels changed, so the key has to";
}

TEST(BitmapTest, AWriteThroughOneCopyInvalidatesEveryCopy) {
  Bitmap writer = makeBitmap(8, 8);
  Bitmap reader = writer;   // shares the pixels and the cache state
  const uint64_t before = reader.contentHash();
  ASSERT_EQ(reader.contentHash(), writer.contentHash());

  {
    Pixmap pixels = writer.lockPixels();
    ASSERT_TRUE(pixels.isValid());
    pixels.setPixelARGB32(7, 7, 0xffabcdefu);
  }

  // The reader never called `lockPixels`; its key still has to notice, or a glyph page that grew through
  // the atlas's own handle would keep serving the hash of its previous contents.
  EXPECT_NE(reader.contentHash(), before);
  EXPECT_EQ(reader.contentHash(), writer.contentHash());
}

TEST(BitmapTest, EraseInvalidatesTheKey) {
  Bitmap bitmap = makeBitmap(8, 8);
  const uint64_t before = bitmap.contentHash();
  ASSERT_TRUE(bitmap.erase(Color::White()));
  EXPECT_NE(bitmap.contentHash(), before);
}

TEST(BitmapTest, AnIndependentCopyHasItsOwnKeyWithTheSameValue) {
  const Bitmap original = makeBitmap(6, 6);
  Bitmap copy = original.makeDeepCopy();
  ASSERT_EQ(copy.contentHash(), original.contentHash()) << "a copy is the same picture";

  {
    Pixmap pixels = copy.lockPixels();
    ASSERT_TRUE(pixels.isValid());
    pixels.setPixelARGB32(0, 0, 0xff0f0f0fu);
  }

  EXPECT_NE(copy.contentHash(), original.contentHash()) << "the copy's pixels changed, not the original's";
}

TEST(BitmapTest, AnEmptyBitmapHasNoKey) {
  const Bitmap empty;
  EXPECT_EQ(empty.contentHash(), 0u);
  EXPECT_EQ(Bitmap::allocate(0, 4).contentHash(), 0u);
}

TEST(BitmapTest, ABorrowedBitmapIsKeyedOnTheBytesItWraps) {
  std::vector<uint8_t> bytes(4 * 4 * 4, 0x7fu);
  const ImageInfo info(4, 4, ColorType::kRGBA_8888, AlphaType::kPremultiplied);
  const Bitmap borrowed = Bitmap::fromData(info, Data::makeCopy(bytes), info.minRowBytes());
  ASSERT_FALSE(borrowed.isEmpty());
  EXPECT_NE(borrowed.contentHash(), 0u);

  // Two independent wrappers of the same bytes agree, which is what makes the key a content key rather
  // than an identity one.
  const Bitmap again = Bitmap::fromData(info, Data::makeCopy(bytes), info.minRowBytes());
  EXPECT_EQ(borrowed.contentHash(), again.contentHash());
}
