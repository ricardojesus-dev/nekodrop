// SPDX-License-Identifier: GPL-2.0-only
/* The Wi-Fi station's radio side on Realtek RTL8822CE (StaDevice,
 * radiocommon/include/sta_device.h), for WifiStation to run the join,
 * WPA2/WPA3 and TAP bridge as it does on Intel and MediaTek cards.
 *
 * Follows mtkradio/src/mtk_station.h with less help from the card: devourer
 * runs it as a monitor, so CCMP is sealed and opened on the host, the AP's
 * Block Ack requests are declined, and data goes out at a fixed HT20 or legacy
 * rate. The card reports nothing about single frames, so that rate follows how
 * strongly the access point is heard; the hardware steps down on retries.
 *
 * Not thread safe: one thread uses it. */
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "ccmp.h"
#include "sta_device.h"

struct RtlRate {
  bool ht = false;
  uint8_t value = 12; /* HT MCS, or a legacy rate in 500 kb/s units */
};

/* What the station needs from the card; a fake one stands in for the tests. */
class RtlAir {
public:
  virtual ~RtlAir() = default;
  virtual bool transmit(const uint8_t *frame, size_t len, RtlRate rate) = 0;
  /* Acknowledge frames to `own`, beside the AWDL address. */
  virtual bool set_identity(const uint8_t own[6], const uint8_t bssid[6]) = 0;
  virtual void clear_identity() = 0;
};

class RtlStation final : public StaDevice {
public:
  using Logger = std::function<void(const std::string &)>;
  RtlStation(RtlAir &air, Logger log) : _air(air), _log(std::move(log)) {}

  /* ---- StaDevice ---- */
  bool sta_join(const StaParams &p) override;
  bool sta_associated(uint16_t aid, uint8_t dtim_period) override;
  void sta_join_update(const StaParams &p) override { _params = p; }
  bool sta_set_key(bool group, unsigned key_index, const uint8_t key[16]) override;
  bool sta_set_mfp(bool) override { return true; }
  /* Broadcast management frames' integrity (BIP) is not checked on the host. */
  bool sta_set_igtk(unsigned, const uint8_t *, uint64_t) override { return true; }
  bool sta_rate_control() override { return false; }
  bool sta_tlc() const override { return false; }
  int sta_transmit(const uint8_t *frame, size_t len, const TxRate &rate, bool encrypt) override;
  /* The card's one receive session belongs to AWDL. */
  bool sta_add_rx_ba(unsigned, uint16_t, uint16_t) override { return false; }
  bool sta_remove_rx_ba(unsigned) override { return true; }
  void sta_leave() override;
  const StaParams &sta_params() const override { return _params; }

  /* ---- The radio's side ---- */
  bool joined() const { return _active; }
  bool associated() const { return _associated; }
  uint8_t channel() const { return _params.channel; }

  /* The card is on the AP's channel (true) or away. Frames wait while away. */
  void on_channel(bool here);
  /* Null data frame: power save on before leaving the channel, off after. */
  bool send_null(bool sleep);

  /* A frame off the air, without FCS. What is WifiStation's comes out of
   * take(): protected frames opened, with the CCMP header in place and no MIC.
   * Repeats, replays, other clients' frames and bad MICs are dropped. */
  void receive(const uint8_t *frame, size_t len, int8_t dbm, uint8_t channel);
  /* `out` points into this object until the next take(). */
  bool take(RxFrame &out);

  struct Stats {
    uint64_t tx = 0, tx_failed = 0, tx_held = 0, tx_dropped = 0;
    uint64_t rx = 0, rx_opened = 0, rx_bad_mic = 0, rx_no_key = 0, rx_replay = 0, rx_repeat = 0;
  };
  const Stats &stats() const { return _stats; }
  int signal_dbm() const { return static_cast<int>(_signal); }
  RtlRate data_rate() const;

private:
  struct Held {
    std::vector<uint8_t> frame;
    RtlRate rate;
  };
  struct Rx {
    std::vector<uint8_t> frame;
    int8_t dbm;
    uint8_t channel;
    bool opened;
  };
  bool send_now(const std::vector<uint8_t> &f, RtlRate rate);
  void note_signal(int dbm);

  RtlAir &_air;
  Logger _log;
  StaParams _params{};
  bool _active = false, _associated = false, _here = false;
  ccmp::Key _ptk, _gtk[4];
  uint64_t _tx_pn = 0;
  uint64_t _rx_pn[17] = {}, _rx_group_pn[4] = {}; /* by TID, 16 = management */
  uint16_t _tx_seq = 0;
  int32_t _last_seq[18] = {}; /* by TID, 16 = management, 17 = data without QoS */
  double _signal = 0;         /* smoothed dBm; 0 = not heard yet */
  unsigned _level = 1;
  std::deque<Held> _held;
  std::deque<Rx> _ready;
  std::vector<uint8_t> _out;
  Stats _stats;
};
