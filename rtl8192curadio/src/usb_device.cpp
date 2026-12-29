// SPDX-License-Identifier: GPL-2.0-only
#include "usb_device.h"

#include <setupapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>

namespace rtl8192cu {
namespace {

constexpr UCHAR kRequest = 0x05;
constexpr UCHAR kReadType = 0xc0, kWriteType = 0x40;
constexpr ULONG kControlTimeoutMs = 500;
constexpr ULONG kSendTimeoutMs = 1000;
constexpr size_t kReceiveSlots = 32;
constexpr size_t kReceiveBytes = 16384;
constexpr size_t kSendSlots = 64;

std::string error_text(const char *what, DWORD error) {
  char line[160];
  std::snprintf(line, sizeof(line), "%s (error %lu)", what, error);
  return line;
}

std::vector<std::string> interface_paths() {
  std::vector<std::string> out;
  HDEVINFO set = SetupDiGetClassDevsA(&kInterfaceGuid, nullptr, nullptr,
                                      DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return out;
  SP_DEVICE_INTERFACE_DATA item{};
  item.cbSize = sizeof(item);
  for (DWORD i = 0;
       SetupDiEnumDeviceInterfaces(set, nullptr, &kInterfaceGuid, i, &item); i++) {
    DWORD bytes = 0;
    SetupDiGetDeviceInterfaceDetailA(set, &item, nullptr, 0, &bytes, nullptr);
    if (bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A)) continue;
    std::vector<uint8_t> buffer(bytes);
    auto *detail =
        reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(buffer.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
    if (SetupDiGetDeviceInterfaceDetailA(set, &item, detail, bytes, nullptr,
                                         nullptr))
      out.emplace_back(detail->DevicePath);
  }
  SetupDiDestroyDeviceInfoList(set);
  return out;
}

std::string lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

} // namespace

std::unique_ptr<UsbDevice::Transfer> UsbDevice::make_transfer(size_t bytes) {
  auto transfer = std::make_unique<Transfer>();
  transfer->buffer.resize(bytes);
  transfer->io.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  return transfer;
}

UsbDevice::UsbDevice(std::span<const std::string> ids) {
  for (const std::string &path : interface_paths()) {
    const std::string name = lower(path);
    if (std::any_of(ids.begin(), ids.end(), [&](const std::string &id) {
          return name.find(id) != std::string::npos;
        })) {
      _path = path;
      break;
    }
  }
  if (_path.empty())
    throw ChipError("the USB adapter is not plugged in, or it is not on WinUSB");

  _file = CreateFileA(_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
  if (_file == INVALID_HANDLE_VALUE)
    throw ChipError(error_text("the USB adapter cannot be opened", GetLastError()));
  if (!WinUsb_Initialize(_file, &_usb)) {
    const DWORD error = GetLastError();
    close();
    throw ChipError(error_text("WinUSB does not take the adapter", error));
  }
  ULONG timeout = kControlTimeoutMs;
  WinUsb_SetPipePolicy(_usb, 0, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
  UCHAR off = FALSE, on = TRUE;
  WinUsb_SetPowerPolicy(_usb, AUTO_SUSPEND, sizeof(off), &off);

  USB_INTERFACE_DESCRIPTOR description{};
  WinUsb_QueryInterfaceSettings(_usb, 0, &description);
  for (UCHAR i = 0; i < description.bNumEndpoints; i++) {
    WINUSB_PIPE_INFORMATION pipe{};
    if (!WinUsb_QueryPipe(_usb, 0, i, &pipe) || pipe.PipeType != UsbdPipeTypeBulk)
      continue;
    if (USB_ENDPOINT_DIRECTION_IN(pipe.PipeId)) {
      if (_in) continue;
      _in = pipe.PipeId;
      _in_packet = pipe.MaximumPacketSize;
      WinUsb_SetPipePolicy(_usb, _in, RAW_IO, sizeof(on), &on);
    } else {
      auto queue = std::make_unique<OutQueue>();
      queue->pipe = pipe.PipeId;
      for (size_t n = 0; n < kSendSlots; n++)
        queue->slots.push_back(make_transfer(0));
      timeout = kSendTimeoutMs;
      WinUsb_SetPipePolicy(_usb, pipe.PipeId, PIPE_TRANSFER_TIMEOUT,
                           sizeof(timeout), &timeout);
      _outs.push_back(std::move(queue));
    }
  }
  _stop = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  if (!_in || _outs.empty()) {
    close();
    throw ChipError("the USB adapter does not have the endpoints of this chip");
  }
}

void UsbDevice::close() {
  if (_usb) {
    for (auto &queue : _outs) {
      WinUsb_AbortPipe(_usb, queue->pipe);
      for (auto &slot : queue->slots) {
        collect(*queue, *slot, INFINITE);
        CloseHandle(slot->io.hEvent);
      }
    }
    WinUsb_Free(_usb);
  }
  _outs.clear();
  _usb = nullptr;
  if (_file != INVALID_HANDLE_VALUE) CloseHandle(_file);
  _file = INVALID_HANDLE_VALUE;
  if (_stop) CloseHandle(_stop);
  _stop = nullptr;
}

UsbDevice::~UsbDevice() { close(); }

std::string UsbDevice::describe() const {
  char line[160];
  int at = std::snprintf(line, sizeof(line), "bulk IN %02x (%u bytes), bulk OUT", _in,
                         _in_packet);
  for (const auto &queue : _outs)
    at += std::snprintf(line + at, sizeof(line) - at, " %02x", queue->pipe);
  return line;
}

void UsbDevice::control(uint8_t request_type, uint16_t address, uint8_t *data,
                        uint16_t length) {
  WINUSB_SETUP_PACKET setup{};
  setup.RequestType = request_type;
  setup.Request = kRequest;
  setup.Value = address;
  setup.Length = length;
  DWORD error = 0;
  for (int attempt = 0; attempt < 3; attempt++) {
    ULONG moved = 0;
    if (WinUsb_ControlTransfer(_usb, setup, data, length, &moved, nullptr) &&
        moved == length)
      return;
    error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_SUCH_DEVICE ||
        error == ERROR_DEVICE_NOT_CONNECTED || error == ERROR_BAD_COMMAND)
      break;
  }
  char what[80];
  std::snprintf(what, sizeof(what), "register %04x cannot be %s", address,
                request_type == kReadType ? "read" : "written");
  throw ChipError(error_text(what, error));
}

void UsbDevice::read(uint16_t address, std::span<uint8_t> data) {
  control(kReadType, address, data.data(), static_cast<uint16_t>(data.size()));
}

void UsbDevice::write(uint16_t address, std::span<const uint8_t> data) {
  std::array<uint8_t, 256> copy;
  if (data.size() > copy.size()) throw ChipError("a register write is too long");
  std::copy(data.begin(), data.end(), copy.begin());
  control(kWriteType, address, copy.data(), static_cast<uint16_t>(data.size()));
}

void UsbDevice::wait_us(unsigned microseconds) {
  if (microseconds >= 2000) {
    Sleep(microseconds / 1000 + 1);
    return;
  }
  static const int64_t frequency = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const int64_t until = now.QuadPart + frequency * microseconds / 1000000 + 1;
  while (now.QuadPart < until) {
    YieldProcessor();
    QueryPerformanceCounter(&now);
  }
}

bool UsbDevice::receive(
    const std::function<void(std::span<const uint8_t>)> &take) {
  std::vector<std::unique_ptr<Transfer>> slots;
  for (size_t i = 0; i < kReceiveSlots; i++)
    slots.push_back(make_transfer(kReceiveBytes));
  const auto submit = [this](Transfer &slot) {
    ResetEvent(slot.io.hEvent);
    slot.pending =
        WinUsb_ReadPipe(_usb, _in, slot.buffer.data(),
                        static_cast<ULONG>(slot.buffer.size()), nullptr, &slot.io) ||
        GetLastError() == ERROR_IO_PENDING;
    return slot.pending;
  };
  bool alive = true;
  for (auto &slot : slots) alive = submit(*slot) && alive;

  /* The transfers end in the order they were queued. */
  unsigned failures = 0;
  for (size_t next = 0; alive; next = (next + 1) % slots.size()) {
    Transfer &slot = *slots[next];
    const HANDLE events[] = {slot.io.hEvent, _stop};
    if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) break;
    ULONG moved = 0;
    slot.pending = false;
    if (WinUsb_GetOverlappedResult(_usb, &slot.io, &moved, FALSE)) {
      failures = 0;
      if (moved) take({slot.buffer.data(), moved});
    } else {
      const DWORD error = GetLastError();
      if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_SUCH_DEVICE ||
          error == ERROR_DEVICE_NOT_CONNECTED || error == ERROR_BAD_COMMAND ||
          ++failures > 3 * kReceiveSlots)
        alive = false;
      else if (error != ERROR_OPERATION_ABORTED)
        WinUsb_ResetPipe(_usb, _in);
    }
    if (alive && !submit(slot)) alive = false;
  }

