# Smartwatch firmware

Own watchOS-inspired firmware for the **Waveshare ESP32-S3-Touch-AMOLED-1.75** (466×466 round AMOLED).
PlatformIO + Arduino core + LVGL 9. Version **0.4.0** (`FW_VERSION` in `src/watch.h`). **No Wi-Fi:** time, weather, calendar,
notifications and music all come from the iPhone over Bluetooth LE (`docs/BLE.md`, companion app `swift/WatchLink.swift`).

## Build and flash

```bash
pio run                                                   # build
pio run -t upload --upload-port /dev/cu.usbmodem1201      # flash
```

The project uses the **pioarduino** platform (Arduino core 3.3.x on ESP-IDF 5.5), pinned in `platformio.ini`, because the
official PlatformIO `espressif32` platform cannot rebuild the Arduino libs with a custom `sdkconfig` (needed for the
power management below). Its packages live in their own PlatformIO core dir, `~/.platformio-watch` (`core_dir` in
`platformio.ini`, ~4.5 GB), so the official platform the other projects use is untouched. The first build downloads
ESP-IDF and rebuilds the Arduino libs (~10 min); later builds are normal. The generated `CMakeLists.txt`,
`sdkconfig.*`, `dependencies.lock` and `managed_components/` in the project root are git-ignored.
`default_16MB.csv` is a copy of the Arduino core's table (identical to the one on the watch: NVS 0x9000, 2x6.25 MB app,
3.4 MB LittleFS, coredump); never change its offsets or NVS (settings, UTC offset, BLE bonds) would be lost.

The watch's USB port name changes between `/dev/cu.usbmodem101` and `/dev/cu.usbmodem1201`
(`ls /dev/cu.usbmodem*`); `platformio.ini` still says `usbmodem101`.
The original Waveshare firmware is backed up in `../firmware-backup/`.

## Desktop simulator

`sim/` builds the real `ui.cpp` / `apps.cpp` for macOS with SDL2 and sample data
(Houston weather, steps, battery 82 %). Needs `brew install sdl2` and the LVGL copy PlatformIO
downloads into `.pio/` (run `pio run` once first).

```bash
cmake -S sim -B sim/build -DCMAKE_PREFIX_PATH=/opt/homebrew && cmake --build sim/build -j
sim/build/watch_sim
```

Mouse = finger. Keys: Space = crown, R = face, W = fake weather update, D = day/night, H = 12/24 h,
C = plug/unplug the charger.
`sim/build/watch_sim --shot out.bmp CMDS` runs serial debug commands and saves a screenshot
(`+` scrolls down 300 px, `n` = night). The simulator switches screens instantly (no DMA slide).

## Layout

| File | What |
|---|---|
| `src/main.cpp` | Hardware: PMU (AXP2101), IMU (QMI8658), RTC, touch (CST9217), screen on/off, power management (esp_pm locks, automatic light sleep), raise to wake, steps, battery log, main loop |
| `src/disp.cpp` | CO5300 QSPI display driver (async DMA, snapshot slide transitions, sprite compositor) |
| `src/ui.cpp` | Faces (Modular, analog, red unread dot), app honeycomb, Control Center (swipe up), Notification Center (swipe down), navigation, overlay slides |
| `src/notif.cpp` | Notifications UI (watchOS style): arrival card / detail, Notification Center (grouped cards, swipe left to clear), Inter notification fonts in `src/fonts/inter_reg_*`, `inter_semi_*` (regenerate with `tools/gen_notif_fonts.sh`) |
| `src/apps.cpp` | Apps: Steps, Weather, Notifications (= Notification Center), Music, Calendar, Timer, Stopwatch, Calculator, Flashlight, Settings (+ Motion test, serial `m` only) |
| `src/ble.cpp` | BLE: encrypted GATT service for the WatchLink app, ANCS (notifications), AMS (music), CTS (time) clients |
| `src/net.cpp` | Weather/clock state shared with BLE (no networking), remembered UTC offset |
| `docs/BLE.md` | The BLE protocol contract (service, characteristics, events) |
| `sim/` | Desktop simulator |

## Power design (0.3.0)

