// SPDX-License-Identifier: GPL-2.0-only
/* The RTL8822CE's station side without a card: what goes on the air, what
 * reaches WifiStation, and when the card is where. */
#include <cstdio>
#include <cstring>
#include <vector>

#include "bss_security.h"
#include "rtl_slots.h"
#include "rtl_station.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  failures += !ok;
}

const uint8_t kOwn[6] = {0x02, 1, 2, 3, 4, 5}, kAp[6] = {0x0a, 9, 8, 7, 6, 5}, kOther[6] = {0x02, 7, 7, 7, 7, 7};
const uint8_t kKey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

struct FakeAir final : RtlAir {
  struct Sent {
    std::vector<uint8_t> frame;
    RtlRate rate;
  };
  std::vector<Sent> sent;
  bool armed = false, accept = true;
  bool transmit(const uint8_t *f, size_t n, RtlRate r) override {
    if (accept) sent.push_back({{f, f + n}, r});
    return accept;
  }
  bool set_identity(const uint8_t *, const uint8_t *) override { return armed = accept; }
  void clear_identity() override { armed = false; }
};

std::vector<uint8_t> data_frame(bool from_ap, const uint8_t *to, unsigned seq, uint8_t body) {
  std::vector<uint8_t> f(24 + 16, body);
  std::memset(f.data(), 0, 24);
  f[0] = 0x08;
  f[1] = from_ap ? 0x02 : 0x01;
  std::memcpy(&f[4], to, 6);
  std::memcpy(&f[10], from_ap ? kAp : kOwn, 6);
  std::memcpy(&f[16], kAp, 6);
  f[22] = static_cast<uint8_t>(seq << 4);
  f[23] = static_cast<uint8_t>(seq >> 4);
  return f;
}

StaParams params(bool ht) {
  StaParams p{};
  std::memcpy(p.bssid, kAp, 6);
  std::memcpy(p.addr, kOwn, 6);
  p.channel = 6;
  p.ht = ht;
  return p;
}

unsigned drain(RtlStation &s) {
  RxFrame f{};
  unsigned n = 0;
  while (s.take(f)) n++;
  return n;
}

void sending() {
  FakeAir air;
  RtlStation s(air, [](const std::string &) {});
  check(s.sta_join(params(true)) && air.armed, "joining sets the card's second address");
  TxRate six, best;
  best.kind = TxRate::Auto;
  const auto f = data_frame(false, kAp, 0, 0x55);
  check(s.sta_transmit(f.data(), f.size(), six, false) == 0 && air.sent.empty(), "a frame waits while away");
  s.on_channel(true);
  check(air.sent.size() == 1 && !air.sent[0].rate.ht && air.sent[0].rate.value == 12, "and goes at 6 Mb/s on return");
  check(s.sta_transmit(f.data(), f.size(), best, true) == -1, "no key, nothing sent in the clear");
  check(s.sta_set_key(false, 0, kKey), "pairwise key");
  auto marked = f;
  marked[1] |= 0x40;
  check(s.sta_transmit(marked.data(), marked.size(), best, true) == 0 && air.sent.size() == 2, "protected frame sent");
  ccmp::Key key;
  std::vector<uint8_t> clear;
  key.set(kKey);
  const auto &sealed = air.sent.back().frame;
  check(sealed.size() == f.size() + 16 && (sealed[1] & 0x40) && key.open(sealed.data(), sealed.size(), clear) &&
            clear.size() == f.size() + 8 && std::memcmp(&clear[32], &f[24], f.size() - 24) == 0,
        "the router can open it");
  check(ccmp::packet_number(&sealed[24]) == 1, "packet numbers start at 1");
  check(!s.send_null(true), "no power save before association");
  s.sta_associated(1, 1);
  check(s.send_null(true) && air.sent.back().frame[0] == 0x48 && air.sent.back().frame[1] == 0x11, "sleep");
  check(s.send_null(false) && air.sent.back().frame[1] == 0x01, "wake");
  air.accept = false;
  check(s.sta_transmit(f.data(), f.size(), six, false) == -1, "a full ring is reported");
  s.sta_leave();
  check(!air.armed && !s.joined(), "leaving gives the address back");
}

