// SPDX-License-Identifier: GPL-2.0-only
/* Concurrent mode on the RTL8822CE: a Wi-Fi station beside the AWDL relay of
 * winawdl's radio (radio/winawdl_radio.cpp). One thread runs the station, the
 * channel scheduler and the scans; the relay's threads hand it frames.
 *
 * With the router on AWDL's channel the card never moves. Otherwise it goes
 * back and forth between the two (rtl_slots.h).
 *
 * Kept free of radiocommon's headers: some share a name with winawdl's. */
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>

#include "IRadio.h"
#include "RxPacket.h"
#include "logger.h"

class RtlConcurrent {
public:
  struct Options {
    std::string sta_config; /* empty: scans only, no station */
    uint8_t channel = 0;    /* AWDL's */
    uint8_t width_mhz = 20;
    std::function<void()> tell_card; /* rings the doorbell for queued frames */
    std::function<void()> quit;      /* the service asked the radio to stop */
  };
  /* `card` guards every use of the radio by the caller too. */
  RtlConcurrent(IRadio &radio, std::mutex &card, Logger_t logger, Options options);
  ~RtlConcurrent();
  RtlConcurrent(const RtlConcurrent &) = delete;
  RtlConcurrent &operator=(const RtlConcurrent &) = delete;

  void start();
  void stop();

  /* Receive thread: every frame, before the relay looks at it. */
  void received(const Packet &packet);
  /* Relay thread, without `card`: whether to send this frame of awdld's
   * (radiotap header first) now. Waits for AWDL's channel with a data frame. */
  bool may_send(std::span<const uint8_t> message);
  /* Under `card`: the radio is on another channel than AWDL's. */
  bool away() const;

private:
  struct Impl;
  std::shared_ptr<Impl> _impl;
};

/* Removes the file: it holds the Wi-Fi password. */
void discard_station_config(const std::string &path);
