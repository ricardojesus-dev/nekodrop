// SPDX-License-Identifier: GPL-2.0-only
/* The parts that need no adapter: frames and descriptors, and the bring-up
 * against a pretend chip. */
#include "chip.h"
#include "firmware_data.h"
#include "frames.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace rtl8192cu;

namespace {

int g_failed = 0;
#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition);               \
      g_failed++;                                                               \
    }                                                                           \
  } while (0)

/* Registers that hold what is written, plus the few that answer. */
class PretendChip : public RegisterBus {
public:
  std::map<uint16_t, uint8_t> bytes;
  std::vector<uint8_t> efuse; /* as stored, sections with headers */
  std::vector<uint8_t> firmware;
  std::map<uint8_t, uint32_t> rf[2];
  size_t writes = 0, llt = 0;

  PretendChip() {
    set32(0x00f0, 1u << 27); /* two paths, TSMC, cut A */
    bytes[0x0004] = 2;       /* the power is good */
    bytes[0x0100] = 0xea;    /* and the chip is off */
  }

  uint32_t get32(uint16_t a) {
    return bytes[a] | bytes[a + 1] << 8 | bytes[a + 2] << 16 |
           static_cast<uint32_t>(bytes[a + 3]) << 24;
  }
  void set16(uint16_t a, uint32_t v) {
    bytes[a] = static_cast<uint8_t>(v);
    bytes[a + 1] = static_cast<uint8_t>(v >> 8);
  }
  void set32(uint16_t a, uint32_t v) {
    set16(a, v);
    set16(a + 2, v >> 16);
  }

  void read(uint16_t address, std::span<uint8_t> data) override {
    for (size_t i = 0; i < data.size(); i++)
      data[i] = bytes[static_cast<uint16_t>(address + i)];
  }

  void write(uint16_t address, std::span<const uint8_t> data) override {
    writes++;
    if (address >= 0x1000 && address < 0x2000) {
      const size_t at = (bytes[0x82] & 7) * 4096u + address - 0x1000;
      if (firmware.size() < at + data.size()) firmware.resize(at + data.size());
      std::copy(data.begin(), data.end(), firmware.begin() + at);
      return;
    }
    for (size_t i = 0; i < data.size(); i++)
      bytes[static_cast<uint16_t>(address + i)] = data[i];
    answer(address, data.size());
  }

  void wait_us(unsigned) override {}

private:
  bool edge = false;

  void answer(uint16_t address, size_t size) {
    const auto touched = [&](uint16_t reg) {
      return address <= reg && reg < address + size;
    };
    if (touched(0x0005)) bytes[0x0005] &= ~3; /* MAC on or off: done */
    if (touched(0x0033) && !(bytes[0x0033] & 0x80)) { /* calibration memory */
      const size_t at = bytes[0x0031] | (bytes[0x0032] & 3) << 8;
      bytes[0x0030] = at < efuse.size() ? efuse[at] : 0xff;
      bytes[0x0033] |= 0x80;
    }
    if (touched(0x0080)) {
      if (!(bytes[0x80] & 1)) bytes[0x80] |= 4;  /* checksum is right */
      if (bytes[0x80] & 2) bytes[0x80] |= 0x40;  /* and it runs */
    }
    if (touched(0x01e3)) { /* packet memory */
      llt++;
      bytes[0x01e3] &= 0x3f;
    }
    for (unsigned path = 0; path < 2; path++) {
      const uint16_t lssi = path ? 0x0844 : 0x0840;
      if (address != lssi || size != 4) continue;
      const uint32_t value = get32(lssi);
      rf[path][value >> 20 & 0xff] = value & 0xfffff;
    }
    if (address == 0x0824 && size == 4) {
      /* Path A's read edge has both paths look up the register they name. */
      const bool now = (bytes[0x0827] & 0x80) != 0;
      if (now && !edge)
        for (unsigned path = 0; path < 2; path++) {
          const uint32_t value =
              rf[path][get32(path ? 0x082c : 0x0824) >> 23 & 0xff];
          set32(path ? 0x08a4 : 0x08a0, value);
          set32(path ? 0x08bc : 0x08b8, value);
        }
      edge = now;
    }
  }
};

