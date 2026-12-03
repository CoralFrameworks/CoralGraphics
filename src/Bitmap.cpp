/*
 * Copyright (C) 2026 The Coral Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied. See the License for the specific language governing permissions and limitations under the
 * License.
 */

#include <coral/graphics/Bitmap.h>

#include <algorithm>
#include <cstring>

namespace graphics {

namespace {

/**
 * @return a hash of @p info and every pixel byte of @p pixmap.
 *
 * FNV-1a, four lines and no state beyond the accumulator. The pixels are hashed as bytes rather than
 * through the pixel accessor: the accessor decodes the texel's format and converts it to ARGB for every
 * texel, which costs about ten nanoseconds each and therefore ten milliseconds on a 1024x1024 page. The
 * key only has to distinguish one bitmap from another, and raw bytes do that exactly.
 *
 * Eight bytes per FNV step keeps the arithmetic proportional to the bytes rather than to the texels times
 * a format dispatch. The dimensions and the colour space are folded in first, so two bitmaps of different
 * sizes -- or the same bytes in different spaces -- cannot hash alike just because their pixels coincide.
 */
uint64_t hashPixels(const ImageInfo& info, const Pixmap& pixmap) noexcept {
  constexpr uint64_t kOffsetBasis = 1469598103934665603ULL;
  constexpr uint64_t kPrime = 1099511628211ULL;

  uint64_t hash = kOffsetBasis;
  const auto mix = [&hash](const uint64_t value) {
    hash ^= value;
    hash *= kPrime;
  };
  mix(static_cast<uint64_t>(info.width()));
  mix(static_cast<uint64_t>(info.height()));
  mix(info.colorSpace() != nullptr ? info.colorSpace()->hash() : 0);

  const int width = pixmap.width();
  const int height = pixmap.height();
  if (width <= 0 || height <= 0) return hash;

  const auto* bytes = static_cast<const uint8_t*>(pixmap.pixels());
  const size_t rowBytes = pixmap.rowBytes();
  const size_t pixelBytes = pixmap.info().bytesPerPixel();
  if (bytes == nullptr || rowBytes == 0 || pixelBytes == 0) return hash;

  const size_t usedBytes = static_cast<size_t>(width) * pixelBytes;
  for (int y = 0; y < height; ++y) {
    const uint8_t* row = bytes + static_cast<size_t>(y) * rowBytes;
    size_t offset = 0;
    for (; offset + sizeof(uint64_t) <= usedBytes; offset += sizeof(uint64_t)) {
      uint64_t word = 0;
      std::memcpy(&word, row + offset, sizeof(word));
      mix(word);
    }
    for (; offset < usedBytes; ++offset) {
      mix(row[offset]);
    }
  }
  return hash;
}

} // namespace anonymous

Bitmap Bitmap::allocate(const ImageInfo& info) {
  const size_t byteSize = info.computeByteSize();
  if (byteSize == 0) {
    // The size is zero for every reason a caller could get this wrong -- a negative dimension, an unknown
    // colour type, a total that overflows -- and `computeByteSize` is where that judgement lives. Refusing on
    // its answer means the reasoning is in one place rather than repeated here.
    return {};
  }

  Bitmap bitmap;
  bitmap.mInfo = info;
  bitmap.mData = Data::makeUninitialised(byteSize);
  bitmap.mRowBytes = info.minRowBytes();
  // The allocation is the only place a writable bitmap comes from, so the flag is set here and nowhere else.
  bitmap.mWritable = true;
  bitmap.mContentKey = makeContentKey();
  return bitmap;
}

Bitmap Bitmap::allocate(const int width, const int height) {
  return allocate(ImageInfo(width, height, ColorType::kRGBA_8888, AlphaType::kPremultiplied));
}

Bitmap Bitmap::fromData(const ImageInfo& info, const Data& data, const size_t rowBytes) {
  Bitmap bitmap;

  // The buffer has to cover the geometry, or every later bounds check would agree with a false premise. The
  // stride is checked separately because a stride narrower than a row would make two rows overlap.
  const size_t minimumStride = info.minRowBytes();
  const size_t stride = rowBytes == 0 ? minimumStride : rowBytes;
  if (stride < minimumStride || !info.isValid()) return {};

  const size_t required = stride * static_cast<size_t>(info.height() - 1) + minimumStride;
  if (data.size() < required) return {};

  bitmap.mInfo = info;
  bitmap.mData = data;
  bitmap.mRowBytes = stride;
  // Borrowed bytes are read-only: they may be a decoder's output, a memory mapping or a shared constant, and
  // there is no way to tell from here which. Writing through a view of them would corrupt the source.
  bitmap.mWritable = false;
  bitmap.mContentKey = makeContentKey();
  return bitmap;
}

Bitmap Bitmap::makeDeepCopy() const {
  if (isEmpty()) return {};

  Bitmap copy;
  copy.mInfo = mInfo;
  // A copy of the bytes, not of the `Data`, which is what makes the two independent.
  copy.mData = Data::makeCopy(mData.bytes(), mData.size());
  copy.mRowBytes = mRowBytes;
  copy.mWritable = true;
  // Independent pixels, so independent cache state: sharing it would let a write through one copy
  // invalidate the other's key, and -- worse -- let the other serve a hash of pixels it no longer has.
  copy.mContentKey = makeContentKey();
  return copy;
}

Pixmap Bitmap::makePixmap() const noexcept {
  if (isEmpty()) return {};
  return Pixmap(mInfo, mData);
}

Pixmap Bitmap::lockPixels() noexcept {
  if (isEmpty() || !mWritable) return {};
  // The writable view is the one sanctioned way these bytes change, so it is where the cached content key
  // stops being true. Invalidated here rather than on some later "finished writing" call because there is no
  // such call: the view is a `Pixmap`, which has no lifetime hook.
  invalidateContentKey();
  return Pixmap(mInfo, mData);
}

uint64_t Bitmap::contentHash() const noexcept {
  if (isEmpty()) return 0;
  if (mContentKey == nullptr) {
    // Every constructor sets one. Defensive rather than likely: serving a hash that can never be invalidated
    // would be the silent-stale-picture failure this cache must not introduce.
    return hashPixels(mInfo, makePixmap());
  }

  // Read the generation *before* the hash: a writer that bumps it after this read makes the loaded hash
  // stale-and-tagged-old, which the comparison below rejects. The value is forced non-zero because zero is
  // this cache's "not computed" marker.
  const uint64_t generation = mContentKey->generation.load(std::memory_order_acquire);
  const uint64_t cached = mContentKey->hash.load(std::memory_order_acquire);
  if (cached != 0 && mContentKey->hashGeneration.load(std::memory_order_acquire) == generation) {
    return cached;
  }

  const Pixmap pixmap = makePixmap();
  if (pixmap.isEmpty()) return 0;
  uint64_t value = hashPixels(mInfo, pixmap);
  if (value == 0) value = 1;
  // Hash first, generation second: a reader that sees the new generation and the old hash recomputes, which
  // is slower but still right. The opposite order could serve an old hash under a current generation.
  mContentKey->hash.store(value, std::memory_order_release);
  mContentKey->hashGeneration.store(generation, std::memory_order_release);
  return value;
}

bool Bitmap::erase(const Color& color) noexcept {
  Pixmap pixmap = lockPixels();
  if (pixmap.isEmpty()) return false;

  // Through the pixel accessor rather than by filling bytes, because the byte pattern for a colour depends on
  // the format: an `RGB_565` bitmap's white is not an `RGBA_8888` bitmap's white, and filling with a byte
  // pattern would give one of them the wrong colour while looking like it worked.
  const uint32_t packed = Color::toIntColor(color);
  for (int y = 0; y < pixmap.height(); ++y) {
    for (int x = 0; x < pixmap.width(); ++x) {
      pixmap.setPixelARGB32(x, y, packed);
    }
  }
  return true;
}

} // namespace graphics