  WinUsb_AbortPipe(_usb, _in);
  for (auto &slot : slots) {
    ULONG moved = 0;
    if (slot->pending) WinUsb_GetOverlappedResult(_usb, &slot->io, &moved, TRUE);
    CloseHandle(slot->io.hEvent);
  }
  return alive;
}

void UsbDevice::stop_receiving() {
  if (_stop) SetEvent(_stop);
}

/* Waits for the slot's transfer, if it has one, and counts it if it failed. */
bool UsbDevice::collect(OutQueue &queue, Transfer &slot, DWORD wait_ms) {
  if (!slot.pending) return true;
  if (WaitForSingleObject(slot.io.hEvent, wait_ms) != WAIT_OBJECT_0) return false;
  slot.pending = false;
  ULONG moved = 0;
  if (!WinUsb_GetOverlappedResult(_usb, &slot.io, &moved, FALSE)) {
    _send_failures++;
    if (GetLastError() == ERROR_GEN_FAILURE) WinUsb_ResetPipe(_usb, queue.pipe);
  }
  return true;
}

bool UsbDevice::send(unsigned endpoint_index, std::span<const uint8_t> transfer) {
  if (endpoint_index >= _outs.size()) return false;
  OutQueue &queue = *_outs[endpoint_index];
  const std::lock_guard<std::mutex> lock(queue.mutex);
  Transfer &slot = *queue.slots[queue.next];
  if (!collect(queue, slot, 2 * kSendTimeoutMs)) return false;
  slot.buffer.assign(transfer.begin(), transfer.end());
  ResetEvent(slot.io.hEvent);
  slot.pending =
      WinUsb_WritePipe(_usb, queue.pipe, slot.buffer.data(),
                       static_cast<ULONG>(slot.buffer.size()), nullptr, &slot.io) ||
      GetLastError() == ERROR_IO_PENDING;
  if (!slot.pending) {
    _send_failures++;
    return false;
  }
  queue.next = (queue.next + 1) % queue.slots.size();
  return true;
}

} // namespace rtl8192cu
