// SPDX-License-Identifier: GPL-2.0-only
/* What travels over the USB pipes: the chip's descriptor before each frame,
 * and the radiotap header the radio's client puts before and gets before
 * its own. Nothing here touches the device. */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "chip.h"

namespace rtl8192cu {

constexpr size_t kTxDescriptorBytes = 32;
constexpr size_t kRxDescriptorBytes = 24;

/* Rates by the number the chip gives them: 0-3 are 1, 2, 5.5 and 11 Mbit/s,
 * 4-11 are 6 to 54 Mbit/s, and 12 on are MCS 0 to 15. */
constexpr uint8_t kRate1M = 0, kRate6M = 4, kRate12M = 6, kRate24M = 8,
                  kRate54M = 11, kRateMcs0 = 12, kRateMcs7 = 19;

inline uint16_t load16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | p[1] << 8);
}
inline uint32_t load32(const uint8_t *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24;
}
inline void store16(uint8_t *p, uint32_t value) {
  p[0] = static_cast<uint8_t>(value);
  p[1] = static_cast<uint8_t>(value >> 8);
}
inline void store32(uint8_t *p, uint32_t value) {
  store16(p, value);
  store16(p + 2, value >> 16);
}

/* ------------------------------------------------------------ 802.11 */

constexpr size_t kHeaderBytes = 24;

inline bool is_data(std::span<const uint8_t> f) {
  return !f.empty() && (f[0] & 0x0c) == 0x08;
}
inline bool is_qos_data(std::span<const uint8_t> f) {
  return !f.empty() && (f[0] & 0x8c) == 0x88;
}
inline bool is_management(std::span<const uint8_t> f) {
  return !f.empty() && (f[0] & 0x0c) == 0x00;
}
/* An AWDL action frame: vendor specific, Apple's OUI, type 8. */
inline bool is_awdl_action(std::span<const uint8_t> f) {
  static constexpr uint8_t kStart[] = {0x7f, 0x00, 0x17, 0xf2, 0x08};
  return f.size() >= 40 && f[0] == 0xd0 &&
         std::memcmp(f.data() + kHeaderBytes, kStart, sizeof(kStart)) == 0;
}

/* ---------------------------------------------------------- received */

struct Received {
  std::span<const uint8_t> frame; /* from the frame control on, no FCS */
  uint32_t chip_time_us = 0;      /* the chip's clock when it came */
  int8_t dbm = -100;
  uint8_t rate = 0;
  bool aggregated = false;
  bool damaged = false; /* its FCS was wrong */
};

/* The signal strength in the report the chip puts before a frame. */
inline int8_t signal_dbm(std::span<const uint8_t> report, uint8_t rate) {
  if (report.size() < 6) return -100;
  if (rate >= kRate6M) return static_cast<int8_t>((report[4] >> 1) - 110);
  const int gain = report[5] & 0x3e;
  switch (report[5] & 0xc0) {
  case 0xc0: return static_cast<int8_t>(-46 - gain);
  case 0x80: return static_cast<int8_t>(-26 - gain);
  case 0x40: return static_cast<int8_t>(-12 - gain);
  default: return static_cast<int8_t>(16 - gain);
  }
}

/* Calls `take` with each frame of one USB transfer. Returns false if the
 * transfer is not what the chip should send; the frames before that point
 * have been handed over. */
template <typename Take>
bool parse_transfer(std::span<const uint8_t> transfer, Take &&take) {
  constexpr size_t kRound = 128;
  if (transfer.size() < kRxDescriptorBytes) return false;
  unsigned left = (std::max)(load32(transfer.data() + 8) >> 16 & 0xff, 1u);
  for (;;) {
    const uint8_t *d = transfer.data();
    const uint32_t d0 = load32(d), d1 = load32(d + 4);
    const size_t length = d0 & 0x3fff;
    const size_t report = (d0 >> 16 & 0xf) * 8;
    const size_t start = kRxDescriptorBytes + report + (d0 >> 24 & 0x3);
    if (length == 0 || start + length > transfer.size()) return false;
    Received r;
    r.frame = transfer.subspan(start, length);
    r.damaged = (d0 & 1u << 14) != 0;
    r.aggregated = (d1 & 1u << 14) != 0;
    r.rate = d[12] & 0x3f;
    r.chip_time_us = load32(d + 20);
    if (d0 & 1u << 26)
      r.dbm = signal_dbm(transfer.subspan(kRxDescriptorBytes, report), r.rate);
    take(static_cast<const Received &>(r));
    if (--left == 0) return true;
    const size_t next = (start + length + kRound - 1) / kRound * kRound;
    if (next + kRxDescriptorBytes > transfer.size()) return true;
    transfer = transfer.subspan(next);
  }
}

