// SPDX-License-Identifier: GPL-2.0-only
#include "rtl_concurrent.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "RadiotapBuilder.h"
#include "SelectedChannel.h"
#include "bss_security.h"
#include "coex_plan.h"
#include "rtl_slots.h"
#include "rtl_station.h"
#include "wifi_scan_policy.h"
#include "wifi_sta.h"

#include <mmsystem.h>

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kInboxMax = 4096;
/* Frames already in the card's ring go out in this time before it moves. */
constexpr uint64_t kLeaveUs = 4000;
/* After joining, the card stays with the router (DHCP, ARP). */
constexpr uint64_t kSettleUs = 3000000;
/* An AWDL data frame waits this long for the card to come back. */
constexpr auto kAwayWait = std::chrono::milliseconds(1000);
constexpr uint8_t kAwdlBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

uint64_t clock_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

uint64_t pack(const uint8_t *mac) {
  uint64_t v = 0;
  std::memcpy(&v, mac, 6);
  return v;
}

enum class Kind { Air, Ethernet, Scan, BackgroundScan, Rejoin };
struct Item {
  Kind kind;
  std::vector<uint8_t> bytes;
  int8_t dbm = 0;
  uint8_t channel = 0;
};

ChannelWidth_t channel_width(uint8_t mhz) {
  return mhz == 80 ? CHANNEL_WIDTH_80 : mhz == 40 ? CHANNEL_WIDTH_40 : CHANNEL_WIDTH_20;
}

} // namespace

void discard_station_config(const std::string &path) {
  if (!path.empty()) DeleteFileA(path.c_str());
}

struct RtlConcurrent::Impl final : RtlAir {
  Impl(IRadio &r, std::mutex &c, Logger_t l, Options o)
      : radio(r), card(c), logger(std::move(l)), opt(std::move(o)), at(opt.channel), at_width(opt.width_mhz) {}

  IRadio &radio;
  std::mutex &card;
  Logger_t logger;
  Options opt;

  std::atomic<bool> stopping{false};
  std::thread worker, tap_reader;
  bool fine_timer = false; /* the 1 ms system timer the scheduler needs */

  std::mutex inbox_mutex;
  std::condition_variable inbox_cv;
  std::deque<Item> inbox;
  uint64_t inbox_dropped = 0; /* under inbox_mutex */

  /* For the receive thread's filter. */
  std::atomic<uint64_t> ap{0}, own{0};
  std::atomic<bool> scanning{false};
  std::atomic<uint8_t> channel_now{0};

  /* For the relay thread. */
  std::atomic<bool> away{false};
  std::mutex air_mutex; /* guards `aw`, and the wait for `away` */
  std::condition_variable air_cv;
  rtl_slots::AwClock aw;
  std::atomic<uint64_t> awdl_data_us{0};
  std::atomic<uint64_t> awdl_dropped{0};

  /* The worker's own. */
  std::unique_ptr<RtlStation> dev;
  std::unique_ptr<WifiStation> sta;
  WifiStation::State told = WifiStation::State::Idle;
  uint64_t running_since = 0;
  uint8_t at, at_width;
  bool leaving = false, slept = false;
  uint64_t leave_at = 0, moves = 0, move_us = 0, move_us_max = 0;
  int busy_table = -1;

  struct ScanState {
    bool active = false, background = false;
    std::vector<uint8_t> channels, ssid;
    size_t next = 0;
    uint64_t until = 0, started = 0;
  } scan;
  std::optional<Item> scan_waiting;
  uint64_t scan_asked = 0;
  struct Bss {
    std::string ssid, security;
    uint8_t channel = 0;
    int dbm = -127;
    uint64_t seen = 0;
  };
  std::map<uint64_t, Bss> bss;

  /* The relay raises the log level to Warn while a client is served. */
  void say(const std::string &line) { logger->warn("radio: {}", line); }

  /* ---- RtlAir ---- */

  bool transmit(const uint8_t *frame, size_t len, RtlRate rate) override {
    devourer::TxMode mode;
    if (rate.ht) {
      mode.mode = devourer::TxMode::Mode::HT;
      mode.ht_mcs = rate.value;
    } else {
      mode.legacy_rate_500kbps = rate.value;
    }
    mode.no_agg = true; /* the card may be aggregating for an AWDL peer */
    const bool one = !(frame[4] & 1);
    std::vector<uint8_t> packet = devourer::build_stream_radiotap(mode, !one);
    packet.insert(packet.end(), frame, frame + len);
    const std::lock_guard<std::mutex> lock(card);
    const bool ok = radio.send_packet(packet.data(), packet.size());
    if (opt.tell_card) opt.tell_card();
    return ok;
  }
  bool set_identity(const uint8_t mine[6], const uint8_t bssid[6]) override {
    devourer::MacAddr a{}, b{};
    std::copy_n(mine, 6, a.bytes.begin());
    std::copy_n(bssid, 6, b.bytes.begin());
    {
      const std::lock_guard<std::mutex> lock(card);
      if (!radio.SetSecondStationIdentity(a, b)) return false;
    }
    own = pack(mine);
    ap = pack(bssid);
    return true;
  }
  void clear_identity() override {
    ap = own = 0;
    const std::lock_guard<std::mutex> lock(card);
    radio.ClearSecondStationIdentity();
  }