/* The calibration memory of a made-up adapter, as the chip stores it. */
std::vector<uint8_t> stored_efuse(std::vector<uint8_t> &map) {
  map.assign(512, 0xff);
  map[0] = 0x29;
  map[1] = 0x81;
  const uint8_t mac[] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  std::copy(std::begin(mac), std::end(mac), map.begin() + 0x16);
  for (unsigned i = 0; i < 3; i++) {
    map[0x5a + i] = 0x24;
    map[0x5d + i] = 0x25;
    map[0x60 + i] = 0x26;
    map[0x63 + i] = 0x27;
    map[0x66 + i] = 0x00;
    map[0x69 + i] = 0xf2; /* path A 2 up, path B 1 down */
    map[0x6c + i] = 0x31;
  }
  map[0x79] = 0;
  map[0x80] = 0x5a; /* section 16, which takes the long header */
  map[0x81] = 0xa5;
  std::vector<uint8_t> out;
  for (unsigned section = 0; section < 64; section++) {
    uint8_t disabled = 0x0f;
    for (unsigned word = 0; word < 4; word++)
      if (map[section * 8 + word * 2] != 0xff || map[section * 8 + word * 2 + 1] != 0xff)
        disabled &= static_cast<uint8_t>(~(1u << word));
    if (disabled == 0x0f) continue;
    if (section < 15) {
      out.push_back(static_cast<uint8_t>(section << 4 | disabled));
    } else {
      out.push_back(static_cast<uint8_t>((section & 7) << 5 | 0x0f));
      out.push_back(static_cast<uint8_t>((section & 0x78) << 1 | disabled));
    }
    for (unsigned word = 0; word < 4; word++)
      if (!(disabled & 1u << word)) {
        out.push_back(map[section * 8 + word * 2]);
        out.push_back(map[section * 8 + word * 2 + 1]);
      }
  }
  return out;
}

void test_bring_up() {
  PretendChip bus;
  std::vector<uint8_t> map;
  bus.efuse = stored_efuse(map);
  Chip chip(bus, 3, [](const std::string &text) { std::printf("  %s\n", text.c_str()); });
  const ChipInfo &info = chip.identify();
  CHECK(info.name == "RTL8192CU");
  CHECK(info.tx_paths == 2 && info.rx_paths == 2);
  CHECK((info.address == Mac{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}));
  CHECK(std::equal(map.begin(), map.end(), chip.calibration().begin()));
  CHECK(chip.firmware_kind() == Chip::FirmwareKind::Tsmc);
  CHECK(info.queue_high && info.queue_normal && info.queue_low);

  chip.start(6, kFirmwareTsmc);
  CHECK(chip.endpoint_index(Queue::Management) == 0);
  CHECK(chip.endpoint_index(Queue::Data) == 2);
  /* All of the firmware but its header, in place. */
  CHECK(bus.firmware.size() == kFirmwareTsmc.size() - 32);
  CHECK(std::equal(bus.firmware.begin(), bus.firmware.end(), kFirmwareTsmc.begin() + 32));
  CHECK(bus.llt == 256);
  CHECK((bus.rf[0][0x18] & 0x3ff) == 6 && (bus.rf[1][0x18] & 0x3ff) == 6);
  CHECK((bus.rf[0][0x18] & 0x400) == 0x400);
  /* OFDM power: 0x26 + 1 on every byte plus the rate's own. */
  CHECK(chip.read32(0x0e00) == 0x27272727 + 0x07090c0c);
  CHECK(chip.read32(0x0830) == 0x2a2a2a2a + 0x07090c0c);
  CHECK(chip.read32(0x0e10) == 0x28282828 + 0x0b0c0c0e);
  CHECK(chip.read32(0x083c) == 0x26262626 + 0x0b0c0d0e);
  CHECK((chip.read32(0x0c50) & 0x7f) == 0x1e);
  CHECK(chip.read16(0x06a2) == 0x0100);
  CHECK(chip.read8(0x0522) == 0x00); /* nothing paused */

  chip.set_identity({2, 3, 4, 5, 6, 7}, {0, 0x25, 0, 0xff, 0x94, 0x73});
  CHECK(bus.bytes[0x0610] == 2 && bus.bytes[0x0615] == 7);
  CHECK(bus.bytes[0x0619] == 0x25 && bus.bytes[0x061d] == 0x73);
  CHECK((bus.bytes[0x0102] & 3) == 1);
  const uint32_t filter = chip.read32(0x0608);
  CHECK(filter & 1);
  chip.set_promiscuous(false);
  CHECK(chip.read32(0x0608) == (filter & ~1u));
  chip.set_channel(11);
  CHECK((bus.rf[0][0x18] & 0x3ff) == 11);
  chip.stop();
  CHECK(chip.read16(0x06a2) == 0 && chip.read16(0x06a0) == 0);

  /* Started again while powered, it keeps the packet memory it has. */
  bus.set16(0x0008, 1u << 11);
  chip.start(6, kFirmwareTsmc);
  CHECK(bus.llt == 256);
  CHECK((bus.rf[0][0x18] & 0x3ff) == 6 && chip.read16(0x06a4) == 0xffff);

  bool refused = false;
  try {
    chip.set_channel(36);
  } catch (const ChipError &) {
    refused = true;
  }
  CHECK(refused);
}

