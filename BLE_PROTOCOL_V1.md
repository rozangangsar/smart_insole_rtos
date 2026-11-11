# Smart Insole BLE Protocol V1

All multi-byte fields are little-endian. The sensor characteristic UUID is
`8d53dc1d-1db7-4cd3-868b-8a527460aa84` under service
`7d2ea28a-f7bd-485a-bd9d-92ad6ecfe93e`.

| Offset | Type | Field |
|---:|---|---|
| 0 | `uint16` | Magic `0x5349` |
| 2 | `uint8` | Protocol version (`1`) |
| 3 | `uint8` | Side (`0` left, `1` right) |
| 4 | `uint8` | Flags: bit0 six IMU values present; bit1 sensor read invalid; bit2 IMU read invalid; bit3 lower four packet channels invalid; bit4 upper four packet channels invalid |
| 5 | `uint8` | Pressure channel count |
| 6 | `uint16` | Total packet length |
| 8 | `uint32` | Sequence number |
| 12 | `int64` | Device monotonic timestamp in microseconds |
| 20 | `uint16[]` | Pressure response counts |
| dynamic | `int16[6]` | Optional gyro XYZ followed by accelerometer XYZ |
| final 2 | `uint16` | CRC-16/CCITT-FALSE over all preceding bytes |

The current eight-pressure-channel plus six-axis IMU packet is 50 bytes. The legacy
four-FSR packet is 30 bytes. The Android client requests ATT MTU 64 before
subscribing. Pressure values are `uint16`; the UDP stream also carries the
original `uint32` FDC counts for diagnostics.

The writable/notifiable clock-control characteristic is
`44b16861-5f8e-4f69-9f94-2a7d9c566f31`.

- Request: opcode `1`, version `1`, request ID `uint16` (4 bytes).
- Response: opcode `2`, version `1`, request ID `uint16`, device timestamp
  `int64` (12 bytes).

Build the default right firmware with `idf.py build`. Build the left firmware
with `idf.py -D INSOLE_SIDE=LEFT reconfigure build`. The production source
targets eight FDC2214 channels at 50 Hz over the selected BLE OR UDP transport
(updated 2026-10-29; transport-loaded rate must be measured on the hardware).
Hold the active-low button for2 seconds to switch and restart; release afterward.
RIGHT GPIO13 / LEFT GPIO13 to GND, internal pull-up. Last mode persists in NVS,
BLE is the default when no saved mode exists. Transport changes only through the mode button; there is no automatic Wi-Fi timeout fallback. Dataset acquisition should stop before switching;
each restart recalculates the unloaded sensor baseline.
