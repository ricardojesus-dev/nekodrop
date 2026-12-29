// SPDX-License-Identifier: GPL-2.0-only
/* Bring-up and control of the RTL8192CU family (RTL8188CUS, RTL8191CU,
 * RTL8192CU, RTL8188RU) over USB vendor requests, for a radio that listens to
 * everything on one 2.4 GHz channel and acknowledges for one address.
 *
 * A port of the parts of the Linux 6.12 rtl8xxxu driver this chip uses:
 * Copyright (c) 2014 - 2017 Jes Sorensen <Jes.Sorensen@gmail.com>
 * Portions, notably calibration code:
 * Copyright(c) 2007 - 2011 Realtek Corporation. All rights reserved. */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>

namespace rtl8192cu {

using Mac = std::array<uint8_t, 6>;

/* The chip did not do what it had to; the text says what. */
struct ChipError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/* How the chip's registers are reached. The USB device implements it, and a
 * pretend chip in the tests. Failures are thrown as ChipError. */
class RegisterBus {
public:
  virtual ~RegisterBus() = default;
  virtual void read(uint16_t address, std::span<uint8_t> data) = 0;
  virtual void write(uint16_t address, std::span<const uint8_t> data) = 0;
  virtual void wait_us(unsigned microseconds) = 0;
};

struct ChipInfo {
  std::string name;
  uint8_t cut = 0;
  bool umc = false;        /* made by UMC rather than TSMC */
  bool high_power = false; /* RTL8188RU: an external amplifier */
  uint8_t rf_paths = 1, tx_paths = 1, rx_paths = 1;
  bool queue_high = false, queue_normal = false, queue_low = false;
  Mac address{};
};

/* The transmit queues used here, by the number the chip gives them. */
enum class Queue : uint8_t { Data = 0x00, Management = 0x12 };

class Chip {
public:
  using Log = std::function<void(const std::string &)>;

  /* `bulk_outs` is how many bulk OUT endpoints the device has. */
  Chip(RegisterBus &bus, unsigned bulk_outs, Log log)
      : _bus(bus), _bulk_outs(bulk_outs), _log(std::move(log)) {}

  /* Reads what chip this is and its calibration memory. Changes nothing that
   * a later start() does not set. */
  const ChipInfo &identify();
  const ChipInfo &info() const { return _info; }
  std::span<const uint8_t> calibration() const { return _efuse; }

  /* Powers the chip up, loads `firmware` (a file of linux-firmware) and
   * leaves it receiving on `channel`, 20 MHz wide. */
  void start(uint8_t channel, std::span<const uint8_t> firmware);
  void stop();

  void set_channel(uint8_t channel);
  /* Acknowledge frames sent to `own`; `bssid` is the network they are in. */
  void set_identity(const Mac &own, const Mac &bssid);
  /* Whether frames between other stations are received too. */
  void set_promiscuous(bool on);
  /* Hands over acknowledgements as well, which only a test has a use for. */
  void receive_acknowledgements();
  /* The receiver's starting gain, 0x1e by default; lower hears less. */
  void set_gain(uint8_t gain);

  /* Which of the bulk OUT endpoints, in descriptor order, feeds a queue. */
  unsigned endpoint_index(Queue queue) const;

  /* The firmware file this chip needs. */
  enum class FirmwareKind { Tsmc, UmcA, UmcB };
  FirmwareKind firmware_kind() const;

  uint8_t read8(uint16_t address);
  uint16_t read16(uint16_t address);
  uint32_t read32(uint16_t address);
  void write8(uint16_t address, uint8_t value);
  void write16(uint16_t address, uint16_t value);
  void write32(uint16_t address, uint32_t value);
  uint32_t read_rf(unsigned path, uint8_t reg);
  void write_rf(unsigned path, uint8_t reg, uint32_t value);

private:
  struct TxPower {
    std::array<uint8_t, 3> cck{}, ht40{};
    std::array<int8_t, 3> ht40_2s_diff{}, ht20_diff{}, ofdm_diff{};
  };
  using IqResults = int[4][8];

  uint8_t read_efuse8(uint16_t offset);
  void read_efuse();
  void parse_efuse();
  void power_on();
  void power_off();
  void reserve_queue_pages();
  void map_queues();
  void reset_8051();
  void load_firmware(std::span<const uint8_t> file);
  void init_mac();
  void init_baseband();
  void init_rf();
  void init_rf_path(unsigned path);
  void write_llt(uint8_t address, uint8_t data);
  void init_llt();
  void usb_quirks();
  void set_tx_power(uint8_t channel);
  void enable_rf();
  void disable_rf();
  void calibrate_lc();
  void calibrate_iq();
  void calibrate_iq_round(IqResults &result, int round);
  void adda_on(bool path_a);
  int iqk_path_a();
  int iqk_path_b();
  bool similar(IqResults &result, int first, int second) const;
  void apply_iq(IqResults &result, int candidate, unsigned path, bool tx_only);

  RegisterBus &_bus;
  unsigned _bulk_outs;
  Log _log;
  ChipInfo _info;
  std::array<uint8_t, 512> _efuse{};
  std::array<TxPower, 2> _power{};
  unsigned _management_endpoint = 0, _data_endpoint = 0;
  uint32_t _receive_filter = 0;
  bool _started = false;
  bool _pi_mode = false;
  std::array<uint32_t, 16> _adda_backup{};
  std::array<uint32_t, 4> _mac_backup{};
  std::array<uint32_t, 9> _bb_backup{};
};

} // namespace rtl8192cu
