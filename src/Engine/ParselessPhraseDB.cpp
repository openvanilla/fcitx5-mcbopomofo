// Copyright (c) 2022 and onwards The McBopomofo Authors.
//
// Permission is hereby granted, free of charge, to any person
// obtaining a copy of this software and associated documentation
// files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use,
// copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following
// conditions:
//
// The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
// OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
// HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
// WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
// OTHER DEALINGS IN THE SOFTWARE.

#include "ParselessPhraseDB.h"

#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#ifdef ENABLE_EXPERIMENTAL_SIMD_SUPPORT_NEON
#if defined(__ARM_NEON)
#include <arm_neon.h>
#else
#error ARM NEON support required
#endif
#endif

// Only enable SWAR support for 64-bit by default because 32-bit targets need
// two registers per 64-bit word.
#if defined(__aarch64__) || defined(__x86_64__)
#define ENABLE_SWAR_SUPPORT
#endif

#if defined(ENABLE_EXPERIMENTAL_SIMD_SUPPORT_NEON) || \
    defined(ENABLE_SWAR_SUPPORT)
#define ENABLE_SIMD_SUPPORT
#endif

namespace McBopomofo {

namespace {

// The search loops below look at kBlockSize bytes at a time. Each backend
// provides RepeatCharacter, which copies a character into every lane (byte)
// once before a loop, MarkMatchingBytes, which makes the lanes of a block that
// equal the repeated character non-zero, and FirstNonZeroLane and
// LastNonZeroLane, which locate those lanes. When no lane is non-zero,
// FirstNonZeroLane returns kBlockSize and LastNonZeroLane returns -1.
#ifdef ENABLE_EXPERIMENTAL_SIMD_SUPPORT_NEON

constexpr int kBlockSize = 16;

uint8x16_t RepeatCharacter(char character) {
  return vdupq_n_u8(static_cast<uint8_t>(character));
}

uint8x16_t MarkMatchingBytes(const char* block, uint8x16_t characters) {
  return vceqq_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(block)),
                  characters);
}

int FirstNonZeroLane(uint8x16_t value) {
  // value must be a comparison mask whose lanes are either 0x00 or 0xff.
  // Taking the maximum across the reversed masked lane indices locates the
  // first matching lane and avoids a scalar loop.
  alignas(16) static constexpr uint8_t kReverseLaneIndices[16] = {
      16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1,
  };
  const uint8x16_t laneIndices = vld1q_u8(kReverseLaneIndices);
  return 16 - static_cast<int>(vmaxvq_u8(vandq_u8(value, laneIndices)));
}

int LastNonZeroLane(uint8x16_t value) {
  // value must be a comparison mask whose lanes are either 0x00 or 0xff.
  // Taking the maximum across the masked lane indices locates the last matching
  // lane and avoids a scalar loop that compilers may expand into up to 16 umov
  // and cbnz branch pairs.
  alignas(16) static constexpr uint8_t kLaneIndices[16] = {
      1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
  };
  const uint8x16_t laneIndices = vld1q_u8(kLaneIndices);
  return static_cast<int>(vmaxvq_u8(vandq_u8(value, laneIndices))) - 1;
}

#elif defined(ENABLE_SWAR_SUPPORT)

// The scalar paths below use SWAR (SIMD within a register)
// We look at 8 bytes at a time with plain 64-bit arithmetic.
constexpr int kBlockSize = 8;
constexpr bool kIsLittleEndian = std::endian::native == std::endian::little;

// https://graphics.stanford.edu/~seander/bithacks.html
// "Determine if a word has a byte equal to n"
// #define hasvalue(x,n) (haszero((x) ^ (~0UL/255 * (n))))

uint64_t RepeatCharacter(char character) {
  constexpr uint64_t kOnes = 0x0101010101010101;   // ~0UL/255
  return kOnes * static_cast<uint8_t>(character);  // ~0UL/255 * (n)
}

uint64_t MarkMatchingBytes(const char* ptr, uint64_t characters) {
  uint64_t word;
  std::memcpy(&word, ptr, sizeof(word));
  word ^= characters;  // (x) ^ (~0UL/255 * (n))

  // "Determine if a word has a zero byte"
  // We use the "Fewer operations" form "hasZeroByte" instead of "haszero"
  // because "haszero" can also mark a 0x01 byte above a zero byte.

  // unsigned int v; // 32-bit word to check if any 8-bit byte in it is 0
  // bool hasZeroByte = ~((((v & 0x7F7F7F7F) + 0x7F7F7F7F) | v) | 0x7F7F7F7F);
  constexpr uint64_t kLowBits = 0x7f7f7f7f7f7f7f7f;  // Extend to 64-bit
  return ~((((word & kLowBits) + kLowBits) | word) | kLowBits);
}

// The byte that comes first in memory is the least significant one on a
// little-endian machine and the most significant one on a big-endian machine,
// so the two functions below swap the direction in which they count.
int FirstNonZeroLane(uint64_t marks) {
  const int zeroBits =
      kIsLittleEndian ? std::countr_zero(marks) : std::countl_zero(marks);
  return zeroBits / 8;
}

int LastNonZeroLane(uint64_t marks) {
  const int zeroBits =
      kIsLittleEndian ? std::countl_zero(marks) : std::countr_zero(marks);
  return kBlockSize - 1 - (zeroBits / 8);
}

#endif

