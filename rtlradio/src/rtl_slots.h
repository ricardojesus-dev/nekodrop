// SPDX-License-Identifier: GPL-2.0-only
/* When the RTL8822CE is on the router's channel and when on AWDL's, for a
 * station on another channel. Apart from the radio so it can be checked
 * without one. The clock is mtradio/src/radio_mt_main.cpp's AwClock. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rtl_slots {

/* Which of AWDL's 16 entries go to the router. While AirDrop is idle Wi-Fi
 * gets 12: AWDL keeps a quarter second in every second to be found. While it
 * moves data, Apple's table for a busy network beside it gets 6. */
constexpr uint8_t kIdleAway[16] = {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
constexpr uint8_t kBusyAway[16] = {0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1};

/* Our AWDL schedule's clock, from the sync TLV of the frames awdld sends.
 * Entry k spans availability windows 4k to 4k+3. A frame leaves at or after
 * its window's start, so the earliest estimate of window 0 is kept; a jump of
 * the counter (awdld follows another master) starts over. */
struct AwClock {
  bool valid = false;
  double aw_us = 16 * 1024.0;
  double base_us = 0;
  uint64_t last_note_us = 0;

  void note(uint64_t now_us, unsigned counter, unsigned period_tu) {
    if (period_tu < 8 || period_tu > 64) return;
    aw_us = period_tu * 1024.0;
    const double candidate = static_cast<double>(now_us) - counter * aw_us;
    if (!valid || candidate < base_us || candidate - base_us > 1.5 * aw_us || now_us - last_note_us > 5000000)
      base_us = candidate;
    valid = true;
    last_note_us = now_us;
  }
  unsigned entry(uint64_t t_us) const {
    const double aws = (static_cast<double>(t_us) - (valid ? base_us : 0.0)) / aw_us;
    const int64_t aw = static_cast<int64_t>(aws >= 0 ? aws : aws - 1);
    return static_cast<unsigned>(((aw / 4) % 16 + 16) % 16);
  }
};

/* The window counter and period in an AWDL action frame's sync TLV (4). */
inline bool frame_sync(const uint8_t *f, size_t len, unsigned &counter, unsigned &period_tu) {
  static constexpr uint8_t kAwdl[5] = {0x7f, 0x00, 0x17, 0xf2, 0x08};
  if (len < 40 || f[0] != 0xd0 || std::memcmp(f + 24, kAwdl, sizeof(kAwdl)) != 0) return false;
  for (size_t i = 40; i + 3 <= len;) {
    const size_t n = size_t(f[i + 1]) | size_t(f[i + 2]) << 8;
    if (i + 3 + n > len) return false;
    const uint8_t *v = f + i + 3;
    if (f[i] == 4 && n >= 31) {
      period_tu = static_cast<unsigned>(v[5] | v[6] << 8);
      counter = static_cast<unsigned>(v[29] | v[30] << 8);
      return true;
    }
    i += 3 + n;
  }
  return false;
}

/* 80 MHz where the block of four fits; the router's 40 and 80 MHz frames are
 * then heard too. 2.4 GHz and channel 165 stay at 20. */
inline uint8_t router_width(uint8_t ch) { return ch <= 14 || ch >= 165 ? uint8_t{20} : uint8_t{80}; }

} // namespace rtl_slots
