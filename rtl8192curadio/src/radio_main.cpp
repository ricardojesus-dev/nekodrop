// SPDX-License-Identifier: GPL-2.0-only
/* The radio daemon for USB adapters of the RTL8192CU family. It serves the
 * radio link of radio_link.h on one 2.4 GHz channel, 20 MHz wide, and can
 * test the adapter on its own. */
#include "chip.h"
#include "firmware_data.h"
#include "frames.h"
#include "usb_device.h"

#include "awdl_policy.h"
#include "pipe_server.h"
#include "rx_ba_reorder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace rtl8192cu;
using Clock = std::chrono::steady_clock;

namespace {

/* ------------------------------------------------------------ output */

std::atomic<bool> g_stop{false};
const Clock::time_point g_start = Clock::now();
FILE *g_log = nullptr;
std::mutex g_print_mutex;

uint64_t now_us() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   Clock::now() - g_start)
                                   .count());
}

void say(const char *format, ...) {
  char text[600];
  va_list args;
  va_start(args, format);
  std::vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  const std::lock_guard<std::mutex> lock(g_print_mutex);
  for (FILE *out : {stdout, g_log}) {
    if (!out) continue;
    std::fprintf(out, "[+%07.3fs] radio: %s\n", now_us() / 1e6, text);
    std::fflush(out);
  }
}

std::string name(const uint8_t *mac) {
  char text[18];
  std::snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
                mac[2], mac[3], mac[4], mac[5]);
  return text;
}

const char *const kRateNames[] = {"1M",  "2M",  "5.5M", "11M",  "6M",   "9M",
                                  "12M", "18M", "24M",  "36M",  "48M",  "54M",
                                  "MCS0", "MCS1", "MCS2", "MCS3", "MCS4", "MCS5",
                                  "MCS6", "MCS7"};
std::string rate_name(uint8_t rate) {
  return rate < std::size(kRateNames) ? kRateNames[rate]
                                      : "MCS" + std::to_string(rate - kRateMcs0);
}

BOOL WINAPI on_console(DWORD) {
  g_stop = true;
  return TRUE;
}

/* ----------------------------------------------------------- options */

struct Options {
  bool info = false;
  uint8_t channel = 0;
  int test_rx = 0, test_tx = 0; /* seconds */
  std::string capture_path, log_path;
  std::string pipe = RADIO_LINK_PIPE_NAME;
  std::vector<std::string> usb_ids = {"vid_0bda&pid_8178"};
  std::optional<uint8_t> data_rate = kRate24M; /* nothing: the client's */
  uint8_t retries = 7;
  uint8_t gain = 0x1e;
  bool block_ack = true;
  bool promiscuous = false;
};

void usage() {
  std::puts(
      "nekodrop-radio-rtl8192cu info\n"
      "nekodrop-radio-rtl8192cu <channel> [options]\n"
      "  --test-rx SECONDS     list what is heard, without a client\n"
      "  --test-tx SECONDS     probe for access points and count the answers\n"
      "  --capture FILE        write every frame to a pcap file\n"
      "  --log FILE            write the output to a file as well\n"
      "  --data-rate RATE      for data frames: client, 24M, MCS7... (24M)\n"
      "  --retries N           of a frame nobody acknowledges (7)\n"
      "  --gain HEX            the receiver's starting gain (1e)\n"
      "  --no-block-ack        decline aggregated frames\n"
      "  --promiscuous         receive frames for other stations too\n"
      "  --usb-id VID:PID      the adapter, instead of 0bda:8178\n"
      "  --pipe NAME           serve on another named pipe");
}

