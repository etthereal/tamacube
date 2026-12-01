#pragma once

// A small PNG writer for the screenshots (shake.cpp): RGB, 8 bits, written a row at a time so the saving can be spread over many
// passes of a game loop. Each row is filtered (Up when it repeats the row above, which the 3x-scaled pictures do two rows in three;
// Sub otherwise, which turns a run of one colour into zeros) and packed with deflate's fixed codes, runs of one byte as matches at
// distance 1. Pixel art comes out around 50 times smaller than a BMP (442 KB -> ~10 KB). No tables, no dictionary, a few KB of memory.
//
// Use: pngHeader() for the file's first bytes, pngBegin(), pngAddRow() for each row, pngFinish(); after any of them the bytes in
// out[0..outLen) are ready to go into an IDAT chunk (pngChunk), and outLen is set back to 0 by the caller. Also built on the PC
// (scratchpad test) to check files against a decoder.

#include <stdint.h>
#include <string.h>

struct PngWriter {
  int width = 0, rowBytes = 0;
  uint8_t *previous = nullptr;  // the last row as given (RGB), for the Up filter
  bool havePrevious = false;
  int lastByte = -1;  // the byte just before the next one in the filtered stream (a run continues it)
  uint32_t adlerA = 1, adlerB = 0;
  uint32_t bits = 0;
  int bitCount = 0;
  uint8_t *out = nullptr;
  size_t outLen = 0, outCap = 0;
};

// zlib's crc32(crc, data, n): the board's esp_rom_crc32_le, the PC's zlib
typedef uint32_t (*PngCrc32)(uint32_t crc, const uint8_t *data, size_t n);
// 8 signature bytes + the IHDR chunk: 33 bytes into dst.
size_t pngHeader(uint8_t *dst, int width, int height, PngCrc32 crc32);
// `previousRow` (width * 3 bytes) and `out` (outCap bytes, at least 2 KB more than a row can make) are the caller's.
void pngBegin(PngWriter *p, int width, uint8_t *previousRow, uint8_t *out, size_t outCap);
void pngAddRow(PngWriter *p, const uint8_t *rgb);
void pngFinish(PngWriter *p);
// A chunk's 8 leading bytes (length, type) and its CRC, for data written in between
void pngChunkHead(uint8_t dst[8], const char type[4], size_t n);
uint32_t pngChunkCrc(const char type[4], const uint8_t *data, size_t n, PngCrc32 crc32);
// The IEND chunk (12 bytes)
extern const uint8_t PNG_IEND[12];

// ---- the code ---------------------------------------------------------------------------------------------------------------------
#ifdef PNG_WRITER_IMPLEMENTATION

static void pngPut32(uint8_t *d, uint32_t v) {
  d[0] = (uint8_t)(v >> 24);
  d[1] = (uint8_t)(v >> 16);
  d[2] = (uint8_t)(v >> 8);
  d[3] = (uint8_t)v;
}

const uint8_t PNG_IEND[12] = {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};

void pngChunkHead(uint8_t dst[8], const char type[4], size_t n) {
  pngPut32(dst, (uint32_t)n);
  memcpy(dst + 4, type, 4);
}

uint32_t pngChunkCrc(const char type[4], const uint8_t *data, size_t n, PngCrc32 crc32) {
  return crc32(crc32(0, (const uint8_t *)type, 4), data, n);
}