const char* FindNextCharacter(const char* position, const char* end,
                              char character) {
  const char* cursor = position;

#ifdef ENABLE_SIMD_SUPPORT
  const auto characters = RepeatCharacter(character);
  while (end - cursor >= kBlockSize) {
    const int positionInBlock =
        FirstNonZeroLane(MarkMatchingBytes(cursor, characters));
    if (positionInBlock != kBlockSize) {
      return cursor + positionInBlock;
    }
    cursor += kBlockSize;
  }
#endif

  while (cursor != end && *cursor != character) {
    ++cursor;
  }
  return cursor;
}

const char* FindLineStart(const char* begin, const char* position) {
  const char* cursor = position;

#ifdef ENABLE_SIMD_SUPPORT
  const auto linefeeds = RepeatCharacter('\n');
  while (cursor - begin >= kBlockSize) {
    const char* blockStart = cursor - kBlockSize;
    const int positionInBlock =
        LastNonZeroLane(MarkMatchingBytes(blockStart, linefeeds));
    if (positionInBlock >= 0) {
      return blockStart + positionInBlock + 1;
    }
    cursor = blockStart;
  }
#endif

  while (cursor != begin) {
    --cursor;
    if (*cursor == '\n') {
      return cursor + 1;
    }
  }
  return begin;
}

}  // namespace

bool ParselessPhraseDB::ValidatePragma(const char* buf, size_t length) {
  if (length < SORTED_PRAGMA_HEADER.length()) {
    return false;
  }

  std::string_view header(buf, SORTED_PRAGMA_HEADER.length());
  return header == SORTED_PRAGMA_HEADER;
}

std::unique_ptr<ParselessPhraseDB> ParselessPhraseDB::CreateValidatedDB(
    const char* buf, size_t length) {
  if (buf == nullptr || length == 0) {
    return nullptr;
  }

  if (!ValidatePragma(buf, length)) {
    return nullptr;
  }

  return std::make_unique<ParselessPhraseDB>(buf, length,
                                             /*validate_pragma=*/true);
}

ParselessPhraseDB::ParselessPhraseDB(const char* buf, size_t length,
                                     bool validate_pragma)
    : begin_(buf), end_(buf + length) {
  assert(buf != nullptr);
  assert(length > 0);

  if (validate_pragma) {
    if (ValidatePragma(buf, length)) {
      begin_ += SORTED_PRAGMA_HEADER.length();
    } else {
      // Header invalid; makes the db no-op.
      end_ = begin_;
    }
  }
}

std::vector<std::string_view> ParselessPhraseDB::findRows(
    const std::string_view& key) const {
  std::vector<std::string_view> rows;

  const char* ptr = findFirstMatchingLine(key);
  if (ptr == nullptr) {
    return rows;
  }

  while (ptr + key.length() <= end_ &&
         memcmp(ptr, key.data(), key.length()) == 0) {
    const char* eol = FindNextCharacter(ptr, end_, '\n');

    rows.emplace_back(ptr, eol - ptr);
    if (eol == end_) {
      break;
    }

    ptr = ++eol;
  }

  return rows;
}

// Implements a binary search that returns the pointer to the first matching
// row. In its core it's just a standard binary search, but we use backtracking
// to locate the line start. We also check the previous line to see if the
// current line is actually the first matching line: if the previous line is
// less to the key and the current line starts exactly with the key, then
// the current line is the first matching line.
const char* ParselessPhraseDB::findFirstMatchingLine(
    const std::string_view& key) const {
  if (key.empty()) {
    return begin_;
  }

  const char* top = begin_;
  const char* bottom = end_;

  while (top < bottom) {
    const char* mid = top + ((bottom - top) / 2);
    const char* ptr = FindLineStart(begin_, mid);

    const char* prev = nullptr;
    if (ptr != begin_) {
      prev = ptr - 1;
    }

    // ptr is now in the "current" line we're interested in.
    if (ptr + key.length() > end_) {
      // not enough data to compare at this point, bail.
      break;
    }

    int current_cmp = memcmp(ptr, key.data(), key.length());

    if (current_cmp > 0) {
      bottom = mid - 1;
      continue;
    }

    if (current_cmp < 0) {
      top = mid + 1;
      continue;
    }

    if (!prev) {
      return ptr;
    }

    // Move the prev so that it reaches the previous line.
    prev = FindLineStart(begin_, prev);

    int prev_cmp = memcmp(prev, key.data(), key.length());

    // This is the first occurrence.
    if (prev_cmp < 0 && current_cmp == 0) {
      return ptr;
    }

    // This is not, which means ptr is "larger" than the keyData.
    bottom = mid - 1;
  }

  return nullptr;
}

std::vector<std::string> ParselessPhraseDB::reverseFindRows(
    const std::string_view& value) const {
  std::vector<std::string> rows;

  const char* recordBegin = begin_;

  while (recordBegin < end_) {
    const char* ptr = recordBegin;

    // skip over the key to find the field separator
    ptr = FindNextCharacter(ptr, end_, ' ');
    // skip over the field separator. there should be just one, but loop just in
    // case.
    while (ptr < end_ && *ptr == ' ') {
      ++ptr;
    }

    // now walk to the end of this record
    const char* recordEnd = FindNextCharacter(ptr, end_, '\n');

    if (ptr + value.length() < end_ &&
        memcmp(ptr, value.data(), value.length()) == 0) {
      // prefix match, add entire record to return value
      rows.emplace_back(recordBegin, recordEnd - recordBegin);
    }

    // skip over to the next line start
    recordBegin = recordEnd;
    while (recordBegin < end_ && *recordBegin == '\n') {
      ++recordBegin;
    }
  }

  return rows;
}

}  // namespace McBopomofo