- **0.4.0: automatic light sleep so the BLE link survives.** A manual `esp_light_sleep_start()` cannot keep a BLE
  connection. The Arduino libs are rebuilt with `CONFIG_PM_ENABLE`, tickless idle, BT modem sleep with the main XTAL as
  the BT low-power clock (`CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP` is required: without it the controller takes a
  `NO_LIGHT_SLEEP` lock for as long as BLE is on) and NimBLE memory in PSRAM (see `custom_sdkconfig` in `platformio.ini`).
  `esp_pm_configure(240 max / 40 min MHz, light sleep on)` in `pmInit()` (`src/main.cpp`); three PM locks follow the
  state: `awake` (NO_LIGHT_SLEEP) while the screen is on, on USB/charger, flashlight or battery test; `apb` (80 MHz floor)
  while the screen is on; `cpu` (240 MHz) only while a finger is down, an animation runs or the charging comet draws
  (`cpuFast()`). Screen off with no lock held: the loop parks in `ulTaskNotifyTake()` (`pmNap()`), the idle task
  light-sleeps, and touch INT, BOOT button, IMU INT2 (level interrupts with wake-up) and BLE data (`hwKickLoop()`)
  unblock it. The battery log `slept%` is now the real time in automatic light sleep (`esp_pm_light_sleep_register_cbs`
  exit callback), which includes the BLE controller's own wake-ups, so it is lower than the old manual-nap figure; the
  `wifiTries` column became `bleConnects` (connections accepted that minute). Without PM in the build the old manual
  `lightNap()` is still used while BLE is off.
- A USB cable keeps the `awake` and `apb` locks: the USB-serial PHY clock comes from the PLL, which DFS switches off at
  40 MHz, and light sleep drops the port (the watch vanished from the Mac when Bluetooth was switched off over serial on
  the first PM build, because nothing else held the APB lock any more). So power can only be judged unplugged.
- Screen off: CPU 40 MHz, light sleep. Wake sources: touch INT, BOOT button, IMU INT2
  (GPIO21, level change), BLE, and a timer (300 ms idle, 100 ms for 1.5 s after motion, 35 ms only while a walk is being counted).
- Night mode (23:00-07:00 by the watch clock): no raise to wake, no IMU wake-ups, 1 s naps, so turning
  over in bed neither keeps the CPU in short naps nor lights the panel. Touch, crown and power key still wake it.
- QMI8658: accelerometer 62.5 Hz, hardware pedometer + any-motion on INT2. CTRL8 is forced to
  `0x92`: SensorLib's `enableMotionDetect()` also enables no-motion and significant-motion,
  which flooded INT2. A data-ready self-test at boot checks the INT2 wiring.
- Screen on: 80 MHz while the face is static, 240 MHz only while a finger is down, an animation or
  transition runs or the charging comets draw (back to 80 MHz after 600 ms). After 8 s without touch it dims to 1/3 brightness.
- Touch is read over I2C only after an INT pulse (or while a finger is down); the loop sleeps up to 30 ms between LVGL timers.
- Raise to wake is stricter (turn > ~30°, |a| within 0.10 g of 1 g, screen > ~44° above the horizon, polled every
  100 ms) and a raise wake with no touch turns the screen off after 5 s. Default brightness is 140 (config v3 migrates a stored 200).
- Speaker amplifier (NS4150B, GPIO46) held off. Wi-Fi was removed in 0.4.0.
- AXP2101 rails are logged at boot but never switched off: Waveshare publishes no rail map and
  its own example has every rail call commented out.

## Charging screen

On the charger the face is replaced by a dim (brightness 28), always-on screen: a ring around the
glass filled to the battery level (calm green, the uncharged part almost black), bolt, percentage and
time. A comet of 26 dots runs round the whole ring non-stop (linear, one lap every 3.4 s): it shines
over the charged part and fades to a faint ghost over the uncharged part; a bulb breathes at the end of
the charge and the bolt breathes. A touch or
the crown shows the normal face; after the usual screen timeout it goes back to the charging
screen instead of turning off. The centre shifts a few pixels each minute against burn-in.