  /* ---- Inbox ---- */

  void push(Item item) {
    {
      const std::lock_guard<std::mutex> lock(inbox_mutex);
      if (inbox.size() >= kInboxMax) {
        inbox_dropped++;
        return;
      }
      inbox.push_back(std::move(item));
    }
    inbox_cv.notify_one();
  }

  /* ---- Station ---- */

  void start_station() {
    StaConfig cfg;
    std::string err;
    const bool loaded = cfg.load(opt.sta_config, err);
    discard_station_config(opt.sta_config);
    if (!loaded) {
      say("station config: " + err);
      say("event: wifi failed");
      return;
    }
    cfg.block_ack = false; /* RtlStation takes no aggregates */
    if (cfg.channel <= 14) cfg.max_width = 20;
    const auto log = [this](const std::string &l) { say(l); };
    dev = std::make_unique<RtlStation>(*this, log);
    sta = std::make_unique<WifiStation>(*dev, log);
    if (!sta->start(cfg, err)) {
      say("station: " + err);
      say("event: wifi failed");
      sta.reset();
      dev.reset();
      return;
    }
    say("station: joining \"" + cfg.ssid + "\" on channel " + std::to_string(cfg.channel) + ", AWDL on " +
        std::to_string(opt.channel) +
        (cfg.channel == opt.channel ? " (one channel for both)" : " (the card moves between the two)"));
    tap_reader = std::thread([this] {
      std::vector<uint8_t> eth;
      while (!stopping) {
        if (!sta->tap().read(eth, 25)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          continue;
        }
        if (!eth.empty()) push({Kind::Ethernet, std::move(eth)});
      }
    });
  }

  bool running() const { return sta && sta->state() == WifiStation::State::Running; }
  bool on_air() const { return dev && dev->joined(); }
  bool joining() const {
    if (!sta) return false;
    const auto s = sta->state();
    return s == WifiStation::State::Listening || s == WifiStation::State::Authenticating ||
           s == WifiStation::State::Associating || s == WifiStation::State::Handshake;
  }

  void station_tick(uint64_t now) {
    sta->tick(now);
    if (sta->state() != told) {
      told = sta->state();
      if (told == WifiStation::State::Running) running_since = now;
      if (told == WifiStation::State::Failed && !sta->unsupported().empty())
        say("event: wifi-unsupported " + sta->unsupported());
      say(std::string("event: wifi ") + sta->state_name());
    }
    std::vector<uint8_t> answer;
    while (sta->take_addba(answer)) dev->sta_transmit(answer.data(), answer.size(), TxRate{}, (answer[1] & 0x40) != 0);
  }

  /* ---- Moving between the two channels ---- */

  bool awdl_busy(uint64_t now) const {
    const uint64_t last = awdl_data_us;
    return last && (now < last || now - last < awdl_plan::kDataHoldUS);
  }

  void set_away(bool on) {
    {
      const std::lock_guard<std::mutex> lock(air_mutex);
      away = on;
    }
    if (!on) air_cv.notify_all();
  }

  void schedule(uint64_t now) {
    if (scan.active) return scan_step(now);
    uint8_t want = opt.channel, width = opt.width_mhz;
    if (on_air() && dev->channel() != opt.channel) {
      const uint8_t router = dev->channel();
      bool there = joining();
      if (running()) {
        there = now - running_since < kSettleUs;
        if (!there) {
          const bool busy = awdl_busy(now);
          if (busy_table != int(busy)) {
            busy_table = int(busy);
            say(std::string("timeshare: ") + (busy ? "6" : "12") + " of 16 entries on the router's channel " +
                std::to_string(router));
          }
          const std::lock_guard<std::mutex> lock(air_mutex);
          /* A little early, so the card is there when the entry begins. */
          there = (busy ? rtl_slots::kBusyAway : rtl_slots::kIdleAway)[aw.entry(now + kLeaveUs + 1000)] != 0;
        }
      }
      if (there) {
        want = router;
        width = rtl_slots::router_width(router);
      }
    }
    move_to(want, width, now);
  }

