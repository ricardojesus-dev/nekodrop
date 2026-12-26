# RTL8822CE: Wi-Fi beside AirDrop

Lets the Realtek RTL8822CE (`10EC:C822`) stay on Wi-Fi while nekodrop runs AWDL, instead of taking the card on demand. Experimental.

The radio itself is winawdl's `winawdl_radio` on devourer. `scripts/patch-radio-c822-station.py` adds these files to its build:

| File | What it does |
|---|---|
| `src/rtl_station.*` | The station's radio side for `radiocommon`'s `WifiStation`: host CCMP, replay checks, rate by signal |
| `src/rtl_concurrent.*` | The thread that runs the station, moves the card between channels, and scans |
| `src/rtl_slots.h` | Which AWDL entries go to the router when it is on another channel |
| `devourer/StationPort1.h` | A second MAC address the card acknowledges for (MAC port 1) |
| `tests/rtl_station_test.cpp` | All of the above that needs no card |

## Limits

- Wi-Fi runs at 20 MHz with one stream and without aggregation, so it is much slower than under Windows' own driver.
- With the router on AWDL's channel (6, 44 or 149) the card never moves. On any other channel it shares its time: Wi-Fi gets 12 of 16 entries while AirDrop is idle and 6 while it moves data.
- WPA2-Personal, WPA3-Personal (hunting and pecking), Enhanced Open and open networks only, as on the other cards.