std::optional<Options> parse(int argc, char **argv) {
  Options o;
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const auto value = [&]() -> const char * {
      return i + 1 < argc ? argv[++i] : "";
    };
    if (arg == "info") o.info = true;
    else if (arg == "--test-rx") o.test_rx = std::atoi(value());
    else if (arg == "--test-tx") o.test_tx = std::atoi(value());
    else if (arg == "--capture") o.capture_path = value();
    else if (arg == "--log") o.log_path = value();
    else if (arg == "--pipe") o.pipe = value();
    else if (arg == "--no-block-ack") o.block_ack = false;
    else if (arg == "--promiscuous") o.promiscuous = true;
    else if (arg == "--retries")
      o.retries = static_cast<uint8_t>(std::clamp(std::atoi(value()), 0, 63));
    else if (arg == "--gain")
      o.gain = static_cast<uint8_t>(
          std::clamp(std::strtol(value(), nullptr, 16), 0x17l, 0x3el));
    else if (arg == "--usb-id") {
      unsigned vid = 0, pid = 0;
      if (std::sscanf(value(), "%x:%x", &vid, &pid) != 2) return std::nullopt;
      char id[32];
      std::snprintf(id, sizeof(id), "vid_%04x&pid_%04x", vid & 0xffff, pid & 0xffff);
      o.usb_ids = {id};
    } else if (arg == "--data-rate") {
      const std::string rate = value();
      const auto *found = std::find(std::begin(kRateNames), std::end(kRateNames), rate);
      if (rate == "client") o.data_rate.reset();
      else if (found == std::end(kRateNames)) return std::nullopt;
      else o.data_rate = static_cast<uint8_t>(found - std::begin(kRateNames));
    } else if (arg == "--width" || arg == "--country" || arg == "--sta-config") {
      value(); /* what the service tells every radio; nothing to choose here */
    } else if (arg == "--he80" || arg == "--json-events") {
    } else if (!arg.empty() && arg.find_first_not_of("0123456789") == std::string::npos) {
      const int channel = std::atoi(arg.c_str());
      if (channel < 1 || channel > 13) {
        std::fprintf(stderr, "channel %d is not in this adapter's band\n", channel);
        return std::nullopt;
      }
      o.channel = static_cast<uint8_t>(channel);
    } else {
      std::fprintf(stderr, "unknown option %s\n", arg.c_str());
      return std::nullopt;
    }
  }
  if (!o.info && !o.channel) return std::nullopt;
  return o;
}

/* ----------------------------------------------------------- capture */

class Capture {
public:
  explicit Capture(const std::string &path) {
    if (path.empty()) return;
    _file = std::fopen(path.c_str(), "wb");
    if (!_file) return;
    const uint32_t header[6] = {0xa1b2c3d4, 2 | 4 << 16, 0, 0, 4096, 127};
    std::fwrite(header, sizeof(header), 1, _file);
  }
  ~Capture() {
    if (_file) std::fclose(_file);
  }
  void add(std::span<const uint8_t> message) {
    if (!_file) return;
    const std::lock_guard<std::mutex> lock(_mutex);
    const uint64_t at = now_us();
    const uint32_t size = static_cast<uint32_t>(message.size());
    const uint32_t kept = (std::min)(size, 4096u);
    const uint32_t record[4] = {static_cast<uint32_t>(at / 1000000),
                                static_cast<uint32_t>(at % 1000000), kept, size};
    std::fwrite(record, sizeof(record), 1, _file);
    std::fwrite(message.data(), 1, kept, _file);
  }
  bool on() const { return _file != nullptr; }

private:
  FILE *_file = nullptr;
  std::mutex _mutex;
};

/* --------------------------------------------------------- the radio */

/* The adapter, started, with its receive thread. */
class Radio {
public:
  using Take = std::function<void(const Received &)>;

  explicit Radio(const Options &options)
      : _options(options), _usb(options.usb_ids), _capture(options.capture_path),
        _chip(_usb, _usb.bulk_outs(), [](const std::string &text) {
          say("%s", text.c_str());
        }) {}

  ~Radio() { stop(); }

  UsbDevice &usb() { return _usb; }
  Chip &chip() { return _chip; }

  void start(Take take) {
    const ChipInfo &info = _chip.identify();
    say("%s, cut %c, %s, %uT%uR, %s", info.name.c_str(), 'A' + info.cut,
        info.umc ? "UMC" : "TSMC", info.tx_paths, info.rx_paths,
        _usb.describe().c_str());
    std::span<const uint8_t> firmware;
    switch (_chip.firmware_kind()) {
    case Chip::FirmwareKind::Tsmc: firmware = kFirmwareTsmc; break;
    case Chip::FirmwareKind::UmcA: firmware = kFirmwareUmcA; break;
    case Chip::FirmwareKind::UmcB: firmware = kFirmwareUmcB; break;
    }
    _chip.start(_options.channel, firmware);
    _chip.set_gain(_options.gain);
    _running = true;
    _receiver = std::thread([this, take = std::move(take)] {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
      const bool alive = _usb.receive([&](std::span<const uint8_t> transfer) {
        _transfers++;
        const bool whole = parse_transfer(transfer, [&](const Received &r) {
          if (_capture.on() && !r.damaged) {
            client_message(r, _message);
            _capture.add(_message);
          }
          take(r);
        });
        if (!whole) _malformed++;
      });
      if (!alive) {
        say("the USB adapter is gone");
        _lost = true;
        g_stop = true;
      }
    });
  }

