#pragma once

/* StationPort1 - a second station identity, on the MAC's port 1, beside the
 * one StationArm keeps on port 0 (Jaguar3, RTL8822C).
 *
 * nekodrop runs two links on one card: AWDL's address is port 0's, and the
 * Wi-Fi station's is this one, so the MAC acknowledges frames to both. The
 * registers are Linux rtw88's rtw_vif_port[1] (rtw88/mac80211.c):
 *   0x0700      MACID1 (6 bytes)
 *   0x0708      BSSID1 (6 bytes)
 *   0x0102[3:2] net_type of port 1 (REG_CR bits 19:18), 2 = Infra
 * Port 0's net_type shares that last byte: the caller holds the register lock
 * StationArm is called under, and neither touches the other's bits.
 *
 * Verified by readback like StationArm. Clear leaves the port without a link
 * and its addresses zero, which is how bring-up leaves it. */

#include <cstdint>

#include "AckResponder.h"
#include "IRadio.h"
#include "logger.h"

namespace devourer {

class StationPort1 {
public:
  bool armed() const { return _armed; }

  bool arm(RtlAdapter &dev, const MacAddr &own, const MacAddr &bssid,
           const Logger_t &log) {
    if (!ack::station_args_ok(own.data(), bssid.data())) {
      log->error("Jaguar3: second station identity refused: own and BSSID "
                 "must both be unicast, non-zero and different");
      return false;
    }
    _armed = true; /* from the first write on, there is something to undo */
    if (write(dev, own.data(), bssid.data(), kInfra)) {
      log->info("Jaguar3: second station identity armed on port 1");
      return true;
    }
    log->error("Jaguar3: second station identity did not read back");
    (void)clear(dev, log);
    return false;
  }

  bool clear(RtlAdapter &dev, const Logger_t &log) {
    if (!_armed) return true;
    static constexpr uint8_t kNone[6] = {};
    if (!write(dev, kNone, kNone, 0)) {
      log->error("Jaguar3: second station identity clear did not verify");
      return false;
    }
    _armed = false;
    return true;
  }

private:
  static constexpr uint16_t kMacId = 0x0700, kBssid = 0x0708, kNetType = 0x0102;
  static constexpr uint8_t kMask = 0x0c, kInfra = 0x08;

  /* The link is closed while the addresses change, so the port never answers
   * for half of one. Returns what reads back, not what the writes said. */
  static bool write(RtlAdapter &dev, const uint8_t own[6],
                    const uint8_t bssid[6], uint8_t net_type) noexcept {
    try {
      const auto link = [&dev](uint8_t bits) {
        const uint8_t now = dev.rtw_read8(kNetType);
        return dev.rtw_write8(kNetType,
                              static_cast<uint8_t>((now & ~kMask) | bits));
      };
      if (!link(0)) return false;
      dev.rtw_write<uint32_t>(kMacId, ack::macid_lo(own));
      dev.rtw_write16(kMacId + 4, ack::macid_hi(own));
      dev.rtw_write<uint32_t>(kBssid, ack::macid_lo(bssid));
      dev.rtw_write16(kBssid + 4, ack::macid_hi(bssid));
      const bool addresses =
          dev.rtw_read<uint32_t>(kMacId) == ack::macid_lo(own) &&
          dev.rtw_read16(kMacId + 4) == ack::macid_hi(own) &&
          dev.rtw_read<uint32_t>(kBssid) == ack::macid_lo(bssid) &&
          dev.rtw_read16(kBssid + 4) == ack::macid_hi(bssid);
      if (!addresses) return false;
      link(net_type);
      return (dev.rtw_read8(kNetType) & kMask) == net_type;
    } catch (...) {
      return false;
    }
  }

  bool _armed = false;
};

} /* namespace devourer */
