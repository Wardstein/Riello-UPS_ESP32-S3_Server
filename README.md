# Riello UPS → NUT bridge (ESP32-S3)

An ESP32-S3 that connects to a Riello UPS over USB and makes it available on the
network as a [Network UPS Tools (NUT)](https://networkupstools.org/) server.

The UPS sits in a rack far away from the NUT server. Instead of running a long
USB cable, the ESP32-S3 acts as a USB host next to the UPS, reads its status and
answers NUT queries over Wi-Fi, or over Ethernet with a W5500 module.
The NUT server then sees the UPS like a local one.

```
Riello UPS ──USB──▶ ESP32-S3 (USB host) ──Wi-Fi/LAN──▶ NUT server (dummy-ups / upsmon)
```

> [!NOTE]
> **AI-assisted project.** The firmware and this README were written largely with
> an AI assistant (Claude by Anthropic). The project owner set the direction,
> made the decisions and tested the firmware on the real hardware (Riello NPW600),
> but not every line was written or reviewed by hand. Review the code before you
> rely on it, especially if your NUT setup shuts down servers based on its data,
> and test it with your own UPS (for example by unplugging the mains).

## Status

| Feature | State |
|---|---|
| USB communication with the UPS (Riello GPSER protocol) | working |
| Status, voltages, frequencies, load, battery voltage | working |
| Battery charge / runtime | estimated (the UPS does not report them, see [Model notes](#model-notes-riello-npw600)) |
| NUT network server (read-only, TCP 3493) | working |
| Firmware update over the network (HTTP upload) | working |
| USB unplug / replug of the UPS | working |
| Status page with event log (`http://<esp-ip>/`) | working |
| Self-recovery watchdog (restarts when stuck) | working; the restart itself not yet triggered on hardware |
| Outage duration in the event log and on the status page | built, not yet seen with a real outage |
| Status LED (WS2812 on GPIO48) | working |
| Tested states: on line (`OL`), on battery (`OB`), charging (`CHRG`) | working |
| Low battery (`LB`) | not tested on hardware |
| Wired Ethernet (W5500) with Wi-Fi fallback | working (tested: no module, module without cable, cable plugged in later) |
| Event log kept across a power loss (flash) | working |
| 3D-printed housing (CAD) | done, printed and in use |

Tested with a **Riello NPW600** (NetPower 600 VA / 360 W). Other Riello models with
the same USB interface (Cypress USB-to-serial bridge, VID `04B4` PID `5500`) and the
GPSER protocol are likely to work, but are untested.

## Repository layout

```
Firmware/            PlatformIO project (Arduino framework), GPL-2.0-or-later
  include/
    secrets.example.h  template for Wi-Fi and OTA credentials
    secrets.h          your credentials (git-ignored, create from the template)
  src/
    main.cpp         setup, polling loop, status page, LED, NTP, serial commands
    net.*            network: W5500 Ethernet with Wi-Fi fallback
    usb_cypress.*    USB host transport for the Cypress HID-serial bridge
    riello.*         Riello GPSER protocol: commands, checksums, decoding
    nut_server.*     minimal read-only NUT server (upsd protocol subset)
    web_update.*     status page server, firmware upload, restart over HTTP
    eventlog.*       event log (RTC memory + flash)
    watchdog.*       self-recovery restarts
    version.h        firmware version from git
  scripts/version.py puts the git commit into the build
  archive/           first test sketch (not built)
docs/images/         pictures used in this README
CAD/                 3D-printed housing (FreeCAD source, STL, print files),
                     CERN-OHL-W-2.0
  3rdParty/          downloaded models of the DevKitC, W5500 module and pin
                     headers, used for fitting; their own licenses
```

## Hardware

### Parts

| Part | Notes |
|---|---|
| ESP32-S3-DevKitC-1 with ESP32-S3-WROOM-1-N16R8 module | 16 MB flash, 8 MB PSRAM (octal); PlatformIO board `esp32-s3-devkitc1-n16r8` |
| Riello UPS with USB port | tested: NPW600 |
| USB-C to USB-B cable | UPS (USB-B) ↔ the board's native **USB** port (USB-C, GPIO19/20) |
| 5 V / 1 A USB wall power supply | into the board's **UART** port (USB-C) |
| W5500 SPI Ethernet module (optional) | common blue "W5500 Ethernet Shield" module, see below |
| 3D-printed housing | see below |

### Wiring

<img src="docs/images/ESP32-S3-DevKitC-1.png" alt="ESP32-S3-DevKitC-1 board with its two USB-C ports" width="400">

The board's two USB-C ports have fixed roles:

- **USB** (native USB, GPIO19/20): USB host port. The UPS is connected here with a
  USB-C to USB-B cable.
- **UART** (USB-serial bridge): power from a 5 V / 1 A USB wall power supply in
  normal operation. For the first flash and the serial log (115200 baud), connect
  a PC here instead.

### W5500 Ethernet module (optional)

The ESP32-S3 has no built-in Ethernet controller, so a W5500 SPI module is used:
the common blue W5500 Ethernet shield or module or PCB sold by many Chinese shops.

<img src="docs/images/w5500-module.jpg" alt="W5500 Ethernet module" width="400">

It has a WIZnet W5500 with a RJ45 jack, an AMS1117-3.3 voltage regulator, a power LED and a 2×5 pin
header (2.54 mm pitch). It is a ready-made module, not a custom PCB; its dimensions
are needed for the housing, so a model of it is in `CAD/3rdParty/`.

Wiring (avoids the USB pins, the PSRAM pins 35–37, the strapping pins
0/3/45/46 and the UART pins 43/44; the pins are set in `Firmware/src/net.h`):

| W5500 module | ESP32-S3-DevKitC-1 |
|---|---|
| MISO | GPIO 4 |
| MOSI | GPIO 5 |
| CS (SCS) | GPIO 6 |
| SCLK | GPIO 7 |
| RST | GPIO 15 |
| INT | GPIO 16 |
| 5V | 5V |
| GND | GND |

GPIO 4–7, 15 and 16 sit in one row at the top end of the left header (next to
3V3/RST); 5V and GND are at the bottom end of the same header. GPIO 15/16 are
only used for an optional 32 kHz crystal, which the DevKitC doesn't have.

Power the module from the DevKitC's **5V** pin: its own AMS1117 regulator then
makes the 3.3 V, and the DevKitC's 3.3 V regulator doesn't have to supply the
module's ~150 mA. The signal lines are 3.3 V either way. The pin order of the
2×5 header differs between batches of these modules, so wire by the labels
printed on the module's PCB, not by position.

The firmware uses the W5500 driver built into ESP-IDF 4.4 (the base of Arduino
core 2), so the NUT server, mDNS, the status page and updates work over Ethernet
the same way as over Wi-Fi:

- **No module connected:** Wi-Fi, as without Ethernet support. At start the
  firmware reads the W5500's version register; no answer means no module.
- **Module connected:** Ethernet. If Ethernet has no IP address for 60 s
  (cable unplugged, switch off), Wi-Fi starts as a fallback; once Ethernet has
  an address again, Wi-Fi is switched off. Only one interface is active at a time.
- **Safety net:** after 3 crashes in a row the firmware skips Ethernet and uses
  Wi-Fi only, so a faulty module can't lock the bridge out of the network.

Ethernet has its own MAC address (shown on the status page), so DHCP gives it a
different IP address than Wi-Fi. Reserve an address for it in your DHCP server
and point NUT at that, or use the hostname `riello-ups-esp32.local`.

### 3D-printed housing

<img src="docs/images/Finished_Module.jpg" alt="Finished bridge in its 3D-printed housing, with the two USB-C ports and the RJ45 jack" width="500">

A two-part housing (bottom and top) holds the DevKitC and the W5500 module, with
openings for both USB-C ports of the DevKitC (UPS cable on **USB**, power supply
on **UART**) and the W5500's RJ45 jack.

| File in `CAD/` | Content |
|---|---|
| `Assembly with Housing.FCStd` | FreeCAD source: housing with the board models |
| `Assembly-BottomPart.stl`, `Assembly-TopPart.stl` | the two parts for any slicer |
| `PrusaMK4_Assembly-Parts.3mf` | PrusaSlicer project with both parts |
| `Assembly_0.4n_0.2mm_PLA_MK4IS_1h10m.bgcode` | ready to print on a Prusa MK4 with input shaper (0.4 mm nozzle, 0.2 mm layers, PLA, about 1 h 10 min) |
| `3rdParty/` | downloaded models of the DevKitC, W5500 module and pin headers, used for fitting |

Wi-Fi does not work reliably inside a closed metal rack enclosure. With
Ethernet that doesn't matter; if the bridge runs on Wi-Fi, the housing (or at
least the antenna end of the DevKitC) has to sit outside the metal enclosure.

## Firmware

### Requirements

- [PlatformIO](https://platformio.org/) (CLI or the VS Code extension)
- The project is pinned to **Arduino core 2** (`platformio/espressif32@7.1.2`).
  Arduino core 3.x does **not** work: its USB host stack (ESP-IDF 5+/esp-usb) fails
  to enumerate the UPS's Cypress chip (`ENUM: CHECK_ADDR FAILED`).

### Configuration

1. Copy `Firmware/include/secrets.example.h` to `Firmware/include/secrets.h` and fill in:
   - `WIFI_SSID`, `WIFI_PASSWORD`
   - `OTA_PASSWORD`: protects firmware updates over the network. Set one before
     the board goes into the rack; with an empty password anyone on the network
     can flash new firmware.
2. Optional settings at the top of `Firmware/src/main.cpp`:

| Constant | Default | Meaning |
|---|---|---|
| `HOSTNAME` | `riello-ups-esp32` | hostname for DHCP (Wi-Fi and Ethernet) and mDNS (`riello-ups-esp32.local`) |
| `NUT_UPS_NAME` | `riello` | UPS name in the NUT protocol |
| `UPS_MODEL` | `NPW600` | model shown in NUT (the UPS itself reports the code `USC6`) |
| `UPS_DESC` | | description shown in NUT |
| `POLL_INTERVAL_MS` | `3000` | how often the UPS status is read |
| `TIMEZONE` | Central Europe | POSIX time zone string for the event log time stamps |
| `NTP_SERVER1`, `NTP_SERVER2` | `pool.ntp.org`, `time.cloudflare.com` | fallback time servers, see [Time servers](#time-servers) |

### Build and first flash (USB)

```sh
cd Firmware
pio run -e esp32s3 -t upload --upload-port COM5   # your serial port
pio device monitor                                 # serial log, 115200 baud
```

On Windows, run PlatformIO from PowerShell or the VS Code extension rather than Git Bash.

### Updates over the network

After the first flash, updates go over the network. The board has an upload page
on port 80. The PC only makes an outgoing connection, so no firewall rule is needed:

```sh
cd Firmware
pio run -e esp32s3
curl -u admin:<OTA_PASSWORD> -F "firmware=@.pio/build/esp32s3/firmware.bin" http://<esp-ip>/update
```

The answer is `Update OK, rebooting`. A wrong or missing password gives HTTP 401;
an invalid file is rejected and the board keeps running the old firmware.

Alternative: ArduinoOTA via `pio run -e esp32s3-ota -t upload` (set the IP in
`platformio.ini`). This needs an inbound firewall rule on the PC, because the
board connects back to it.

### Status page and event log

`http://<esp-ip>/` shows a status page that refreshes every 30 s:

- **UPS:** status, input/output voltage, load, battery voltage, charge, runtime;
  how long it has been on battery, and the duration of the last outage.
- **Bridge:** uptime, time, reason for the last restart, Wi-Fi address and
  signal, firmware version (the git commit it was built from; `-dirty` means
  built with uncommitted changes). NUT reports the same as `driver.version`.
- **Restart bridge** button: restarts the ESP32 after a confirmation dialog. It
  has no password on purpose; the worst it can do is a short gap in the NUT data.
  The form carries a random token that changes at every start, so a plain POST
  to `/restart`, an old browser tab or another website can't trigger a restart;
  the page has to be loaded first.
- **NUT clients:** every open connection with address, how long it has been
  connected, the time since its last request and the number of requests. A NUT
  server with dummy-ups keeps one connection open and polls every few seconds,
  so it should always be listed with a last request of a few seconds.
- **Events:** the last 32 events, newest first: mains power lost/back, battery
  low, UPS connected/disconnected on USB, UPS not answering, Wi-Fi lost/back,
  NUT clients connected/disconnected, restarts with their reason, firmware updates.
  A NUT client is only logged once its connection has been open for a minute, so
  short queries such as `upsc` don't fill the log.

The event log is stored in flash (NVS) and survives restarts, firmware updates
and a loss of power to the ESP32. If the ESP32 is powered from the UPS, the log
therefore still shows what happened when the UPS ran empty. Each event is
written once (about 100 bytes), so flash wear is negligible. Time stamps
come from NTP; events from before the clock is set show the time since that
boot instead.

### Time servers

The ESP32 uses up to three NTP servers, tried in order:

| DHCP offers an NTP server (option 42) | Servers used |
|---|---|
| yes | the DHCP server's NTP server, `NTP_SERVER1`, the router |
| no | `NTP_SERVER1`, `NTP_SERVER2`, the router |

To use your own NTP server, announce it via DHCP option 42; no firmware change
is needed. The ESP32 reads the option when Wi-Fi connects, so it takes effect
after the next restart or reconnect (a firmware update restarts it, too). The
status page shows the servers in use and which one set the clock; the event log
records both.

### Watchdog

The bridge restarts itself when it gets stuck, so it recovers without a visit
to the rack:

- the main loop hasn't run for 2 minutes, or
- no UPS data for 10 minutes, or
- no Wi-Fi connection for 10 minutes.

After every such restart the limit doubles (10, 20, 40 … up to 320 minutes), so a
UPS that is unplugged on purpose doesn't cause a restart every 10 minutes. The
limit drops back to 10 minutes as soon as UPS data arrives with Wi-Fi up. Each
watchdog restart shows up in the event log with its reason.

### Status LED

The DevKitC's RGB LED (WS2812 on GPIO48) shows the state at a glance:

| LED | Meaning |
|---|---|
| green | everything fine |
| blue, blinking | on battery |
| red, blinking fast | battery low |
| red | no UPS data (UPS not connected or not answering) |
| yellow | no Wi-Fi |

The brightness is kept low (`LED_LEVEL` in `main.cpp`). Some board revisions
have the LED on GPIO38 instead; change `LED_PIN` if it stays dark.

### Serial commands

Available on the UART port (115200 baud), mainly for debugging:

| Key | Action |
|---|---|
| `i` | read identification (GI) and nominal values (GN) |
| `s` | read status (RS) and print it in full |
| `n` | read nominal values (GN) |
| `e` | send RE (extended values; the NPW600 answers with NAK) |
| `p` | automatic polling on/off |
| `d` | dump raw TX/RX frames on/off |
| `v` | print the full status on every poll on/off |
| `w` | Wi-Fi status |
| `l` | resend the serial line setup to the USB bridge |

## NUT setup

### Option 1: repeater on the NUT server (recommended)

The NUT server runs the `dummy-ups` driver in repeater mode, so the UPS behaves like a
local one for all NUT tools. In `ups.conf`:

```ini
[riello-npw600]
    driver = dummy-ups
    port = riello@<esp-ip>
    desc = "Riello NPW600 (ESP32 bridge)"
```

Then restart the NUT driver and check with `upsc riello-npw600`.

### Option 2: upsmon directly

`upsmon` can monitor the ESP32 directly. The server is read-only and accepts any
user name and password:

```
MONITOR riello@<esp-ip> 1 monuser anything secondary
```

Give the ESP32 a fixed address (DHCP reservation) in either case.

### Reported variables

| Variable | Source |
|---|---|
| `ups.status` | `OL`, `OB`, `LB`, `CHRG`, `OFF`, `BYPASS`, `OVER`, `TRIM`, `BOOST`, `RB` |
| `input.voltage`, `input.frequency` | measured |
| `output.voltage`, `output.frequency` | measured |
| `ups.load` | measured, whole percent of the nominal power |
| `battery.voltage` | measured |
| `battery.charge`, `battery.runtime` | estimated if the UPS does not report them |
| `battery.voltage.nominal/low/high`, `battery.capacity` | nominal values (GN) and estimate range |
| `ups.power.nominal`, `ups.realpower.nominal` | nominal values (GN) |
| `output.voltage.nominal`, `output.frequency.nominal` | nominal values (GN) |
| `device.*`, `ups.mfr`, `ups.model`, `ups.firmware` | identification (GI) and settings |
| `device.uptime`, `driver.debug.*` | health of the bridge: reset reason, Wi-Fi RSSI, free heap, raw status bytes, data age, NUT clients |

While the UPS is unplugged or not answering, the server replies `ERR DATA-STALE`,
so NUT shows the data as stale instead of raising a false alarm.

Supported protocol commands: `VER`, `NETVER`, `HELP`, `LIST UPS/VAR/CMD/RW/CLIENT/ENUM/RANGE`,
`GET VAR/TYPE/DESC/NUMLOGINS/UPSDESC`, `USERNAME`, `PASSWORD`, `LOGIN`, `LOGOUT`.
Instant commands and `SET` are refused (read-only).

## How it works

### USB

The UPS's USB interface is a Cypress HID-to-serial bridge (VID `04B4`, PID `5500`)
with two interrupt endpoints (IN `0x81`, OUT `0x02`, 8 bytes each). The firmware:

1. sets the serial line to 1200 baud 8N1 with a HID SET_REPORT (feature) request,
2. sends serial data in 8-byte packets: first byte `0x30 + length`, then up to 7
   data bytes, with 200 ms between packets,
3. keeps an IN transfer running at all times and strips the length byte from each
   received packet.

### Riello GPSER protocol

Requests are `STX 0x20 0x22 <C1> <C2> '0' '0' <checksum x4> ETX`. Replies carry the
payload length in bytes 5–6 and a 4-digit checksum before ETX. Numbers are sent as
digits with the value `0x30 + nibble` (so `0x3A`…`0x3F` stand for 10…15).

| Command | Meaning |
|---|---|
| `GI` | identification: model code, firmware version, configuration bytes |
| `GN` | nominal values: VA, W, battery voltage and Ah, output voltage and frequency |
| `RS` | status: status bits, voltages, frequencies, load, battery data, temperature |

The protocol handling follows the NUT drivers `riello_usb` and `riello` (see Credits).

## Model notes: Riello NPW600

- Reports the model code **`USC6`** and firmware `SWM048-01-03`; the model name
  shown in NUT comes from `UPS_MODEL`.
- 600 VA / 360 W, one 12 V 7 Ah battery, single phase.
- Does **not** report battery charge, runtime, temperature or bypass values (all-ones
  "not available" values). Charge and runtime are estimated like NUT's
  `localcalculation` option: charge from the battery voltage between 10.4 V (0 %)
  and 13.0 V (100 %), runtime from capacity, voltage and load. While the battery is
  float-charged at about 13.6 V the estimate reads 100 %. Treat the runtime as rough.
- `RE` (extended values) is answered with NAK.
- Status bit quirks, handled differently from NUT's driver:
  - byte 1 bit 0 is also set while on battery; NUT would report `OB TRIM`.
    `TRIM`/`BOOST` are only reported on mains.
  - charging is signalled by byte 2 bit 1 (NUT checks bit 2). At float charge the bit
    drops out for single polls, so `CHRG` is held until the bit has been off for 30 s.
- Load is reported in whole percent of 360 W, so loads below about 3.6 W show as 0 %.

## Known limitations

- Read-only NUT server and status page without authentication: anyone on the network can read the UPS data and the event log.
- No instant commands (battery test, shutdown) yet.
- Arduino core 3.x is not supported (see Requirements).
- Battery charge and runtime are estimates on models that don't report them.
- Low battery (`LB`) has not been tested on hardware.

## Credits

- Protocol details are based on the NUT drivers
  [`riello_usb.c`, `riello.c` and `riello.h`](https://github.com/networkupstools/nut/tree/master/drivers)
  (GPL-2.0-or-later). This firmware is a separate implementation for the ESP32.

## License

Copyright © 2026 Jonas Eberhard

The repository uses two licenses:

| Part | License | Text |
|---|---|---|
| Hardware design: `CAD/` (3D-printed housing) | [CERN Open Hardware Licence v2 – Weakly Reciprocal](https://ohwr.org/cern_ohl_w_v2.txt) (`CERN-OHL-W-2.0`) | [CAD/LICENSE](CAD/LICENSE) |
| Firmware: `Firmware/` | [GNU General Public License v2.0 or later](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html) (`GPL-2.0-or-later`) | [Firmware/LICENSE](Firmware/LICENSE) |

The firmware is under the GPL because its protocol handling follows the
GPL-licensed NUT drivers. Each firmware source file carries an
`SPDX-License-Identifier` header.

Third-party CAD models in `CAD/3rdParty/` (downloaded from GrabCAD) keep
their own licenses and are not covered by the CERN-OHL-W; their sources are in the `.url` files next to them.