  void stop() {
    if (!_running) return;
    _running = false;
    if (!_lost) {
      try {
        _chip.stop();
      } catch (const ChipError &error) {
        say("while stopping: %s", error.what());
      }
    }
    _usb.stop_receiving();
    if (_receiver.joinable()) _receiver.join();
  }

  bool send(std::span<const uint8_t> frame, const SendOptions &options) {
    const Queue queue = is_data(frame) ? Queue::Data : Queue::Management;
    std::vector<uint8_t> transfer;
    build_transfer(frame, queue, options, transfer);
    if (_capture.on()) {
      std::vector<uint8_t> message(8, 0);
      message[2] = 8;
      message.insert(message.end(), frame.begin(), frame.end());
      _capture.add(message);
    }
    return _usb.send(_chip.endpoint_index(queue), transfer);
  }

  bool lost() const { return _lost; }
  uint64_t transfers() const { return _transfers; }
  uint64_t malformed() const { return _malformed; }

private:
  const Options &_options;
  UsbDevice _usb;
  Capture _capture;
  Chip _chip;
  std::thread _receiver;
  std::vector<uint8_t> _message; /* receive thread only */
  std::atomic<uint64_t> _transfers{0}, _malformed{0};
  std::atomic<bool> _lost{false};
  bool _running = false;
};

/* ------------------------------------------------------------- tests */

struct Heard {
  uint64_t frames = 0, awdl = 0, beacons = 0, answers = 0;
  int best = -127;
  std::map<uint8_t, uint64_t> rates;
  std::string note;
};

/* A beacon's or probe response's network name and channel. */
std::string network_of(std::span<const uint8_t> f) {
  std::string ssid = "?", channel = "?";
  for (size_t at = 36; at + 2 <= f.size() && at + 2 + f[at + 1] <= f.size();
       at += 2 + f[at + 1]) {
    if (f[at] == 0) {
      ssid.clear();
      for (size_t i = 0; i < f[at + 1]; i++) {
        const char c = static_cast<char>(f[at + 2 + i]);
        ssid += c >= ' ' && c <= '~' ? c : '.';
      }
    } else if (f[at] == 3 && f[at + 1] == 1) {
      channel = std::to_string(f[at + 2]);
    }
  }
  return "\"" + ssid + "\" on channel " + channel;
}

void report(const std::map<Mac, Heard> &heard) {
  std::vector<std::pair<Mac, Heard>> list(heard.begin(), heard.end());
  std::sort(list.begin(), list.end(), [](const auto &a, const auto &b) {
    return std::tie(a.second.awdl, a.second.frames) >
           std::tie(b.second.awdl, b.second.frames);
  });
  size_t shown = 0;
  for (const auto &[mac, h] : list) {
    if (++shown > 25) break;
    std::string rates;
    for (const auto &[rate, count] : h.rates)
      rates += " " + rate_name(rate) + ":" + std::to_string(count);
    say("  %s %4d dBm %6llu frames, %llu AWDL, %llu beacons;%s %s",
        name(mac.data()).c_str(), h.best, h.frames, h.awdl, h.beacons, rates.c_str(),
        h.note.c_str());
  }
  if (list.size() > shown) say("  and %zu more", list.size() - shown + 1);
}

