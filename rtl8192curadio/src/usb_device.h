// SPDX-License-Identifier: GPL-2.0-only
/* The adapter over WinUSB: vendor requests for the registers, and queues of
 * overlapped bulk transfers for the frames. */
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winusb.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "chip.h"

namespace rtl8192cu {

/* The device interface the binding script registers for the adapter, the same
 * one nekodrop's own WinUSB package uses. */
inline constexpr GUID kInterfaceGuid = {
    0xf1524fb8, 0xf010, 0x49b1, {0x90, 0x8d, 0xea, 0xae, 0xf1, 0xa5, 0x26, 0x1c}};

class UsbDevice final : public RegisterBus {
public:
  /* Opens the first adapter present with one of `ids` ("vid_0bda&pid_8178").
   * Throws ChipError if there is none or it is in use. */
  explicit UsbDevice(std::span<const std::string> ids);
  ~UsbDevice() override;
  UsbDevice(const UsbDevice &) = delete;
  UsbDevice &operator=(const UsbDevice &) = delete;

  void read(uint16_t address, std::span<uint8_t> data) override;
  void write(uint16_t address, std::span<const uint8_t> data) override;
  void wait_us(unsigned microseconds) override;

  const std::string &path() const { return _path; }
  unsigned bulk_outs() const { return static_cast<unsigned>(_outs.size()); }
  std::string describe() const;

  /* Hands each received transfer to `take` until stop_receiving() or until
   * the adapter is gone, when it returns false. */
  bool receive(const std::function<void(std::span<const uint8_t>)> &take);
  void stop_receiving();

  /* Queues `transfer` on a bulk OUT endpoint, waiting only while the queue
   * is full. Returns false if the adapter does not take it. */
  bool send(unsigned endpoint_index, std::span<const uint8_t> transfer);
  uint64_t send_failures() const { return _send_failures; }

private:
  struct Transfer {
    OVERLAPPED io{};
    std::vector<uint8_t> buffer;
    bool pending = false;
  };
  struct OutQueue {
    uint8_t pipe = 0;
    std::vector<std::unique_ptr<Transfer>> slots;
    size_t next = 0;
    std::mutex mutex;
  };

  void close();
  void control(uint8_t request_type, uint16_t address, uint8_t *data,
               uint16_t length);
  bool collect(OutQueue &queue, Transfer &slot, DWORD wait_ms);
  static std::unique_ptr<Transfer> make_transfer(size_t bytes);

  std::string _path;
  HANDLE _file = INVALID_HANDLE_VALUE;
  WINUSB_INTERFACE_HANDLE _usb = nullptr;
  HANDLE _stop = nullptr;
  uint8_t _in = 0;
  uint16_t _in_packet = 512;
  std::vector<std::unique_ptr<OutQueue>> _outs;
  std::atomic<uint64_t> _send_failures{0};
};

} // namespace rtl8192cu
