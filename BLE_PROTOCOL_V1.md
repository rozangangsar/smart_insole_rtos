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
four-FSR packet is 30 bytes. Android requests ATT MTU 517. A 50-byte
notification needs at least 53 bytes of negotiated ATT MTU. Production
binary sensor packets do not include raw FDC registers.

The writable/notifiable clock-control characteristic is
`44b16861-5f8e-4f69-9f94-2a7d9c566f31`.

- Request: opcode `1`, version `1`, request ID `uint16` (4 bytes).
- Response: opcode `2`, version `1`, request ID `uint16`, device timestamp
  `int64` (12 bytes).

Clock control v2 keeps sensor data at version 1. The request is still
four bytes (opcode 1, version 2, uint16 request ID). The reply is 20 bytes
(opcode 2, version 2, same ID, int64 receive and transmit timestamps in
microseconds). The ESP timestamps the GATT callback and reply construction.
Android records h1 before the write and h4 on notification. Convert ESP
times to ns before computing RTT = (h4-h1)-(e3-e2) and
offset = ((h1-e2)+(h4-e3))/2. Add the offset to each ESP sample in ns.

Each foot uses its lowest RTT in the last 20 seconds. A sample needs RTT
at most 20 ms and mapped time within 100 ms of receipt. If no eligible
exchange remains, bilateral frame formation pauses. Requests probe v2 first
and fall back to legacy v1 for older firmware. A v1 client may still
request a single timestamp. Test both physical BLE links before collecting
data, especially when the phone negotiates a long connection interval.

Build the default right firmware with `idf.py build`. Build the left firmware
with `idf.py -D INSOLE_SIDE=LEFT reconfigure build`. The production source
targets eight FDC2214 channels at 50 Hz over BLE or TCP. UDP carries
discovery and clock messages in Wi-Fi mode.
Hold the active-low button for 2 seconds and release it to switch and restart.
RIGHT GPIO13 / LEFT GPIO13 to GND, internal pull-up. Last mode persists in NVS,
BLE is the default when no saved mode exists. Transport changes only through the mode button; there is no automatic Wi-Fi timeout fallback. Dataset acquisition should stop before switching;
each restart recalculates the unloaded sensor baseline.