void test_not_there() {
  PretendChip bus;
  bus.set32(0x00f0, 0xffffffff);
  Chip chip(bus, 3, [](const std::string &) {});
  bool refused = false;
  try {
    chip.identify();
  } catch (const ChipError &) {
    refused = true;
  }
  CHECK(refused);
}

void test_client_messages() {
  std::vector<uint8_t> message = {0, 0, 9, 0, 4, 0, 0, 0, 12};
  message.resize(9 + 24);
  message[9] = 0xd0;
  auto wanted = parse_client(message);
  CHECK(wanted && wanted->rate == kRate6M && wanted->frame.size() == 24 &&
        wanted->frame[0] == 0xd0);
  /* Flags before the rate. */
  std::vector<uint8_t> flags = {0, 0, 10, 0, 6, 0, 0, 0, 0, 48};
  flags.resize(10 + 24);
  wanted = parse_client(flags);
  CHECK(wanted && wanted->rate == kRate24M);
  /* No rate at all. */
  std::vector<uint8_t> bare = {0, 0, 8, 0, 0, 0, 0, 0};
  bare.resize(8 + 24);
  wanted = parse_client(bare);
  CHECK(wanted && !wanted->rate);
  CHECK(!parse_client(std::vector<uint8_t>{0, 0, 8}));
  CHECK(!parse_client(std::vector<uint8_t>{0, 0, 200, 0, 0, 0, 0, 0, 1, 2, 3, 4}));
}

void test_transmit_descriptor() {
  std::vector<uint8_t> frame(100, 0x11);
  frame[0] = 0x88; /* QoS data */
  frame[4] = 0x02;
  frame[22] = 0x30;
  frame[23] = 0x12; /* number 0x123 */
  std::vector<uint8_t> out;
  SendOptions options;
  options.rate = kRateMcs7;
  options.retries = 5;
  build_transfer(frame, Queue::Data, options, out);
  CHECK(out.size() == 132);
  CHECK(load16(&out[0]) == 100 && out[2] == 32 && out[3] == 0x8c);
  CHECK(load32(&out[4]) == 1u << 6);
  CHECK(load32(&out[12]) == 0x123u << 16);
  CHECK(load32(&out[16]) == (1u << 8 | 1u << 6 | 8));
  CHECK(load32(&out[20]) == (19u | 0x1ff00 | 1u << 17 | 5u << 18));
  uint16_t sum = 0;
  for (size_t i = 0; i < 32; i += 2) sum ^= load16(&out[i]);
  CHECK(sum == 0);
  CHECK(std::equal(frame.begin(), frame.end(), out.begin() + 32));

  frame[0] = 0xd0;
  frame[4] = 0xff;
  options.fall_back = false;
  build_transfer(frame, Queue::Management, options, out);
  CHECK(out[3] == 0x8d);
  CHECK(load32(&out[4]) == (0x12u << 8 | 1u << 6));
  CHECK(load32(&out[16]) == (1u << 8 | 1u << 10 | 8));

  /* No transfer ends with a full USB packet. */
  for (size_t size = 24; size < 1600; size++) {
    const std::vector<uint8_t> f(size, 0x5a);
    build_transfer(f, Queue::Data, options, out);
    const size_t start = 32 + (load32(&out[4]) >> 26) * 8;
    CHECK(out.size() % 512 != 0 && start == (size % 512 == 480 ? 40u : 32u));
    CHECK(out.size() == start + size && std::equal(f.begin(), f.end(), out.begin() + start));
    sum = 0;
    for (size_t i = 0; i < 32; i += 2) sum ^= load16(&out[i]);
    CHECK(sum == 0);
  }
}