Rendering notes (`buildCharge` in `src/ui.cpp`): the CPU runs at 240 MHz here (80 MHz gave 6 fps, now
~55 fps). The comet is drawn by ONE custom object and only ONE dirty rectangle is invalidated per frame:
LVGL redraws each dirty rectangle separately (fixed cost each) and falls back to a full-screen redraw
once more than 32 are pending (`LV_INV_BUF_SIZE`), which is what happened with one object per dot.
Animations on the screen object itself are dropped by `lv_screen_load`, so they are owned by the ring.

## Battery percentage and Battery test

**Measured curve (2026-12-14).** A full Battery test on this cell (charged to cutoff, screen on at brightness 140)
ran 8.2 h, i.e. ~39 mA average with the screen on if the cell holds its rated 320 mAh. The AXP2101 gauge read far
low mid-range (26 % when 51 % was left, 16 % at 39 %), so the percentage now comes from the measured voltage
table (`battPctFromMv` in `src/main.cpp`, mV averaged over ~20 readings). While charging, 170 mV is subtracted
for the charger's lift (an estimate; discharging is the measured part). Raw data: `logs/2026-12-14-cal-raw.txt`.

**Smoothed percentage.** The AXP2101 gauge (`hw.battPercentRaw`) lags while charging and jumps to 100 when the
charger terminates, so the UI shows `hw.battPercent`, rate-limited per mode (`battSmooth()` in `src/main.cpp`):
discharging only goes down, 1 % per 30 s (it rises only if the gauge stays >= 5 % above for 2 min, e.g. a wrong
seed); charging (tri/pre/CC/CV from `getChargerStatus()`) only goes up, 1 % per 20 s; charger done ramps to 100 at
1 % per 10 s. Seeded from the gauge at boot; plugging/unplugging keeps the shown value.

**Battery test** (to record a real discharge curve): fully charge, unplug, Settings > Battery test. It keeps the
screen on at brightness 140 on the normal face (no dimming or timeout) and appends one 9-byte
record a minute (`sec` since start, `mv`, `raw` gauge %, `shown` %, `flags` bit0 charging / bit1 screen on) to
`/cal.bin` on LittleFS (the 3.4 MB `spiffs` partition; NVS is untouched), so it survives the watch dying. A new test
clears the old file; max 48 h. Touching the face does not end it. It ends with the power key (also turns the screen
off), tapping the row again, or plugging in USB. After recharging, read it with `K` (works any time, also on the next
boot; a reset never resumes a test).

## Bluetooth (0.4.0)

Protocol and UUIDs: `docs/BLE.md`. Pair once in iPhone Settings > Bluetooth ("Watch-S3") and turn on **Share System
Notifications**. Then, with no app: notifications (ANCS), now-playing and transport/volume (AMS), clock (CTS). With the
WatchLink app: weather (with the place name and "from iPhone, N min ago"), today/tomorrow calendar, find iPhone
(Control Center button) and find watch (full-brightness blinking "Found!" card; no sound, the codec stays powered down).
Every characteristic of the custom service needs an encrypted link. The watch asks the app for data
(`{"ev":"need"}`) when it connects, every 30 min (weather) / 60 min (calendar) and when the Weather or Calendar app is
opened on stale data; those notifications are also what wakes the iOS app in the background. ANCS discovery is retried
(10 s, 20 s, 40 s ... 5 min) while the service is missing and again on Service Changed or re-encryption; serial `S` shows
the state of every step. Apps on the watch: Music (title, artist, progress, previous / play-pause / next, volume) and
Calendar (time range, title, location, today/tomorrow). The old Wi-Fi keys (`ssid`, `pass`, ...) may still sit in the
`net` NVS namespace; they are no longer read.

## Serial debug commands

`B` battery log (per minute: mV, %, % of time in light sleep, USB, screen, wakes, BLE connects, screen-ons; the
last 48 h, 2880 samples in PSRAM, lost on reset: read it before flashing; the boot line prints the reset reason),
`K` battery-test records from flash as CSV (`[cal] sec,mv,raw,shown,flags`, header line `[cal] records=N`), `P` IMU state
(acceleration, step counter, CTRL registers, INT2), `D` raw screenshot, `f g u` face / apps /
Control Center, `w T s t p c l i y m` open apps (`T` Steps, `i` Music, `y` Calendar), `A` switch analog/modular face, `C` charging
screen, `F` the find-my-watch card, `S` Bluetooth + power status (link, bonds, encrypted, ANCS/AMS/CTS, app link, heap, PM locks),
`E` Bluetooth on/off, `X` fake notification (Spanish, accents), `U` Notification Center, `R` pop up the next stored notification, `O` open the newest from the list, `H` expand the first group, `Q` scroll the open card, `J` close it, `L` 20 s light-sleep bench test (screen off, USB locks lifted: the USB port
disappears meanwhile; read `S` afterwards for the light-sleep count and time).
The log also prints `[nav]` (every swipe and crown press), `[raise]`, `[screen]` and `[touch]` lines.