  bool at_router() const { return on_air() && at == dev->channel(); }

  /* On `at` to stay: open the gates for whoever belongs here. */
  void settle() {
    leaving = false;
    set_away(at != opt.channel);
    if (!dev) return;
    dev->on_channel(at_router());
    if (slept && at_router()) {
      dev->send_null(false);
      slept = false;
    }
  }

  /* True once the card is on `want`. Leaving takes two steps: hold new frames
   * and ask the router to buffer ours, then move when the ring has emptied. */
  bool move_to(uint8_t want, uint8_t width, uint64_t now) {
    if (want == at && width == at_width) {
      settle();
      return true;
    }
    if (!leaving) {
      leaving = true;
      leave_at = now;
      set_away(true);
      if (dev) {
        dev->on_channel(false);
        if (at_router() && running() && want != at && !slept) slept = dev->send_null(true);
      }
      return false;
    }
    if (now < leave_at + kLeaveUs) return false;
    const uint64_t t0 = clock_us();
    try {
      const std::lock_guard<std::mutex> lock(card);
      if (width == at_width && (want <= 14) == (at <= 14))
        radio.FastRetune(want, true);
      else
        radio.SetMonitorChannel(SelectedChannel{
            .Channel = want, .ChannelOffset = 0, .ChannelWidth = channel_width(width), .Band = 0});
    } catch (const std::exception &error) {
      say("channel move to " + std::to_string(want) + " failed: " + error.what());
      leave_at = now + 100000; /* not at once again */
      return false;
    }
    const uint64_t took = clock_us() - t0;
    moves++;
    move_us += took;
    move_us_max = std::max(move_us_max, took);
    at = want;
    at_width = width;
    channel_now = want;
    settle();
    return true;
  }

  /* ---- Scans for the service's Wi-Fi list ---- */

  void ask_scan(Item item, uint64_t now) {
    const bool background = item.kind == Kind::BackgroundScan;
    if (scan.active) {
      if (!background) {
        scan.background = false;
        if (item.bytes != scan.ssid) {
          scan.ssid = std::move(item.bytes);
          scan.next = 0;
        }
      }
      return;
    }
    if (background && awdl_busy(now)) {
      say("event: scan-interrupted air-drop");
      return;
    }
    if (!scan_waiting) scan_asked = now;
    scan_waiting = std::move(item);
  }

  void begin_waiting_scan(uint64_t now) {
    if (!scan_waiting || scan.active) return;
    if (wifi_scan::must_wait(joining(), running(), now - running_since, now - scan_asked)) return;
    scan = ScanState{};
    scan.active = true;
    scan.background = scan_waiting->kind == Kind::BackgroundScan;
    scan.ssid = std::move(scan_waiting->bytes);
    scan.started = now;
    scan_waiting.reset();
    for (uint8_t c = 1; c <= 13; c++) scan.channels.push_back(c);
    for (uint8_t c = 36; c <= 64; c += 4) scan.channels.push_back(c);
    for (uint8_t c = 100; c <= 144; c += 4) scan.channels.push_back(c);
    for (uint8_t c = 149; c <= 165; c += 4) scan.channels.push_back(c);
    scanning = true;
    say("event: scan-started");
  }

  void scan_step(uint64_t now) {
    if (scan.background && awdl_busy(now)) {
      scan.active = scanning = false;
      say("event: scan-interrupted air-drop");
      return;
    }
    if (scan.until) {
      if (now < scan.until) return;
      scan.until = 0;
      scan.next++;
    }
    if (scan.next >= scan.channels.size()) return end_scan();
    const uint8_t ch = scan.channels[scan.next];
    /* A plain 20 MHz move is the quick one. */
    if (!move_to(ch, 20, now)) return;
    const bool radar = ch >= 52 && ch <= 144;
    if (!radar) probe();
    /* A beacon comes every 102 ms; where only listening is allowed, two. */
    scan.until = clock_us() + (radar ? 250000 : 130000);
  }

