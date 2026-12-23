#ifndef FLUTTER_PLUGIN_SCREENSHOT_GIF_WRITER_H_
#define FLUTTER_PLUGIN_SCREENSHOT_GIF_WRITER_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace screenshot {

// Streaming GIF89a writer using per-frame adaptive 256-color Median-Cut
// quantization (5-5-5 RGB histogram) with Local Color Tables and thresholded
// Floyd-Steinberg dithering for crisp UI text and smooth gradients.
// No exceptions, constant memory usage per frame, zero external dependencies.
class GifWriter {
 public:
  GifWriter() = default;
  ~GifWriter() { Close(); }

  GifWriter(const GifWriter&) = delete;
  GifWriter& operator=(const GifWriter&) = delete;

  bool Open(const std::wstring& path, uint16_t width, uint16_t height) {
    if (width == 0 || height == 0) return false;
    Close();

    if (_wfopen_s(&file_, path.c_str(), L"wb") != 0 || !file_) {
      file_ = nullptr;
      return false;
    }

    width_ = width;
    height_ = height;

    // GIF89a Header
    WriteBytes("GIF89a", 6);

    // Logical Screen Descriptor (no global color table; each frame writes an
    // adaptive 256-color local color table for high fidelity)
    WriteU16(width_);
    WriteU16(height_);
    WriteU8(0x70);  // Global table flag (0), color res (7 => 8-bit), sort (0), size (0)
    WriteU8(0x00);  // Background color index
    WriteU8(0x00);  // Pixel aspect ratio

    // NETSCAPE2.0 Application Extension for infinite looping
    const uint8_t netscapeExt[] = {
        0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E',
        '2',  '.',  '0',  0x03, 0x01, 0x00, 0x00, 0x00};
    WriteBytes(netscapeExt, sizeof(netscapeExt));

    indices_.resize(static_cast<size_t>(width_) * height_);
    errCurr_.resize(static_cast<size_t>(width_ + 2) * 3, 0);
    errNext_.resize(static_cast<size_t>(width_ + 2) * 3, 0);
    return !ferror(file_);
  }

  // bgraData must be top-down 32bpp BGRA with stride >= width * 4.
  // delayCs is frame delay in centiseconds (1/100 s).
  bool WriteFrame(const uint8_t* bgraData, int stride, uint16_t delayCs) {
    if (!file_ || !bgraData) return false;

    BuildAdaptivePalette(bgraData, stride);
    QuantizeFrameFloydSteinberg(bgraData, stride);

    // Graphic Control Extension
    const uint8_t gce[] = {
        0x21,
        0xF9,
        0x04,
        0x00,  // Disposal: none, no transparency
        static_cast<uint8_t>(delayCs & 0xFF),
        static_cast<uint8_t>((delayCs >> 8) & 0xFF),
        0x00,
        0x00};
    WriteBytes(gce, sizeof(gce));

    // Image Descriptor with 256-color Local Color Table (0x87)
    WriteU8(0x2C);
    WriteU16(0);
    WriteU16(0);
    WriteU16(width_);
    WriteU16(height_);
    WriteU8(0x87);  // Local color table flag (1), size = 2^(7+1) = 256

    // Local Color Table (256 * 3 bytes)
    WriteBytes(palette_, sizeof(palette_));

    // LZW Image Data (minimum code size = 8)
    WriteLzwData();

    return !ferror(file_);
  }

  bool Close() {
    if (!file_) return true;
    WriteU8(0x3B);  // GIF Trailer
    const bool ok = !ferror(file_);
    fclose(file_);
    file_ = nullptr;
    indices_.clear();
    errCurr_.clear();
    errNext_.clear();
    return ok;
  }

 private:
  struct HistBin {
    uint64_t rSum = 0;
    uint64_t gSum = 0;
    uint64_t bSum = 0;
    uint32_t count = 0;
  };

  struct ColorEntry {
    uint16_t bin = 0;
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint32_t count = 0;
  };

  struct ColorBox {
    size_t start = 0;
    size_t end = 0;
    uint64_t totalCount = 0;
    uint8_t rMin = 255, rMax = 0;
    uint8_t gMin = 255, gMax = 0;
    uint8_t bMin = 255, bMax = 0;

    int LargestRange() const {
      const int rr = rMax - rMin;
      const int gr = gMax - gMin;
      const int br = bMax - bMin;
      return (std::max)(rr, (std::max)(gr, br));
    }

    int LongestAxis() const {
      const int rr = rMax - rMin;
      const int gr = gMax - gMin;
      const int br = bMax - bMin;
      if (gr >= rr && gr >= br) return 1;
      if (rr >= gr && rr >= br) return 0;
      return 2;
    }
  };