size_t pngHeader(uint8_t *dst, int width, int height, PngCrc32 crc32) {
  static const uint8_t SIGNATURE[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  memcpy(dst, SIGNATURE, 8);
  uint8_t *ihdr = dst + 8;
  pngPut32(ihdr, 13);
  memcpy(ihdr + 4, "IHDR", 4);
  pngPut32(ihdr + 8, (uint32_t)width);
  pngPut32(ihdr + 12, (uint32_t)height);
  ihdr[16] = 8;  // bits per channel
  ihdr[17] = 2;  // RGB
  ihdr[18] = ihdr[19] = ihdr[20] = 0;  // deflate, adaptive filters, not interlaced
  pngPut32(ihdr + 21, pngChunkCrc("IHDR", ihdr + 8, 13, crc32));
  return 8 + 25;
}

static void pngBits(PngWriter *p, uint32_t value, int count) {  // deflate's bit order: the first bit is the lowest
  p->bits |= value << p->bitCount;
  p->bitCount += count;
  while (p->bitCount >= 8) {
    p->out[p->outLen++] = (uint8_t)p->bits;
    p->bits >>= 8;
    p->bitCount -= 8;
  }
}

static void pngCode(PngWriter *p, uint32_t code, int length) {  // a Huffman code goes in highest bit first
  uint32_t reversed = 0;
  for (int i = 0; i < length; i++)
    reversed |= ((code >> i) & 1) << (length - 1 - i);
  pngBits(p, reversed, length);
}

static void pngLiteral(PngWriter *p, int v) {
  if (v < 144)
    pngCode(p, 0x30 + v, 8);
  else
    pngCode(p, 0x190 + (v - 144), 9);
}

static void pngSymbol(PngWriter *p, int s) {  // 256..287
  if (s < 280)
    pngCode(p, s - 256, 7);
  else
    pngCode(p, 0xC0 + (s - 280), 8);
}

static void pngRun(PngWriter *p, int length) {  // a match of 3..258 bytes at distance 1
  static const uint16_t BASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const uint8_t EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
  int i = 28;
  while (BASE[i] > length)
    i--;
  pngSymbol(p, 257 + i);
  if (EXTRA[i])
    pngBits(p, (uint32_t)(length - BASE[i]), EXTRA[i]);
  pngCode(p, 0, 5);  // distance code 0: distance 1
}

// The filtered bytes of a row (filter type first) into the deflate stream, runs as matches.
static void pngPack(PngWriter *p, const uint8_t *data, int n) {
  for (int i = 0; i < n; i++)
    p->adlerA = (p->adlerA + data[i]) % 65521, p->adlerB = (p->adlerB + p->adlerA) % 65521;
  int i = 0;
  while (i < n) {
    int run = 0;
    if (p->lastByte >= 0)
      while (i + run < n && run < 258 && data[i + run] == (uint8_t)p->lastByte)
        run++;
    if (run >= 3) {
      pngRun(p, run);
      i += run;
    } else {
      pngLiteral(p, data[i]);
      p->lastByte = data[i];
      i++;
    }
  }
}

void pngBegin(PngWriter *p, int width, uint8_t *previousRow, uint8_t *out, size_t outCap) {
  *p = PngWriter();
  p->width = width;
  p->rowBytes = width * 3;
  p->previous = previousRow;
  p->out = out;
  p->outCap = outCap;
  p->out[p->outLen++] = 0x78;  // zlib: deflate, 32 KB window
  p->out[p->outLen++] = 0x01;  // no dictionary, fastest (the check bits make 0x7801 a multiple of 31)
  pngBits(p, 1, 1);            // the last (only) block
  pngBits(p, 1, 2);            // fixed codes
}

void pngAddRow(PngWriter *p, const uint8_t *rgb) {
  static uint8_t filtered[1 + 3 * 512];  // (static: off the loop task's stack)
  const int n = p->rowBytes;
  if (p->havePrevious && !memcmp(rgb, p->previous, (size_t)n)) {
    filtered[0] = 2;  // Up: the same row again, all zeros
    memset(filtered + 1, 0, (size_t)n);
  } else {
    filtered[0] = 1;  // Sub: each byte less the one a pixel to its left
    for (int x = 0; x < n; x++)
      filtered[1 + x] = (uint8_t)(rgb[x] - (x >= 3 ? rgb[x - 3] : 0));
  }
  memcpy(p->previous, rgb, (size_t)n);
  p->havePrevious = true;
  pngPack(p, filtered, 1 + n);
}

void pngFinish(PngWriter *p) {
  pngSymbol(p, 256);  // end of the block
  if (p->bitCount)
    pngBits(p, 0, 8 - p->bitCount);
  const uint32_t adler = p->adlerB << 16 | p->adlerA;
  pngPut32(p->out + p->outLen, adler);
  p->outLen += 4;
}

#endif