  void end_scan() {
    scan.active = scanning = false;
    unsigned n = 0;
    for (const auto &[key, b] : bss) {
      if (b.seen < scan.started || b.ssid.empty()) continue;
      uint8_t mac[6];
      std::memcpy(mac, &key, 6);
      char line[96];
      std::snprintf(line, sizeof(line), "event: bss %02x:%02x:%02x:%02x:%02x:%02x %u %d ", mac[0], mac[1], mac[2],
                    mac[3], mac[4], mac[5], b.channel, b.dbm);
      std::string text = line + b.security + " ";
      for (const unsigned char c : b.ssid) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02x", c);
        text += hex;
      }
      say(text);
      n++;
    }
    say("event: scan-done " + std::to_string(n));
  }

  void probe() {
    std::vector<uint8_t> f(24, 0);
    f[0] = 0x40;
    std::memset(&f[4], 0xff, 6);
    const uint64_t mine = own;
    if (mine) {
      std::memcpy(&f[10], &mine, 6);
    } else {
      const uint8_t local[6] = {0x02, 0x4e, 0x44, 0x88, 0x22, 0xce};
      std::memcpy(&f[10], local, 6);
    }
    std::memset(&f[16], 0xff, 6);
    f.push_back(0);
    f.push_back(static_cast<uint8_t>(scan.ssid.size()));
    f.insert(f.end(), scan.ssid.begin(), scan.ssid.end());
    f.insert(f.end(), {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c}); /* 6-54 Mb/s */
    transmit(f.data(), f.size(), RtlRate{});
  }

  void note_bss(const Item &item, uint64_t now) {
    const std::vector<uint8_t> &f = item.bytes;
    if (f.size() < 36 || (f[0] != 0x80 && f[0] != 0x50)) return;
    const uint64_t key = pack(&f[16]);
    if (bss.size() >= 256 && !bss.count(key)) return;
    Bss &b = bss[key];
    const uint8_t *ies = f.data() + 36;
    const size_t n = f.size() - 36;
    b.channel = item.channel;
    for (size_t i = 0; i + 2 <= n;) {
      const uint8_t id = ies[i], l = ies[i + 1];
      if (i + 2 + l > n) break;
      if (id == 0) wifi_scan::note_ssid(b.ssid, ies + i + 2, l);
      else if ((id == 3 || id == 61) && l >= 1 && ies[i + 2]) b.channel = ies[i + 2];
      i += 2u + l;
    }
    b.dbm = item.dbm;
    b.security = bss_security(ies, n, static_cast<uint16_t>(f[34] | f[35] << 8));
    b.seen = now;
  }

  /* ---- The thread ---- */

  void handle(Item &item, uint64_t now) {
    switch (item.kind) {
    case Kind::Air:
      note_bss(item, now);
      if (dev) dev->receive(item.bytes.data(), item.bytes.size(), item.dbm, item.channel);
      break;
    case Kind::Ethernet:
      if (sta) sta->on_ethernet(item.bytes.data(), item.bytes.size());
      break;
    case Kind::Scan:
    case Kind::BackgroundScan:
      ask_scan(std::move(item), now);
      break;
    case Kind::Rejoin:
      if (sta) {
        say("event: wifi-stall");
        sta->rejoin("the gateway stopped answering");
      }
      break;
    }
  }

  void run() {
    channel_now = at;
    if (!opt.sta_config.empty()) start_station();
    std::deque<Item> batch;
    while (!stopping) {
      {
        std::unique_lock<std::mutex> lock(inbox_mutex);
        const auto wait = sta || scan.active || scan_waiting ? std::chrono::milliseconds(2)
                                                             : std::chrono::milliseconds(100);
        inbox_cv.wait_for(lock, wait, [this] { return stopping || !inbox.empty(); });
        batch.swap(inbox);
      }
      const uint64_t now = clock_us();
      for (Item &item : batch) {
        handle(item, now);
        RxFrame frame{};
        while (dev && dev->take(frame))
          if (sta->owns(frame)) sta->on_frame(frame);
      }
      batch.clear();
      if (sta) station_tick(now);
      begin_waiting_scan(now);
      schedule(now);
    }
    if (sta) {
      const RtlStation::Stats &s = dev->stats();
      say("station: sent " + std::to_string(s.tx) + " frames, " + std::to_string(s.tx_failed) + " refused, " +
          std::to_string(s.tx_dropped) + " dropped; received " + std::to_string(s.rx) + ", " +
          std::to_string(s.rx_repeat) + " repeats, " + std::to_string(s.rx_bad_mic) + " bad MICs; signal " +
          std::to_string(dev->signal_dbm()) + " dBm");
      sta->stop();
    }
    if (moves)
      say("channel moves: " + std::to_string(moves) + ", " + std::to_string(move_us / moves) + " us on average, " +
          std::to_string(move_us_max) + " at most; AWDL frames skipped meanwhile: " +
          std::to_string(awdl_dropped.load()));
    const std::lock_guard<std::mutex> lock(inbox_mutex);
    if (inbox_dropped) say("station: " + std::to_string(inbox_dropped) + " frames dropped, the station was behind");
  }

  void read_commands() {
    char line[128];
    while (!stopping && std::fgets(line, sizeof(line), stdin)) {
      line[std::strcspn(line, "\r\n")] = 0;
      if (std::strcmp(line, "quit") == 0) {
        if (opt.quit) opt.quit();
        return;
      }
      if (std::strcmp(line, "rejoin") == 0 || std::strncmp(line, "rejoin ", 7) == 0) {
        push({Kind::Rejoin, {}});
        continue;
      }
      std::string text = line, hex;
      if (const size_t space = text.find(' '); space != std::string::npos) {
        hex = text.substr(space + 1);
        text.resize(space);
      }
      if (text != "scan" && text != "scan-bg") continue;
      std::vector<uint8_t> ssid;
      for (size_t i = 0; i + 2 <= hex.size() && ssid.size() < 32; i += 2) {
        if (!std::isxdigit(static_cast<unsigned char>(hex[i])) ||
            !std::isxdigit(static_cast<unsigned char>(hex[i + 1])))
          break;
        ssid.push_back(static_cast<uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
      }
      push({text == "scan" ? Kind::Scan : Kind::BackgroundScan, std::move(ssid)});
    }
  }
};

