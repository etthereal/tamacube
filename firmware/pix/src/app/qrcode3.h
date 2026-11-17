// The download codes of the Pix, made on the board (tools/pix/README.md "Download codes"; tools/pix/qr_catalog.py is the reference these
// are checked against: tools/pix/t_qrcode3.py). A code is a QR code of version 3 (29 x 29 modules), error correction level L, one byte
// segment of 53 bytes: "MRB" in clear, then "TMG", 7 (an item), the item's number, its group and 44 zeros, XORed with a 32-character
// key (the first 32 hex digits of SHA-256("MRB" + a string in the toy's ROM): the same for every code). Drawn with mask 0, which the
// toy's reader reads for all of them (the catalogue's own mask 2 fails for one item).
// No Arduino in here: the PC test compiles this file as it is.
#pragma once
#include <stdint.h>
#include <string.h>

namespace qr3 {

constexpr int SIZE = 29, DATA_BYTES = 55, EC_BYTES = 15, PAYLOAD_BYTES = 53;

inline void downloadPayload(int group, int number, uint8_t out[PAYLOAD_BYTES]) {
  static const char KEY[] = "22e4b5218f9e98f1d6938913f4af25ba";
  uint8_t plain[PAYLOAD_BYTES - 3] = {'T', 'M', 'G', 7, (uint8_t)number, (uint8_t)group};
  out[0] = 'M', out[1] = 'R', out[2] = 'B';
  for (int i = 0; i < PAYLOAD_BYTES - 3; i++)
    out[3 + i] = (uint8_t)(plain[i] ^ KEY[i % 32]);
}

inline uint8_t gfMul(uint8_t x, uint8_t y) {  // GF(2^8) with x^8 + x^4 + x^3 + x^2 + 1
  int z = 0;
  for (int i = 7; i >= 0; i--) {
    z = (z << 1) ^ ((z >> 7) * 0x11D);
    z ^= ((y >> i) & 1) * x;
  }
  return (uint8_t)z;
}

// The modules of the code for `n` bytes (at most 53), 1 = dark: m[row][column].
inline void encode(const uint8_t *data, int n, uint8_t m[SIZE][SIZE]) {
  // the codewords: mode 0100, the count, the bytes, the terminator, padding; then the error correction
  uint8_t cw[DATA_BYTES + EC_BYTES];
  memset(cw, 0, sizeof cw);
  int bit = 0;
  auto put = [&](unsigned value, int bits) {
    for (int i = bits - 1; i >= 0; i--, bit++)
      if (bit < DATA_BYTES * 8)
        cw[bit >> 3] |= (uint8_t)(((value >> i) & 1) << (7 - (bit & 7)));
  };
  put(4, 4);
  put((unsigned)n, 8);
  for (int i = 0; i < n; i++)
    put(data[i], 8);
  put(0, 4);
  bit = (bit + 7) & ~7;
  for (int pad = 0xEC; bit < DATA_BYTES * 8; pad ^= 0xEC ^ 0x11)
    put((unsigned)pad, 8);
  uint8_t divisor[EC_BYTES];  // the generator polynomial's coefficients, highest power first (less the leading 1)
  memset(divisor, 0, sizeof divisor);
  divisor[EC_BYTES - 1] = 1;
  uint8_t root = 1;
  for (int i = 0; i < EC_BYTES; i++) {
    for (int j = 0; j < EC_BYTES; j++) {
      divisor[j] = gfMul(divisor[j], root);
      if (j + 1 < EC_BYTES)
        divisor[j] ^= divisor[j + 1];
    }
    root = gfMul(root, 2);
  }
  uint8_t *ec = cw + DATA_BYTES;
  for (int i = 0; i < DATA_BYTES; i++) {
    const uint8_t factor = (uint8_t)(cw[i] ^ ec[0]);
    memmove(ec, ec + 1, EC_BYTES - 1);
    ec[EC_BYTES - 1] = 0;
    for (int j = 0; j < EC_BYTES; j++)
      ec[j] ^= gfMul(divisor[j], factor);
  }

  // the function patterns
  static uint8_t fn[SIZE][SIZE];
  memset(fn, 0, sizeof fn);
  memset(m, 0, SIZE * SIZE);
  auto set = [&](int x, int y, bool dark) {
    if (x >= 0 && x < SIZE && y >= 0 && y < SIZE) {
      m[y][x] = dark;
      fn[y][x] = 1;
    }
  };
  for (int i = 0; i < SIZE; i++) {  // timing
    set(6, i, i % 2 == 0);
    set(i, 6, i % 2 == 0);
  }
  static const int FINDERS[3][2] = {{3, 3}, {SIZE - 4, 3}, {3, SIZE - 4}};
  for (const auto &f : FINDERS) {
    for (int dy = -4; dy <= 4; dy++) {
      for (int dx = -4; dx <= 4; dx++) {
        const int dist = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
        set(f[0] + dx, f[1] + dy, dist != 2 && dist != 4);
      }
    }
  }
  for (int dy = -2; dy <= 2; dy++) {  // the one alignment pattern of version 3, centred on (22, 22)
    for (int dx = -2; dx <= 2; dx++) {
      const int dist = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
      set(22 + dx, 22 + dy, dist != 1);
    }
  }
  constexpr unsigned FORMAT = 0x77C4;  // level L, mask 0, with its check bits and the fixed XOR
  auto fbit = [&](int i) { return ((FORMAT >> i) & 1) != 0; };
  for (int i = 0; i <= 5; i++)
    set(8, i, fbit(i));
  set(8, 7, fbit(6));
  set(8, 8, fbit(7));
  set(7, 8, fbit(8));
  for (int i = 9; i < 15; i++)
    set(14 - i, 8, fbit(i));
  for (int i = 0; i < 8; i++)
    set(SIZE - 1 - i, 8, fbit(i));
  for (int i = 8; i < 15; i++)
    set(8, SIZE - 15 + i, fbit(i));
  set(8, SIZE - 8, true);

  // the codewords, in the zigzag from the bottom right; then mask 0 over them
  int at = 0;
  for (int right = SIZE - 1; right >= 1; right -= 2) {
    if (right == 6)
      right = 5;
    for (int vert = 0; vert < SIZE; vert++) {
      for (int j = 0; j < 2; j++) {
        const int x = right - j;
        const bool upward = ((right + 1) & 2) == 0;
        const int y = upward ? SIZE - 1 - vert : vert;
        if (!fn[y][x] && at < (DATA_BYTES + EC_BYTES) * 8) {
          m[y][x] = (cw[at >> 3] >> (7 - (at & 7))) & 1;
          at++;
        }
      }
    }
  }
  for (int y = 0; y < SIZE; y++)
    for (int x = 0; x < SIZE; x++)
      if (!fn[y][x] && (x + y) % 2 == 0)
        m[y][x] ^= 1;
}

// The camera frame (320 x 240, Y Cb Y Cr) with the code black on white in its middle, `px` pixels a module (4: the code fills the
// camera view; the reader's window is the frame's middle 192 x 192 and wants 4 modules of white around the code).
inline void frame(const uint8_t m[SIZE][SIZE], uint8_t *yuyv, int px = 4) {
  constexpr int W = 320, H = 240;
  const int x0 = (W - SIZE * px) / 2, y0 = (H - SIZE * px) / 2;
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      const int mx = (x - x0) / px, my = (y - y0) / px;
      const bool dark = x >= x0 && y >= y0 && mx < SIZE && my < SIZE && m[my][mx];
      yuyv[(y * W + x) * 2] = dark ? 0 : 255;
      yuyv[(y * W + x) * 2 + 1] = 128;
    }
  }
}

}  // namespace qr3
