# Flight Radar 7" – community extensions (v3.5)

Extensions to the Tech Talkies Flight Radar for the Elecrow CrowPanel Advance 7" (ESP32-S3).
All changes are in `src/`; the LVGL library itself is unchanged except one setting (see below).

![Main screen](docs/screen_flight_numbers.png)

## New features

**Radar**
- Radar uses the full screen height (diameter 462 px instead of 380 px), footer removed
- Adjustable radar range: 10 / 25 / 50 / 75 / 100 / 150 / 200 / 250 km
- Towns and airports drawn on the radar, dimmed; how many depends on the range, overlapping names are skipped
- Selected aircraft is always marked (yellow triangle + yellow label). If it leaves the radar circle,
  the aircraft closest to the centre is selected automatically
- Prev / next buttons only step through aircraft that are visible inside the circle
- Tap on an aircraft in the radar to select it
- Aircraft drawn as small top-view plane symbols pointing in flight direction
- Aircraft on the ground (OpenSky `on_ground`) are no longer shown - they cluttered the airports
- Aircraft count only counts aircraft inside the circle
- Label switch "Flight / Type / Off": radar labels show the flight number (e.g. `LH 1836`), the
  aircraft type (e.g. `A321`, ICAO codes mapped to the well-known main type) or nothing
- Sweep animation can be switched off (no periodic full-screen redraw then)
- Sweep animation and range rings darker, so labels stay readable

**Aircraft details (right column)** – looked up via the free adsbdb.com API
- Airline, flight number, aircraft type, registration, altitude (ft / m), speed (kn / km/h), from, to
- Tap on the registration: full-screen photo of the aircraft (photo from airport-data.com,
  decoded on the device with the JPEG decoder included in LVGL)

**Settings screen** (gear button)
- Radar range
- Position of the radar centre: "Home", manual entry (latitude / longitude), or via WiFi (beaconDB)
- Home position can be set by latitude / longitude; default is Munich Airport (48.3538, 11.7861)
- WiFi name and IP address, forget WiFi / API access
- Language: English (default) / Deutsch

**Firmware update without cable**
- Open the IP address of the device in a browser, drop the `UPDATE.bin` file and press "Start update"
- The same page also takes the OpenSky `credentials.json` as before

**Name on the display:** "by Tech Talkies" by default; any name can be set on the device web page
(shown as "by <name>" under the title).

**No flicker during flash writes:** code runs from PSRAM (`CONFIG_SPIRAM_XIP_FROM_PSRAM`), RGB ISR is
IRAM-safe and the panel re-syncs in VSYNC – the screen stays stable during the browser update.

**Saved across power loss:** language, radar centre, range, label mode, animation on/off, home position, display name.

## Important: first installation via USB

The partition table was changed to two OTA partitions (needed for the browser update).
The first installation therefore has to be done once via USB with the merged image
(`*_USB_first_install.bin`, offset 0x0, e.g. with web.esphome.io → Connect → Install).
WiFi and OpenSky credentials have to be entered again after that. All further updates work via the browser.

## Technical notes

- New files: `main/extras.c/.h` (UI extensions, lookups, photo, settings), `main/places.c/.h` (map data)
- Changed: `main.c`, `radar.c/.h`, `webserver.c`, `opensky_client.c/.h`, `ui/ui_events.c`, `partitions.csv`,
  `CMakeLists.txt` (version), `sdkconfig` (`CONFIG_LV_USE_SJPG=y`, main task stack 10 KB, `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`,
  `CONFIG_LCD_RGB_ISR_IRAM_SAFE=y`, `CONFIG_LCD_RGB_RESTART_IN_VSYNC=y`)
- LVGL: `src/extra/libs/sjpg/tjpgdcnf.h` → `JD_FASTDECODE 1` (faster JPEG decoding)
- One HTTPS request at a time (shared mutex), large buffers in PSRAM
- OpenSky polling interval doubles (30 s) for areas above 25 square degrees (radius > ~200 km),
  because OpenSky charges double credits there
- Performance: the original uses full-screen refresh (tear-free mode 3), so every sweep frame redraws
  the whole screen. Rings, towns and airports are therefore rendered once into a cached canvas
  (re-rendered only when centre / range / language change); aircraft symbols are pre-rendered
  sprites (36 directions, RGB565 + alpha); sweep 25 fps with 8 lines; compiler optimisation
  `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF`) instead of debug. Radar drawing time roughly halved.
- Smooth display: all network tasks (OpenSky, adsbdb, photo, WiFi positioning) are pinned to core 0,
  LVGL runs alone on core 1 (before: TLS handshakes at higher priority stalled the display).
  adsbdb uses one keep-alive HTTPS connection instead of a new handshake per lookup.
- Fix (also in the original): OpenSky data is parsed into a staging list and swapped in under the
  LVGL lock - before, the radar was drawn from a half-filled list and all aircraft vanished briefly.
- Built with ESP-IDF 5.5.2
