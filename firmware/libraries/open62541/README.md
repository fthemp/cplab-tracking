# open62541 1.4.22 for the Tab5 (ESP32-P4)

OPC UA client used by `cplab_common.h` for the fallback path (spec v5, section 7).
Source: the single-file release of [open62541](https://github.com/open62541/open62541)
v1.4.22 (`open62541.c`, `open62541.h`), licence MPL 2.0.

## Changes for ESP-IDF (Arduino core m5stack:esp32 3.3)

| File | Why |
|---|---|
| `open62541.c`, line 269406 | `UA_DateTime_nowMonotonic()` used `CLOCK_MONOTONIC_RAW`, which the toolchain declares but ESP-IDF does not implement: the clock returned garbage and every connection timed out at once. Patched to use `CLOCK_MONOTONIC` on `ESP_PLATFORM`. |
| `poll.h` | ESP-IDF has `<sys/poll.h>` only. |
| `ifaddrs.h` | Not in lwIP: empty `getifaddrs()` (only used to list interfaces for servers), plus `NI_NUMERICHOST` and `gai_strerror`. |
| `posix_shims.c` | `getnameinfo()` (numeric only) and `gethostname()`: declared by ESP-IDF but not implemented; open62541 only uses them for log messages. |

Measured on a Tab5 (Dec 2): connect to Node-RED's server about 120 ms, write 4–24 ms,
about 1 MB of flash for a sketch with the client.

## Use

Compile with this folder as a library folder:

```bash
arduino-cli compile --fqbn m5stack:esp32:m5stack_tab5 --libraries firmware/libraries firmware/CPLab_ProdStation
```

In the Arduino IDE, copy `firmware/libraries/open62541` into your Arduino `libraries` folder
(`~/Documents/Arduino/libraries` on macOS).