int test_rx(Radio &radio, const Options &options) {
  std::mutex mutex;
  std::map<Mac, Heard> heard;
  uint64_t frames = 0, damaged = 0, from_awdl = 0;
  radio.start([&](const Received &r) {
    const std::lock_guard<std::mutex> lock(mutex);
    frames++;
    if (r.damaged) {
      damaged++;
      return;
    }
    if (r.frame.size() < 16) return;
    Mac from;
    std::copy_n(r.frame.begin() + 10, 6, from.begin());
    Heard &h = heard[from];
    h.frames++;
    h.best = (std::max)(h.best, static_cast<int>(r.dbm));
    h.rates[r.rate]++;
    if (r.frame[0] == 0x80) {
      h.beacons++;
      if (h.note.empty()) h.note = network_of(r.frame);
    }
    if (is_awdl_action(r.frame)) {
      h.awdl++;
      from_awdl++;
      uint8_t sequence[16];
      if (awdl::peer_sequence(r.frame.data(), r.frame.size(), sequence)) {
        h.note = "channels";
        for (const uint8_t ch : sequence) h.note += " " + std::to_string(ch);
      }
    }
  });
  say("listening on channel %u for %d s", options.channel, options.test_rx);
  for (int second = 1; second <= options.test_rx && !g_stop; second++) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const std::lock_guard<std::mutex> lock(mutex);
    if (second % 5 == 0 || second == 1)
      say("%3d s: %llu frames (%llu damaged), %llu AWDL, %zu stations, "
          "%llu USB transfers, %llu malformed",
          second, frames, damaged, from_awdl, heard.size(), radio.transfers(),
          radio.malformed());
  }
  radio.stop();
  report(heard);
  return frames ? 0 : 3;
}

/* A probe request for any network, `padding` bytes longer than needed. */
std::vector<uint8_t> probe_request(const Mac &own, const Mac &to, uint16_t sequence,
                                   size_t padding) {
  std::vector<uint8_t> f(24, 0);
  f[0] = 0x40;
  std::copy(to.begin(), to.end(), f.begin() + 4);
  std::copy(own.begin(), own.end(), f.begin() + 10);
  std::copy(to.begin(), to.end(), f.begin() + 16);
  store16(&f[22], static_cast<uint32_t>(sequence & 0xfff) << 4);
  const uint8_t body[] = {0x00, 0x00, 0x01, 0x08, 0x02, 0x04, 0x0b, 0x16,
                          0x0c, 0x12, 0x18, 0x24, 0x32, 0x04, 0x30, 0x48,
                          0x60, 0x6c};
  f.insert(f.end(), std::begin(body), std::end(body));
  while (padding >= 6) { /* vendor elements that mean nothing */
    const size_t size = (std::min)(padding, size_t{200});
    f.push_back(0xdd);
    f.push_back(static_cast<uint8_t>(size - 2));
    f.insert(f.end(), {0x02, 0x00, 0x00});
    f.insert(f.end(), size - 5, 0x00);
    padding -= size;
  }
  return f;
}

