# RTL8192CU USB radio

A radio daemon for USB Wi-Fi adapters with Realtek's RTL8192CU (`0BDA:8178`), as an
[NPP-Radio v1](../sdk/radio/README.md) plugin. The adapter is set aside for AirDrop: Windows
does not use it for Wi-Fi, and the computer's own card is never taken. Without the adapter
there is no AirDrop, and nothing else changes.

- 2.4 GHz only, channel 6, 20 MHz.
- The adapter stays on WinUSB, the driver Windows ships. No driver is installed or signed.
- The firmware (`firmware/`, from linux-firmware) is built into the program.

## Use

```powershell
# As administrator. -Restore gives the adapter back to Windows' Wi-Fi driver.
scripts\usb-driver.ps1

# As administrator. -Undo takes the radio out and puts the original engine back.
scripts\install.ps1 -Radio nekodrop-radio-rtl8192cu.exe -Engine nekodrop-engine.exe -Backup <folder> -Mode ondemand
```

The engine has to be one built from this branch: its service never takes another card while
a plugin with `"driver": "none"` is installed (`automatic_profile` in
[card.rs](../rust/crates/nekodrop-service/src/card.rs)).

## Test the adapter alone

These need no administrator rights, but nekodrop's own radio must be off.

```powershell
nekodrop-radio-rtl8192cu info
nekodrop-radio-rtl8192cu 6 --test-rx 15   # who is heard, and AWDL frames
nekodrop-radio-rtl8192cu 6 --test-tx 20   # answers from access points
```

## Code

| File | What |
|---|---|
| `src/chip.*` | Bring-up, calibration, channel and addresses; a port of Linux 6.12 `rtl8xxxu` |
| `src/tables.h`, `src/rtl8xxxu_regs.h` | Register tables and names from the same driver |
| `src/usb_device.*` | WinUSB transport |
| `src/frames.h` | The chip's descriptors and the client's radiotap headers |
| `src/radio_main.cpp` | The daemon: the radio link, block ack, and the tests above |
| `tests/` | Descriptors and a whole bring-up against a pretend chip |
