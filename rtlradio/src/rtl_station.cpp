// SPDX-License-Identifier: GPL-2.0-only
#include "rtl_station.h"

#include <cstdio>
#include <cstring>

namespace {

/* Data rates to the access point, and the signal each needs. */
struct Level {
  int dbm;
  uint8_t mcs;    /* HT20, one stream */
  uint8_t legacy; /* for an access point without HT, 500 kb/s units */
};
constexpr Level kLevels[] = {
    {-128, 0, 12}, {-80, 1, 24}, {-76, 2, 36}, {-72, 3, 48}, {-68, 4, 72}, {-63, 5, 96}, {-58, 7, 108},
};
constexpr unsigned kLevelCount = sizeof(kLevels) / sizeof(kLevels[0]);
constexpr int kStepDownDb = 3; /* below a level's signal before leaving it */
constexpr size_t kHeldMax = 1024;
constexpr unsigned kManagement = 16, kPlainData = 17;

} // namespace

bool RtlStation::sta_join(const StaParams &p) {
  _params = p;
  _active = true;
  _associated = false;
  _ptk.clear();
  for (auto &k : _gtk) k.clear();
  _tx_pn = 0;
  std::memset(_rx_pn, 0, sizeof(_rx_pn));
  std::memset(_rx_group_pn, 0, sizeof(_rx_group_pn));
  for (auto &s : _last_seq) s = -1;
  _held.clear();
  _ready.clear();
  if (!_air.set_identity(p.addr, p.bssid)) {
    _log("station: the card refused the station's own address");
    _active = false;
    return false;
  }
  return true;
}

bool RtlStation::sta_associated(uint16_t, uint8_t) {
  _associated = true;
  return true;
}

bool RtlStation::sta_set_key(bool group, unsigned key_index, const uint8_t key[16]) {
  if (group) {
    const unsigned id = key_index & 3;
    _rx_group_pn[id] = 0;
    return _gtk[id].set(key);
  }
  _tx_pn = 0;
  std::memset(_rx_pn, 0, sizeof(_rx_pn));
  return _ptk.set(key);
}

void RtlStation::sta_leave() {
  if (_active) _air.clear_identity();
  _active = _associated = _here = false;
  _ptk.clear();
  for (auto &k : _gtk) k.clear();
  _held.clear();
  _ready.clear();
}

RtlRate RtlStation::data_rate() const {
  const Level &l = kLevels[_level];
  return _params.ht ? RtlRate{true, l.mcs} : RtlRate{false, l.legacy};
}

void RtlStation::note_signal(int dbm) {
  if (dbm >= 0 || dbm <= -109) return; /* no PHY status came with the frame */
  _signal = _signal < 0 ? (_signal * 7 + dbm) / 8 : dbm;
  while (_level + 1 < kLevelCount && _signal >= kLevels[_level + 1].dbm) _level++;
  while (_level > 0 && _signal < kLevels[_level].dbm - kStepDownDb) _level--;
}

/* ---- Sending ---- */

int RtlStation::sta_transmit(const uint8_t *frame, size_t len, const TxRate &rate, bool encrypt) {
  if (!_active || len < 24) return -1;
  std::vector<uint8_t> f(frame, frame + len);
  /* The card numbers frames itself; this is for one that would not. */
  _tx_seq = static_cast<uint16_t>((_tx_seq + 1) & 0xfff);
  f[22] = static_cast<uint8_t>((f[22] & 0x0f) | (_tx_seq << 4));
  f[23] = static_cast<uint8_t>(_tx_seq >> 4);
  const RtlRate r = rate.kind == TxRate::Legacy ? RtlRate{false, static_cast<uint8_t>(rate.mbps_x2)} : data_rate();
  if (encrypt) {
    if (!_ptk.valid()) return -1;
    std::vector<uint8_t> sealed;
    f[1] &= static_cast<uint8_t>(~0x40);
    if (!_ptk.seal(f.data(), f.size(), ++_tx_pn, 0, sealed)) return -1;
    f.swap(sealed);
  }
  if (_here) return send_now(f, r) ? 0 : -1;
  if (_held.size() >= kHeldMax) {
    _held.pop_front();
    _stats.tx_dropped++;
  }
  _held.push_back({std::move(f), r});
  _stats.tx_held++;
  return 0;
}