RtlConcurrent::RtlConcurrent(IRadio &radio, std::mutex &card, Logger_t logger, Options options)
    : _impl(std::make_shared<Impl>(radio, card, std::move(logger), std::move(options))) {}

RtlConcurrent::~RtlConcurrent() { stop(); }

void RtlConcurrent::start() {
  _impl->fine_timer = timeBeginPeriod(1) == TIMERR_NOERROR;
  _impl->worker = std::thread([this] { _impl->run(); });
  /* Blocked in a read of stdin at the end, so it cannot be joined: it keeps
   * what it uses alive itself. */
  std::thread([impl = _impl] { impl->read_commands(); }).detach();
}

void RtlConcurrent::stop() {
  _impl->stopping = true;
  _impl->inbox_cv.notify_all();
  _impl->air_cv.notify_all();
  if (_impl->worker.joinable()) _impl->worker.join();
  if (_impl->tap_reader.joinable()) _impl->tap_reader.join();
  /* The command reader may keep the rest alive; the TAP adapter closes now. */
  _impl->sta.reset();
  _impl->dev.reset();
  if (std::exchange(_impl->fine_timer, false)) timeEndPeriod(1);
}

void RtlConcurrent::received(const Packet &packet) {
  Impl &d = *_impl;
  if (packet.RxAtrib.crc_err) return;
  size_t len = packet.Data.size();
  if (packet.RxAtrib.fcs_present) len = len >= 4 ? len - 4 : 0;
  if (len < 24) return;
  const uint8_t *f = packet.Data.data();
  const uint8_t type = f[0] & 0x0c;
  if (type == 0x08 && !(f[4] & 1) && std::memcmp(f + 16, kAwdlBssid, 6) == 0) d.awdl_data_us = clock_us();
  const uint64_t ap = d.ap;
  bool ours = false;
  if (ap && (type == 0x00 || type == 0x08)) {
    const bool group = (f[4] & 1) != 0;
    ours = pack(f + 10) == ap ? group || pack(f + 4) == d.own : group && pack(f + 16) == ap;
  }
  if (!ours && !(d.scanning && (f[0] == 0x80 || f[0] == 0x50))) return;
  const int dbm = -110 + packet.RxAtrib.rssi[0]; /* as forward_received reads it */
  d.push({Kind::Air, std::vector<uint8_t>(f, f + len), static_cast<int8_t>(std::min(dbm, 0)), d.channel_now});
}

bool RtlConcurrent::may_send(std::span<const uint8_t> message) {
  Impl &d = *_impl;
  if (message.size() < 4) return true;
  const size_t header = message[2] | static_cast<size_t>(message[3]) << 8;
  if (message.size() < header + 24) return true;
  const uint8_t *f = message.data() + header;
  const bool data = (f[0] & 0x0c) == 0x08 && !(f[4] & 1);
  const uint64_t now = clock_us();
  if (data) d.awdl_data_us = now;
  std::unique_lock<std::mutex> lock(d.air_mutex);
  unsigned counter = 0, period = 0;
  if (rtl_slots::frame_sync(f, message.size() - header, counter, period)) d.aw.note(now, counter, period);
  if (!d.away) return true;
  /* Sync and election frames are for this moment; data can wait. */
  if (data && !d.scanning) d.air_cv.wait_for(lock, kAwayWait, [&d] { return d.stopping || !d.away; });
  if (!d.away) return true;
  d.awdl_dropped++;
  return false;
}

bool RtlConcurrent::away() const { return _impl->away; }