/* One received frame as the chip sends it, padded for a next one. */
void add_received(std::vector<uint8_t> &transfer, uint8_t count, uint8_t rate,
                  std::vector<uint8_t> report, const std::vector<uint8_t> &frame,
                  uint32_t flags = 0) {
  report.resize(32);
  std::vector<uint8_t> d(24, 0);
  store32(&d[0], static_cast<uint32_t>(frame.size()) | 4u << 16 | 1u << 26 | flags);
  store32(&d[8], static_cast<uint32_t>(count) << 16);
  store32(&d[12], rate);
  store32(&d[20], 0x12345678);
  transfer.insert(transfer.end(), d.begin(), d.end());
  transfer.insert(transfer.end(), report.begin(), report.end());
  transfer.insert(transfer.end(), frame.begin(), frame.end());
  transfer.resize((transfer.size() + 127) / 128 * 128);
}

void test_receive() {
  std::vector<uint8_t> transfer;
  std::vector<uint8_t> action(60, 0);
  const uint8_t start[] = {0x7f, 0x00, 0x17, 0xf2, 0x08};
  action[0] = 0xd0;
  std::copy(std::begin(start), std::end(start), action.begin() + 24);
  add_received(transfer, 2, kRate6M, {0, 0, 0, 0, 120, 0}, action);
  add_received(transfer, 2, kRate1M, {0, 0, 0, 0, 0, 0x80 | 0x14},
               std::vector<uint8_t>(200, 7), 1u << 14);
  std::vector<Received> got;
  CHECK(parse_transfer(transfer, [&](const Received &r) { got.push_back(r); }));
  CHECK(got.size() == 2);
  if (got.size() == 2) {
    CHECK(got[0].frame.size() == 60 && is_awdl_action(got[0].frame));
    CHECK(got[0].dbm == -50 && got[0].rate == kRate6M && !got[0].damaged);
    CHECK(got[0].chip_time_us == 0x12345678);
    CHECK(got[1].frame.size() == 200 && got[1].damaged && got[1].dbm == -46);
    std::vector<uint8_t> message;
    client_message(got[0], message);
    CHECK(message.size() == 70 && load16(&message[2]) == 10 && load32(&message[4]) == 0x22);
    CHECK(message[8] == 0 && static_cast<int8_t>(message[9]) == -50 && message[10] == 0xd0);
  }
  /* Nothing past the end is read. */
  for (size_t size = 0; size < transfer.size(); size++) {
    std::vector<uint8_t> cut(transfer.begin(), transfer.begin() + size);
    parse_transfer(cut, [&](const Received &r) {
      CHECK(r.frame.data() >= cut.data() &&
            r.frame.data() + r.frame.size() <= cut.data() + cut.size());
    });
  }
}

} // namespace

int main() {
  test_client_messages();
  test_transmit_descriptor();
  test_receive();
  test_not_there();
  try {
    test_bring_up();
  } catch (const std::exception &error) {
    std::printf("bring-up: %s\n", error.what());
    g_failed++;
  }
  std::printf(g_failed ? "%d checks failed\n" : "all checks passed\n", g_failed);
  return g_failed ? 1 : 0;
}