  static constexpr size_t kHistSize = 32768;  // 32 * 32 * 32 (5-5-5 RGB)

  static uint16_t ToBin555(int r, int g, int b) {
    return static_cast<uint16_t>(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
  }

  static int ClampByte(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return v;
  }

  static void ComputeBoxBounds(const std::vector<ColorEntry>& entries,
                               ColorBox* box) {
    box->rMin = 255;
    box->rMax = 0;
    box->gMin = 255;
    box->gMax = 0;
    box->bMin = 255;
    box->bMax = 0;
    box->totalCount = 0;
    for (size_t i = box->start; i < box->end; ++i) {
      const auto& e = entries[i];
      if (e.r < box->rMin) box->rMin = e.r;
      if (e.r > box->rMax) box->rMax = e.r;
      if (e.g < box->gMin) box->gMin = e.g;
      if (e.g > box->gMax) box->gMax = e.g;
      if (e.b < box->bMin) box->bMin = e.b;
      if (e.b > box->bMax) box->bMax = e.b;
      box->totalCount += e.count;
    }
  }

  void BuildAdaptivePalette(const uint8_t* bgraData, int stride) {
    std::vector<HistBin> hist(kHistSize);

    // Sample pixels into 5-5-5 RGB histogram (stride=1 for normal sizes,
    // stride=2 for very large captures to keep quantization fast).
    const int step = (static_cast<uint32_t>(width_) * height_ > 1500000u) ? 2 : 1;
    for (uint16_t y = 0; y < height_; y = static_cast<uint16_t>(y + step)) {
      const uint8_t* row = bgraData + static_cast<size_t>(y) * stride;
      for (uint16_t x = 0; x < width_; x = static_cast<uint16_t>(x + step)) {
        const uint8_t b = row[x * 4 + 0];
        const uint8_t g = row[x * 4 + 1];
        const uint8_t r = row[x * 4 + 2];
        const uint16_t bin = ToBin555(r, g, b);
        auto& hb = hist[bin];
        hb.rSum += r;
        hb.gSum += g;
        hb.bSum += b;
        ++hb.count;
      }
    }

    std::vector<ColorEntry> entries;
    entries.reserve(2048);
    for (size_t i = 0; i < kHistSize; ++i) {
      if (hist[i].count > 0) {
        ColorEntry e;
        e.bin = static_cast<uint16_t>(i);
        e.r = static_cast<uint8_t>(hist[i].rSum / hist[i].count);
        e.g = static_cast<uint8_t>(hist[i].gSum / hist[i].count);
        e.b = static_cast<uint8_t>(hist[i].bSum / hist[i].count);
        e.count = hist[i].count;
        entries.push_back(e);
      }
    }

    std::memset(palette_, 0, sizeof(palette_));
    std::memset(lut555_, 0xFF, sizeof(lut555_));
    paletteCount_ = 0;

    if (entries.empty()) {
      paletteCount_ = 1;
      return;
    }

    if (entries.size() <= 256) {
      paletteCount_ = static_cast<int>(entries.size());
      for (int i = 0; i < paletteCount_; ++i) {
        palette_[i * 3 + 0] = entries[i].r;
        palette_[i * 3 + 1] = entries[i].g;
        palette_[i * 3 + 2] = entries[i].b;
        lut555_[entries[i].bin] = static_cast<uint8_t>(i);
      }
      return;
    }

    std::vector<ColorBox> boxes;
    boxes.reserve(256);
    ColorBox root;
    root.start = 0;
    root.end = entries.size();
    ComputeBoxBounds(entries, &root);
    boxes.push_back(root);

    while (boxes.size() < 256) {
      // Pick the splittable box with highest priority (range * sqrt(count))
      size_t bestIdx = boxes.size();
      uint64_t bestScore = 0;
      for (size_t i = 0; i < boxes.size(); ++i) {
        if (boxes[i].end - boxes[i].start < 2) continue;
        const int range = boxes[i].LargestRange();
        if (range <= 0) continue;
        const uint64_t score =
            static_cast<uint64_t>(range) * boxes[i].totalCount;
        if (score > bestScore) {
          bestScore = score;
          bestIdx = i;
        }
      }
      if (bestIdx == boxes.size()) break;

      ColorBox box = boxes[bestIdx];
      const int axis = box.LongestAxis();
      std::sort(entries.begin() + static_cast<ptrdiff_t>(box.start),
                entries.begin() + static_cast<ptrdiff_t>(box.end),
                [axis](const ColorEntry& a, const ColorEntry& b) {
                  if (axis == 0) return a.r < b.r;
                  if (axis == 1) return a.g < b.g;
                  return a.b < b.b;
                });

      const uint64_t halfCount = box.totalCount / 2;
      uint64_t acc = 0;
      size_t split = box.start + 1;
      for (size_t i = box.start; i < box.end - 1; ++i) {
        acc += entries[i].count;
        if (acc >= halfCount) {
          split = i + 1;
          break;
        }
      }

      ColorBox left;
      left.start = box.start;
      left.end = split;
      ComputeBoxBounds(entries, &left);

      ColorBox right;
      right.start = split;
      right.end = box.end;
      ComputeBoxBounds(entries, &right);

      boxes[bestIdx] = left;
      boxes.push_back(right);
    }

    paletteCount_ = static_cast<int>(boxes.size());
    for (int i = 0; i < paletteCount_; ++i) {
      uint64_t rSum = 0, gSum = 0, bSum = 0, cnt = 0;
      for (size_t j = boxes[i].start; j < boxes[i].end; ++j) {
        rSum += static_cast<uint64_t>(entries[j].r) * entries[j].count;
        gSum += static_cast<uint64_t>(entries[j].g) * entries[j].count;
        bSum += static_cast<uint64_t>(entries[j].b) * entries[j].count;
        cnt += entries[j].count;
      }
      if (cnt > 0) {
        palette_[i * 3 + 0] = static_cast<uint8_t>(rSum / cnt);
        palette_[i * 3 + 1] = static_cast<uint8_t>(gSum / cnt);
        palette_[i * 3 + 2] = static_cast<uint8_t>(bSum / cnt);
      }
    }
  }

  uint8_t FindNearestColor(int r, int g, int b) {
    const uint16_t bin = ToBin555(r, g, b);
    const uint8_t cached = lut555_[bin];
    if (cached != 0xFF) {
      return cached;
    }

    int bestIdx = 0;
    int bestDist = 0x7FFFFFFF;
    for (int i = 0; i < paletteCount_; ++i) {
      const int dr = r - palette_[i * 3 + 0];
      const int dg = g - palette_[i * 3 + 1];
      const int db = b - palette_[i * 3 + 2];
      // Perceptual weighting (green > red > blue)
      const int dist = dr * dr * 2 + dg * dg * 4 + db * db;
      if (dist < bestDist) {
        bestDist = dist;
        bestIdx = i;
        if (dist == 0) break;
      }
    }
    lut555_[bin] = static_cast<uint8_t>(bestIdx);
    return static_cast<uint8_t>(bestIdx);
  }

  void QuantizeFrameFloydSteinberg(const uint8_t* bgraData, int stride) {
    std::fill(errCurr_.begin(), errCurr_.end(), 0);
    std::fill(errNext_.begin(), errNext_.end(), 0);

    for (uint16_t y = 0; y < height_; ++y) {
      const uint8_t* row = bgraData + static_cast<size_t>(y) * stride;
      uint8_t* dst = indices_.data() + static_cast<size_t>(y) * width_;

      for (uint16_t x = 0; x < width_; ++x) {
        const size_t eIdx = static_cast<size_t>(x + 1) * 3;
        const int b = ClampByte(static_cast<int>(row[x * 4 + 0]) + (errCurr_[eIdx + 2] >> 4));
        const int g = ClampByte(static_cast<int>(row[x * 4 + 1]) + (errCurr_[eIdx + 1] >> 4));
        const int r = ClampByte(static_cast<int>(row[x * 4 + 2]) + (errCurr_[eIdx + 0] >> 4));

        const uint8_t idx = FindNearestColor(r, g, b);
        dst[x] = idx;

        int er = r - static_cast<int>(palette_[idx * 3 + 0]);
        int eg = g - static_cast<int>(palette_[idx * 3 + 1]);
        int eb = b - static_cast<int>(palette_[idx * 3 + 2]);

        // Clamp error diffusion so flat UI areas stay crisp without ringing.
        const int maxErr = 32;
        if (er > maxErr) er = maxErr;
        if (er < -maxErr) er = -maxErr;
        if (eg > maxErr) eg = maxErr;
        if (eg < -maxErr) eg = -maxErr;
        if (eb > maxErr) eb = maxErr;
        if (eb < -maxErr) eb = -maxErr;

        // Skip tiny errors to keep solid UI backgrounds completely clean.
        if ((er >= -3 && er <= 3) && (eg >= -3 && eg <= 3) &&
            (eb >= -3 && eb <= 3)) {
          continue;
        }

        // Standard Floyd-Steinberg weights (7/16, 3/16, 5/16, 1/16)
        errCurr_[eIdx + 3 + 0] += er * 7;
        errCurr_[eIdx + 3 + 1] += eg * 7;
        errCurr_[eIdx + 3 + 2] += eb * 7;

        errNext_[eIdx - 3 + 0] += er * 3;
        errNext_[eIdx - 3 + 1] += eg * 3;
        errNext_[eIdx - 3 + 2] += eb * 3;

        errNext_[eIdx + 0] += er * 5;
        errNext_[eIdx + 1] += eg * 5;
        errNext_[eIdx + 2] += eb * 5;

        errNext_[eIdx + 3 + 0] += er;
        errNext_[eIdx + 3 + 1] += eg;
        errNext_[eIdx + 3 + 2] += eb;
      }

      errCurr_.swap(errNext_);
      std::fill(errNext_.begin(), errNext_.end(), 0);
    }
  }

  void WriteLzwData() {
    constexpr int kMinCodeSize = 8;
    constexpr int kClearCode = 256;
    constexpr int kEoiCode = 257;
    constexpr int kMaxTableSize = 4096;
    constexpr int kHashSize = 8192;

    WriteU8(static_cast<uint8_t>(kMinCodeSize));

    std::vector<uint32_t> hashKeys(kHashSize, 0xFFFFFFFFu);
    std::vector<uint16_t> hashVals(kHashSize, 0);

    uint8_t subBlock[255];
    int subBlockLen = 0;
    uint32_t bitBuffer = 0;
    int bitCount = 0;

    auto flushSubBlock = [&]() {
      if (subBlockLen > 0) {
        WriteU8(static_cast<uint8_t>(subBlockLen));
        WriteBytes(subBlock, static_cast<size_t>(subBlockLen));
        subBlockLen = 0;
      }
    };

    auto emitCode = [&](int code, int codeSize) {
      bitBuffer |= static_cast<uint32_t>(code) << bitCount;
      bitCount += codeSize;
      while (bitCount >= 8) {
        subBlock[subBlockLen++] = static_cast<uint8_t>(bitBuffer & 0xFF);
        bitBuffer >>= 8;
        bitCount -= 8;
        if (subBlockLen == 255) {
          flushSubBlock();
        }
      }
    };

    auto resetTable = [&](int& nextCode, int& codeSize) {
      std::fill(hashKeys.begin(), hashKeys.end(), 0xFFFFFFFFu);
      nextCode = kEoiCode + 1;
      codeSize = kMinCodeSize + 1;
    };

    int nextCode = 0;
    int codeSize = 0;
    resetTable(nextCode, codeSize);
    emitCode(kClearCode, codeSize);

    if (!indices_.empty()) {
      int prefix = indices_[0];
      for (size_t i = 1; i < indices_.size(); ++i) {
        const uint8_t suffix = indices_[i];
        const uint32_t key =
            (static_cast<uint32_t>(prefix) << 8) | static_cast<uint32_t>(suffix);
        uint32_t slot = ((key * 2654435761u) >> 19) & (kHashSize - 1);
        bool found = false;
        while (hashKeys[slot] != 0xFFFFFFFFu) {
          if (hashKeys[slot] == key) {
            prefix = hashVals[slot];
            found = true;
            break;
          }
          slot = (slot + 1) & (kHashSize - 1);
        }

        if (!found) {
          emitCode(prefix, codeSize);
          if (nextCode < kMaxTableSize) {
            hashKeys[slot] = key;
            hashVals[slot] = static_cast<uint16_t>(nextCode);
            ++nextCode;
            if (nextCode > (1 << codeSize) && codeSize < 12) {
              ++codeSize;
            }
          } else {
            emitCode(kClearCode, codeSize);
            resetTable(nextCode, codeSize);
          }
          prefix = suffix;
        }
      }
      emitCode(prefix, codeSize);
    }

    emitCode(kEoiCode, codeSize);
    if (bitCount > 0) {
      subBlock[subBlockLen++] = static_cast<uint8_t>(bitBuffer & 0xFF);
    }
    flushSubBlock();
    WriteU8(0x00);  // Block terminator
  }

  void WriteU8(uint8_t v) { fwrite(&v, 1, 1, file_); }
  void WriteU16(uint16_t v) {
    uint8_t b[2] = {static_cast<uint8_t>(v & 0xFF),
                    static_cast<uint8_t>((v >> 8) & 0xFF)};
    fwrite(b, 1, 2, file_);
  }
  void WriteBytes(const void* data, size_t len) { fwrite(data, 1, len, file_); }

  FILE* file_ = nullptr;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  int paletteCount_ = 0;
  uint8_t palette_[256 * 3] = {};
  uint8_t lut555_[kHistSize] = {};
  std::vector<uint8_t> indices_;
  std::vector<int> errCurr_;
  std::vector<int> errNext_;
};

}  // namespace screenshot

#endif  // FLUTTER_PLUGIN_SCREENSHOT_GIF_WRITER_H_