int test_tx(Radio &radio, const Options &options) {
  static constexpr Mac kEveryone = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  struct Way {
    const char *text;
    uint8_t rate;
    size_t frame_bytes; /* 0: as short as it is */
    uint64_t sent = 0, direct = 0, acks = 0, answers = 0;
  };
  /* 480 bytes make a transfer of exactly one USB packet. */
  Way ways[] = {{"1M", kRate1M, 0},
                {"6M", kRate6M, 0},
                {"6M, 472 bytes", kRate6M, 472},
                {"6M, 480 bytes", kRate6M, 480},
                {"24M", kRate24M, 0},
                {"MCS4", kRateMcs0 + 4, 0}};
  std::mutex mutex;
  std::map<Mac, Heard> heard;
  std::atomic<size_t> way{0};
  uint64_t for_us = 0, repeats = 0, acks = 0;
  Mac own{};
  Mac strongest = kEveryone;
  int strongest_dbm = -127;
  radio.start([&](const Received &r) {
    if (r.damaged || r.frame.size() < 10) return;
    const std::lock_guard<std::mutex> lock(mutex);
    if (!std::equal(own.begin(), own.end(), r.frame.begin() + 4)) return;
    if (r.frame[0] == 0xd4) {
      acks++;
      ways[way].acks++;
      return;
    }
    if (r.frame.size() < 36) return;
    for_us++;
    if (r.frame[1] & 0x08) repeats++;
    if (r.frame[0] != 0x50) return;
    ways[way].answers++;
    Mac from;
    std::copy_n(r.frame.begin() + 10, 6, from.begin());
    Heard &h = heard[from];
    h.frames++;
    h.best = (std::max)(h.best, static_cast<int>(r.dbm));
    h.rates[r.rate]++;
    if (h.note.empty()) h.note = network_of(r.frame);
    if (r.dbm > strongest_dbm) {
      strongest_dbm = r.dbm;
      strongest = from;
    }
  });
  {
    const std::lock_guard<std::mutex> lock(mutex);
    own = radio.chip().info().address;
  }
  radio.chip().set_identity(own, kEveryone);
  radio.chip().receive_acknowledgements();
  say("probing on channel %u for %d s", options.channel, options.test_tx);

  uint16_t sequence = 0;
  uint64_t refused = 0, direct = 0;
  const auto until = Clock::now() + std::chrono::seconds(options.test_tx);
  for (size_t turn = 0; Clock::now() < until && !g_stop; turn++) {
    way = turn / 4 % std::size(ways);
    Way &w = ways[way];
    Mac to = kEveryone;
    if (turn % 2) { /* every other one to one station, which acknowledges */
      const std::lock_guard<std::mutex> lock(mutex);
      to = strongest;
    }
    const auto frame =
        probe_request(own, to, sequence++, w.frame_bytes ? w.frame_bytes - 42 : 0);
    SendOptions send;
    send.rate = w.rate;
    send.retries = options.retries;
    if (radio.send(frame, send)) {
      w.sent++;
      w.direct += to != kEveryone;
      direct += to != kEveryone;
    } else {
      refused++;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  radio.stop();
  for (const Way &w : ways)
    say("  %-14s %llu sent, %llu answers; %llu of %llu to one station acknowledged",
        w.text, w.sent, w.answers, w.acks, w.direct);
  say("%llu frames for us, %llu%% of them repeats; %llu acknowledgements heard for "
      "%llu frames to one station; %llu refused, %llu failed on USB",
      for_us, for_us ? repeats * 100 / for_us : 0, acks, direct, refused,
      radio.usb().send_failures());
  report(heard);
  return for_us ? 0 : 3;
}

/* ----------------------------------------------------------- serving */

class Service {
public:
  Service(Radio &radio, const Options &options)
      : _radio(radio), _options(options),
        _pipe(options.pipe, [] { return g_stop.load(); }, false) {}

  int run() {
    if (!_pipe.valid()) {
      say("bring-up failed: the pipe is taken; another radio is running");
      return 2;
    }
    _radio.start([this](const Received &r) { received(r); });
    if (_options.promiscuous) _promiscuous = true;
    std::thread housekeeping([this] { keep_house(); });
    say("ready on channel %u, waiting for a client", _options.channel);
    bool served = false;
    while (!g_stop && !served) {
      if (!_pipe.wait_for_client()) break;
      served = serve();
      _pipe.drop_client();
    }
    g_stop = true;
    housekeeping.join();
    _radio.stop();
    return _radio.lost() ? 4 : 0;
  }

private:
  /* ---- receive thread */

  void deliver(const uint8_t *frame, size_t length, int8_t dbm) {
    uint8_t header[kClientHeaderBytes]{};
    header[2] = kClientHeaderBytes;
    store32(&header[4], 1u << 1 | 1u << 5);
    header[9] = static_cast<uint8_t>(dbm);
    _pipe.queue_rx(header, {frame, length});
  }

  void received(const Received &r) {
    _rx++;
    if (r.damaged) return;
    const auto f = r.frame;
    if (f.size() < 16) return;
    const std::lock_guard<std::mutex> lock(_mutex);
    const auto pass = [this](const uint8_t *frame, size_t length, uint8_t, int8_t dbm) {
      deliver(frame, length, dbm);
    };
    const bool for_us = _own && std::equal(_own->begin(), _own->end(), f.begin() + 4);
    if (for_us) {
      if (f[0] == 0x84) _reorder.on_bar(f.data(), f.size(), now_us(), pass);
      if (is_data(f)) {
        _to_us++;
        if (f[1] & 0x08) _to_us_repeats++;
        if (r.aggregated) _aggregated++;
        _rates[r.rate < _rates.size() ? r.rate : 0]++;
      }
    }
    if (f.size() < kHeaderBytes) return;
    if (is_awdl_action(f)) {
      _awdl++;
      note_sequence(f);
    }
    if (for_us) block_ack(f, pass);
    if (_bssid && !std::equal(_bssid->begin(), _bssid->end(), f.begin() + 16)) return;
    if (!for_us || !_reorder.process(f.data(), f.size(), _options.channel, r.dbm,
                                     now_us(), pass))
      deliver(f.data(), f.size(), r.dbm);
    _pipe.flush_send();
  }

  template <typename Pass> void block_ack(std::span<const uint8_t> f, Pass &&pass) {
    awdl::AddbaRequest request;
    bool peer_was_sender = false;
    uint8_t tid = 0;
    if (awdl::parse_addba_request(f.data(), f.size(), _own->data(), &request)) {
      const bool accept = _options.block_ack && request.immediate;
      uint8_t answer[awdl::kAddbaResponseLength];
      awdl::build_addba_response(answer, request, _own->data(),
                                 static_cast<uint16_t>(_sequence++ & 0xfff), false,
                                 accept ? 0 : awdl::kAddbaDeclined);
      SendOptions send;
      send.retries = _options.retries;
      _radio.send(answer, send);
      if (accept)
        _reorder.on_addba(request.peer, request.tid, request.ssn, request.window,
                          now_us(), pass);
      _agreements++;
    } else if (awdl::parse_delba(f.data(), f.size(), _own->data(), &peer_was_sender,
                                 &tid) &&
               peer_was_sender) {
      _reorder.on_delba(f.data() + 10, tid, pass);
    }
  }

  void note_sequence(std::span<const uint8_t> f) {
    uint8_t sequence[16];
    if (_sequences_told >= 20 ||
        !awdl::peer_sequence(f.data(), f.size(), sequence) ||
        std::memcmp(sequence, _last_sequence, sizeof(sequence)) == 0)
      return;
    std::memcpy(_last_sequence, sequence, sizeof(sequence));
    _sequences_told++;
    std::string text;
    for (const uint8_t ch : sequence) text += " " + std::to_string(ch);
    say("peer sequence%s", text.c_str());
  }

  /* ---- a thread of its own */

  void keep_house() {
    auto next_report = Clock::now() + std::chrono::seconds(10);
    uint64_t told_rx = 0, told_tx = 0;
    while (!g_stop) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      {
        const std::lock_guard<std::mutex> lock(_mutex);
        _reorder.flush_expired(now_us(), [this](const uint8_t *frame, size_t length,
                                                uint8_t, int8_t dbm) {
          deliver(frame, length, dbm);
        });
      }
      _pipe.flush_send();
      if (Clock::now() < next_report) continue;
      next_report += std::chrono::seconds(10);
      if (_rx != told_rx)
        say("rx: %llu frames, %llu addressed to us, %llu AWDL action frames", _rx.load(),
            _to_us.load(), _awdl.load());
      if (_tx != told_tx) {
        const uint64_t failed = _tx_refused + _radio.usb().send_failures();
        say("tx: %llu submitted, %llu done, %llu failed", _tx.load(),
            _tx - (std::min)(failed, _tx.load()), failed);
      }
      told_rx = _rx;
      told_tx = _tx;
    }
  }

  /* ---- the main thread */

  void adopt_identity() {
    Mac own{}, bssid{};
    {
      const std::lock_guard<std::mutex> lock(_mutex);
      if (!_own) return;
      own = *_own;
      if (_bssid) bssid = *_bssid;
    }
    _radio.chip().set_identity(own, bssid);
    _radio.chip().set_promiscuous(_promiscuous);
    say("acknowledging for %s", name(own.data()).c_str());
  }

  /* Serves client messages until the client leaves or the daemon stops.
   * Returns false for a client that sent nothing, such as a probe for the
   * pipe. */
  bool serve() {
    if (!_pipe.send_hello({RADIO_LINK_VERSION, _options.channel, 20, {}})) return false;
    std::vector<uint8_t> payload;
    radio_link_header header{};
    uint64_t messages = 0, to_one = 0;
    while (!g_stop && _pipe.read_exact(&header, sizeof(header))) {
      if (header.length > RADIO_LINK_MAX_PAYLOAD) {
        say("the client sent an oversized message (%u bytes)", header.length);
        break;
      }
      payload.resize(header.length);
      if (header.length && !_pipe.read_exact(payload.data(), header.length)) break;
      if (!messages++) say("client connected");

      const bool is_address = payload.size() == sizeof(Mac);
      if (header.type == RADIO_LINK_TX) {
        to_one += transmit(payload);
      } else if (is_address && (header.type == RADIO_LINK_SET_BSSID_FILTER ||
                                header.type == RADIO_LINK_SET_ADDRESS)) {
        Mac mac;
        std::copy(payload.begin(), payload.end(), mac.begin());
        const bool none = mac == Mac{};
        {
          const std::lock_guard<std::mutex> lock(_mutex);
          auto &which = header.type == RADIO_LINK_SET_ADDRESS ? _own : _bssid;
          if (none) which.reset();
          else which = mac;
        }
        adopt_identity();
      } else if (header.type == RADIO_LINK_SET_CHANNEL && payload.size() == 1 &&
                 payload[0] != _options.channel) {
        say("staying on channel %u, change to %u ignored", _options.channel, payload[0]);
      }
    }
    if (!messages) return false;
    const uint64_t to_us = _to_us;
    say("client gone; sent %llu frames (%llu to a single station), %llu failed; "
        "received %llu data frames for it, %llu%% of them repeats, %llu in aggregates; "
        "answered %llu block-ack requests",
        _tx.load(), to_one, _tx_refused + _radio.usb().send_failures(), to_us,
        to_us ? _to_us_repeats * 100 / to_us : 0, _aggregated.load(),
        _agreements.load());
    const std::lock_guard<std::mutex> lock(_mutex);
    std::string rates;
    for (size_t i = 0; i < _rates.size(); i++)
      if (_rates[i])
        rates += " " + rate_name(static_cast<uint8_t>(i)) + ":" + std::to_string(_rates[i]);
    say("data frames came at%s; %llu waited for an earlier one, %llu were duplicates, "
        "%llu waits ran out",
        rates.c_str(), _reorder.reordered(), _reorder.duplicates(), _reorder.timeouts());
    return true;
  }

  /* Returns whether the frame was for a single station. */
  bool transmit(std::span<const uint8_t> message) {
    const auto wanted = parse_client(message);
    if (!wanted) {
      _tx_refused++;
      return false;
    }
    const bool one = !(wanted->frame[4] & 1);
    SendOptions send;
    send.retries = _options.retries;
    send.rate = wanted->rate.value_or(kRate6M);
    if (one && is_data(wanted->frame) && _options.data_rate)
      send.rate = *_options.data_rate;
    _tx++;
    if (!_radio.send(wanted->frame, send)) _tx_refused++;
    return one;
  }

  Radio &_radio;
  const Options &_options;
  PipeServer _pipe;
  bool _promiscuous = false;

  std::mutex _mutex; /* for what follows */
  std::optional<Mac> _own, _bssid;
  mtk::RxBaReorder _reorder;
  uint8_t _last_sequence[16]{};
  unsigned _sequences_told = 0;
  std::array<uint64_t, 28> _rates{};
  uint32_t _sequence = 0;

  std::atomic<uint64_t> _rx{0}, _awdl{0}, _to_us{0}, _to_us_repeats{0}, _aggregated{0},
      _agreements{0}, _tx{0}, _tx_refused{0};
};

int show_info(const Options &options) {
  UsbDevice usb(options.usb_ids);
  Chip chip(usb, usb.bulk_outs(), [](const std::string &text) { say("%s", text.c_str()); });
  const ChipInfo &info = chip.identify();
  say("%s, cut %c, %s, %uT%uR", info.name.c_str(), 'A' + info.cut,
      info.umc ? "UMC" : "TSMC", info.tx_paths, info.rx_paths);
  say("%s; queues%s%s%s", usb.describe().c_str(), info.queue_high ? " high" : "",
      info.queue_normal ? " normal" : "", info.queue_low ? " low" : "");
  say("address %s", name(info.address.data()).c_str());
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  const auto options = parse(argc, argv);
  if (!options) {
    usage();
    return 64;
  }
  if (!options->log_path.empty()) g_log = std::fopen(options->log_path.c_str(), "w");
  SetConsoleCtrlHandler(on_console, TRUE);
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
  try {
    if (options->info) return show_info(*options);
    Radio radio(*options);
    if (options->test_rx) return test_rx(radio, *options);
    if (options->test_tx) return test_tx(radio, *options);
    /* The service asks for an orderly end with a line on stdin. */
    std::thread([] {
      char line[256];
      while (std::fgets(line, sizeof(line), stdin))
        if (std::strncmp(line, "quit", 4) == 0) {
          g_stop = true;
          return;
        }
    }).detach();
    return Service(radio, *options).run();
  } catch (const std::exception &error) {
    say("bring-up failed: %s", error.what());
    return 1;
  }
}