void receiving() {
  FakeAir air;
  RtlStation s(air, [](const std::string &) {});
  s.sta_join(params(true));
  auto f = data_frame(true, kOwn, 7, 0x11);
  s.receive(f.data(), f.size(), -50, 6);
  check(drain(s) == 1, "a frame for us");
  f[1] |= 0x08;
  s.receive(f.data(), f.size(), -50, 6);
  check(drain(s) == 0, "its repeat is dropped");
  const auto other = data_frame(true, kOther, 8, 0x11);
  s.receive(other.data(), other.size(), -50, 6);
  check(drain(s) == 0, "another client's frame is not ours");
  s.sta_set_key(false, 0, kKey);
  s.sta_set_key(true, 1, kKey);
  ccmp::Key key;
  key.set(kKey);
  std::vector<uint8_t> sealed;
  const auto plain = data_frame(true, kOwn, 9, 0x22);
  key.seal(plain.data(), plain.size(), 5, 0, sealed);
  s.receive(sealed.data(), sealed.size(), -50, 6);
  RxFrame out{};
  check(s.take(out) && out.status == (kStaRxDecDone | kStaRxMicOk) && out.mic_stripped && out.len == plain.size() + 8 &&
            out.data[32] == 0x22,
        "a protected frame comes out open");
  sealed[22] = static_cast<uint8_t>(10 << 4); /* a new number, the old packet number */
  s.receive(sealed.data(), sealed.size(), -50, 6);
  check(drain(s) == 0 && s.stats().rx_replay == 1, "a replay is dropped");
  const auto later = data_frame(true, kOwn, 11, 0x33);
  key.seal(later.data(), later.size(), 6, 0, sealed);
  sealed.back() ^= 1;
  s.receive(sealed.data(), sealed.size(), -50, 6);
  check(drain(s) == 0 && s.stats().rx_bad_mic == 1, "a bad MIC is dropped");
  const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  const auto group = data_frame(true, all, 12, 0x44);
  key.seal(group.data(), group.size(), 1, 1, sealed);
  s.receive(sealed.data(), sealed.size(), -50, 6);
  check(drain(s) == 1, "a broadcast opens with the group key");
  for (size_t n = 0; n < 40; n++) s.receive(sealed.data(), n, -50, 6);
  check(drain(s) == 0, "cut frames are ignored");
}

void rates() {
  FakeAir air;
  RtlStation s(air, [](const std::string &) {});
  s.sta_join(params(true));
  auto f = data_frame(true, kOwn, 0, 0);
  const auto hear = [&](int dbm) {
    for (int i = 0; i < 80; i++) s.receive(f.data(), f.size(), static_cast<int8_t>(dbm), 6);
    drain(s);
  };
  hear(-45);
  check(s.data_rate().ht && s.data_rate().value == 7, "MCS7 beside the router");
  hear(-110);
  check(s.data_rate().value == 7, "a frame without signal changes nothing");
  hear(-60);
  check(s.data_rate().value == 7, "3 dB of slack before stepping down");
  hear(-90);
  check(s.data_rate().value == 0, "MCS0 far away");
  s.sta_join_update(params(false));
  check(!s.data_rate().ht && s.data_rate().value == 12, "a legacy rate without HT");
}

void slots() {
  rtl_slots::AwClock clock;
  clock.note(1000000, 0, 16);
  check(clock.entry(1000000) == 0 && clock.entry(1000000 + 65536 * 5 + 10) == 5, "entries of 64 ms");
  check(clock.entry(1000000 + 65536 * 16 + 10) == 0, "a round of 16");
  std::vector<uint8_t> f(40 + 3 + 31, 0);
  const uint8_t head[5] = {0x7f, 0x00, 0x17, 0xf2, 0x08};
  f[0] = 0xd0;
  std::memcpy(&f[24], head, 5);
  f[40] = 4;
  f[41] = 31;
  f[43 + 5] = 16;
  f[43 + 29] = 0x34;
  f[43 + 30] = 0x12;
  unsigned counter = 0, period = 0;
  check(rtl_slots::frame_sync(f.data(), f.size(), counter, period) && counter == 0x1234 && period == 16, "sync TLV");
  bool cut = false;
  for (size_t n = 0; n < f.size(); n++) cut |= rtl_slots::frame_sync(f.data(), n, counter, period);
  check(!cut, "a cut sync frame is refused");
  check(rtl_slots::router_width(6) == 20 && rtl_slots::router_width(36) == 80 && rtl_slots::router_width(165) == 20,
        "widths");
  const uint8_t wpa2[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
  check(bss_security(wpa2, sizeof(wpa2), 0x11) == "wpa2-psk" && bss_security(nullptr, 0, 0) == "open", "security names");
}

} // namespace

int main() {
  sending();
  receiving();
  rates();
  slots();
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures != 0;
}