/* The radiotap header the client gets before a frame: its flags, which are
 * none as the FCS is gone, and its signal strength. */
constexpr size_t kClientHeaderBytes = 10;
inline void client_message(const Received &r, std::vector<uint8_t> &out) {
  out.assign(kClientHeaderBytes, 0);
  out[2] = kClientHeaderBytes;
  store32(&out[4], 1u << 1 | 1u << 5);
  out[9] = static_cast<uint8_t>(r.dbm);
  out.insert(out.end(), r.frame.begin(), r.frame.end());
}

/* ------------------------------------------------------- transmitted */

struct ToSend {
  std::span<const uint8_t> frame; /* without the radiotap header */
  std::optional<uint8_t> rate;    /* the client's, if it named one */
};

inline std::optional<uint8_t> rate_from_500k(uint8_t units) {
  static constexpr uint8_t kUnits[] = {2,  4,  11, 22, 12, 18,
                                       24, 36, 48, 72, 96, 108};
  for (uint8_t i = 0; i < sizeof(kUnits); i++)
    if (kUnits[i] == units) return i;
  return std::nullopt;
}

/* Splits what the client sends into its rate and its frame; nothing if it is
 * malformed. Only the radiotap fields up to the rate are understood. */
inline std::optional<ToSend> parse_client(std::span<const uint8_t> message) {
  if (message.size() < 8) return std::nullopt;
  const size_t length = load16(&message[2]);
  if (length < 8 || length + 10 > message.size()) return std::nullopt;
  ToSend out{message.subspan(length), std::nullopt};
  const uint32_t present = load32(&message[4]);
  size_t at = 8;
  if (present & 1u << 31) return out; /* more than one field map */
  if (present & 1u << 0) at += 8;     /* TSFT, aligned to 8 as it stands */
  if (present & 1u << 1) at += 1;
  if ((present & 1u << 2) && at < length) out.rate = rate_from_500k(message[at]);
  return out;
}

struct SendOptions {
  uint8_t rate = kRate6M;
  uint8_t retries = 7;
  bool fall_back = true; /* repeats may go at lower rates */
  bool short_guard = false;
};

/* The chip takes a transfer that fills its last USB packet as unfinished and
 * loses the frame, so eight bytes go between the descriptor and that frame. */
constexpr size_t kUsbPacketBytes = 512;
constexpr size_t kTxPaddingBytes = 8;

/* The descriptor and `frame`, as the bulk OUT endpoint of `queue` takes them. */
inline void build_transfer(std::span<const uint8_t> frame, Queue queue,
                           const SendOptions &options,
                           std::vector<uint8_t> &out) {
  out.assign(kTxDescriptorBytes, 0);
  uint8_t *d = out.data();
  store16(d, static_cast<uint32_t>(frame.size()));
  d[2] = kTxDescriptorBytes;
  const bool group = frame.size() > 4 && (frame[4] & 1);
  /* Owned by the chip, first and last segment. */
  d[3] = static_cast<uint8_t>(0x80 | 0x08 | 0x04 | (group ? 0x01 : 0));
  const bool padded = (kTxDescriptorBytes + frame.size()) % kUsbPacketBytes == 0;
  store32(d + 4, static_cast<uint32_t>(queue) << 8 | 1u << 6 /* no A-MPDU */ |
                     (padded ? 1u << 26 : 0) /* in units of 8 bytes */);
  const uint32_t sequence =
      frame.size() >= kHeaderBytes ? load16(&frame[22]) >> 4 : 0;
  store32(d + 12, sequence << 16);
  uint32_t dw4 = 1u << 8; /* the rate below, not the firmware's choice */
  if (is_qos_data(frame)) dw4 |= 1u << 6;
  if (!options.fall_back) dw4 |= 1u << 10;
  dw4 |= kRate24M; /* for an RTS, which nothing here asks for */
  store32(d + 16, dw4);
  uint32_t dw5 = options.rate;
  if (options.short_guard) dw5 |= 1u << 6;
  dw5 |= 0x0001ff00; /* fall back as far as the lowest rate */
  dw5 |= 1u << 17 | static_cast<uint32_t>(options.retries & 0x3f) << 18;
  store32(d + 20, dw5);
  uint16_t sum = 0;
  for (size_t i = 0; i < kTxDescriptorBytes; i += 2) sum ^= load16(d + i);
  store16(d + 28, sum);
  if (padded) out.resize(kTxDescriptorBytes + kTxPaddingBytes, 0);
  out.insert(out.end(), frame.begin(), frame.end());
}

} // namespace rtl8192cu