bool RtlStation::send_now(const std::vector<uint8_t> &f, RtlRate rate) {
  const bool ok = _air.transmit(f.data(), f.size(), rate);
  ok ? _stats.tx++ : _stats.tx_failed++;
  return ok;
}

void RtlStation::on_channel(bool here) {
  _here = here && _active;
  while (_here && !_held.empty()) {
    if (!send_now(_held.front().frame, _held.front().rate)) break;
    _held.pop_front();
  }
}

bool RtlStation::send_null(bool sleep) {
  if (!_active || !_associated) return false;
  std::vector<uint8_t> f(24, 0);
  f[0] = 0x48; /* null data */
  f[1] = static_cast<uint8_t>(0x01 | (sleep ? 0x10 : 0)); /* to DS, power management */
  std::memcpy(&f[4], _params.bssid, 6);
  std::memcpy(&f[10], _params.addr, 6);
  std::memcpy(&f[16], _params.bssid, 6);
  return send_now(f, RtlRate{});
}

/* ---- Receiving ---- */

void RtlStation::receive(const uint8_t *f, size_t len, int8_t dbm, uint8_t channel) {
  if (!_active || len < 24) return;
  const uint8_t type = (f[0] >> 2) & 3;
  if (type != 0 && type != 2) return;
  const bool group = (f[4] & 1) != 0;
  if (!group && std::memcmp(f + 4, _params.addr, 6) != 0) return;
  if (std::memcmp(f + 10, _params.bssid, 6) == 0) note_signal(dbm);
  const bool data = type == 2;
  const size_t h = ccmp::header_len(f, len);
  if (!h || h > len) return;
  const bool qos = data && (f[0] & 0x80);
  const unsigned tid = qos ? f[h - 2] & 0x0f : 0;
  _stats.rx++;
  if (!group) {
    /* The sender numbers each TID on its own. */
    int32_t &last = _last_seq[!data ? kManagement : qos ? tid : kPlainData];
    const int32_t seq = f[22] | f[23] << 8;
    if ((f[1] & 0x08) && seq == last) {
      _stats.rx_repeat++;
      return;
    }
    last = seq;
  }
  Rx r{{}, dbm, channel, false};
  if (f[1] & 0x40) {
    if (len < h + ccmp::kHeaderLen + ccmp::kMicLen) return;
    const unsigned key_id = f[h + 3] >> 6;
    const ccmp::Key &key = group ? _gtk[key_id] : _ptk;
    if (key.valid()) {
      if (!key.open(f, len, r.frame)) {
        if (++_stats.rx_bad_mic <= 5) {
          char b[96];
          std::snprintf(b, sizeof(b), "station: bad MIC: %zu bytes, fc %02x %02x, key %u", len, f[0], f[1], key_id);
          _log(b);
        }
        return;
      }
      const uint64_t pn = ccmp::packet_number(f + h);
      uint64_t &last = group ? _rx_group_pn[key_id] : _rx_pn[data ? tid : kManagement];
      if (pn <= last) {
        _stats.rx_replay++;
        return;
      }
      last = pn;
      r.opened = true;
      _stats.rx_opened++;
    } else {
      _stats.rx_no_key++;
    }
  }
  if (!r.opened) r.frame.assign(f, f + len);
  _ready.push_back(std::move(r));
}

bool RtlStation::take(RxFrame &out) {
  if (_ready.empty()) return false;
  Rx &r = _ready.front();
  _out.swap(r.frame);
  out = RxFrame{_out.data(), _out.size(), r.dbm, r.channel, 0, 0, false};
  if (r.opened) {
    out.status = kStaRxDecDone | kStaRxMicOk;
    out.mic_stripped = true;
  }
  _ready.pop_front();
  return true;
}