## Status and next steps (2026-12-12)

- **Battery log 2026-12-12, 16:10-23:17** (`logs/2026-12-12-battery.txt`, read without a reset): off the
  charger, screen off and not used, the drain is **~3.4 %/h, about 11 mA** (97 -> 89 % in 150 min, 94 -> 85 %
  in 150 min). In those stretches the CPU slept **92-96 %** of the time, ~196 wakes/min (the 300 ms idle nap),
  about 1 Wi-Fi try per hour, screen off. So the firmware loop is not the cost: ~10 mA comes from hardware
  that stays on while the ESP32 sleeps. Suspects: touch controller still scanning, AXP2101 rails feeding the
  audio codec/mics/SD, AMOLED supply (only sleep-in is sent). The AXP2101 cannot measure battery current, so
  each test is a drain-rate run or a meter in series with the battery.
- **2026-12-13 (in progress, flashed):** Waveshare's schematic shows DCDC1 (VCC3V3) feeds everything and ALDO1
  (A3V3) only the audio chips; at boot only those two rails were on and DCDC1 was already in its light-load mode,
  so there was nothing to switch off at the PMU. Now: ES7210/ES8311 put to sleep over I2C (ES7210 regs 0x06/0x01
  do not read back as written), I2S lines pulled down, touch controller asleep at night with the screen off,
  idle naps 1 s once any-motion works. Battery log samples carry flags (touch off, night, motion). Not measured
  yet: needs a night off the charger.
- Motion fixed: SensorLib's `configMotion()` encodes thresholds wrong (50 mg became 0.5 g), so any-motion never
  fired; written directly now (U3.5, 62.5 mg) and it fires on the wrist (197 events in a short walk). The chip's
  hardware pedometer still counts 0 (QMI8658C, revision 0x7C), so steps are counted in software (`src/steps.h`).
  Tuned on recorded walks (`logs/2026-12-13-walk40-*.csv`, ms,mg): the accel LPF was at mode 0 (~1.5 Hz), which
  erased the footfalls, and the any-motion window closed mid-walk; now LPF mode 3 (~7.5 Hz), sampling continues
  while a walk is active, and the counter gives 41 for the 40-step walk. Tuned on one walk only. Serial `W`
  dumps the last 4096 |a| samples; `N` turns night mode off until reset (tests at night); `M<n>` sets the motion
  threshold. The first 6 steps of a walk appear only once the walk is confirmed.
- Same log: the IMU never reported motion in 7 h (`motionAge` = uptime, pedometer 0) although the watch
  was picked up and its screen turned on 11 times. Any-motion on INT2 may not be firing.
- Overnight drain was 100 % -> 45 % in ~12 h (~15 mA, ~4.6 %/h on the ~320 mAh cell), about 10x what light
  sleep should cost. The log of that night was lost to a reset; suspects: failing Wi-Fi retries, motion
  wake-ups while worn, AXP2101 rails left on. Night mode, retry backoff and the extended log are in; measure
  another night (`B` before flashing), then try switching off audio rails one at a time.
- (Done in 0.4.0) BLE to the iPhone replaced Wi-Fi: time (CTS), notifications (ANCS), music (AMS), and weather /
  calendar / find-my-phone through the WatchLink app.

- Not yet tested on the wrist: step counting, raise to wake (turn > ~30° in 1.5 s, then still
  with the screen > ~44° above the horizon), and the battery drain on battery (was ~10 %/h with the screen off before 0.3.0).
- Occasional phantom swipe right reported; swipes now need 70 px and the crown is debounced.
  Check the `[nav]` lines in the serial log the next time it happens.
- Analog face still shows the step count at the bottom.
