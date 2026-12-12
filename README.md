# Smartwatch firmware

Own watchOS-inspired firmware for the **Waveshare ESP32-S3-Touch-AMOLED-1.75** (466×466 round AMOLED).
PlatformIO + Arduino core + LVGL 9. Version **0.3.0** (`FW_VERSION` in `src/watch.h`).

## Build and flash

```bash
pio run                                                   # build
pio run -t upload --upload-port /dev/cu.usbmodem1201      # flash
```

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
| `src/main.cpp` | Hardware: PMU (AXP2101), IMU (QMI8658), RTC, touch (CST9217), screen on/off, light sleep, raise to wake, steps, battery log, main loop |
| `src/disp.cpp` | CO5300 QSPI display driver (async DMA, snapshot slide transitions, sprite compositor) |
| `src/ui.cpp` | Faces (Modular, analog), app honeycomb, Control Center, navigation |
| `src/apps.cpp` | Apps: Steps, Weather, Timer, Stopwatch, Calculator, Flashlight, Wi-Fi, Settings (+ Motion test, serial `m` only) |
| `src/net.cpp` | Wi-Fi setup portal, hourly NTP + Open-Meteo weather sync (°F, mph) |
| `sim/` | Desktop simulator |

## Power design (0.3.0)

- Screen off: light sleep, CPU at 80 MHz. Wake sources: touch INT, BOOT button, IMU INT2
  (GPIO21, level change), and a timer (500 ms idle, 50 ms for 1.5 s after motion).
- QMI8658: accelerometer 62.5 Hz, hardware pedometer + any-motion on INT2. CTRL8 is forced to
  `0x92`: SensorLib's `enableMotionDetect()` also enables no-motion and significant-motion,
  which flooded INT2. A data-ready self-test at boot checks the INT2 wiring.
- Screen on: 240 MHz; after 8 s without touch it dims to 1/3 brightness and drops to 80 MHz.
- Speaker amplifier (NS4150B, GPIO46) held off. Wi-Fi only during the hourly sync.
- AXP2101 rails are logged at boot but never switched off: Waveshare publishes no rail map and
  its own example has every rail call commented out.

## Charging screen

On the charger the face is replaced by a dim (brightness 28), always-on screen: a ring around the
glass filled to the battery level with a sweeping highlight, bolt, percentage and time. A touch or
the crown shows the normal face; after the usual screen timeout it goes back to the charging
screen instead of turning off. The centre shifts a few pixels each minute against burn-in.

## Serial debug commands

`B` battery log (per minute: mV, %, % of time asleep, USB, screen, wakes), `P` IMU state
(acceleration, step counter, CTRL registers, INT2), `D` raw screenshot, `f g u` face / apps /
Control Center, `w S s t p c l i m` open apps, `A` switch analog/modular face, `C` charging screen, `y` force a sync.
The log also prints `[nav]` (every swipe and crown press), `[raise]`, `[screen]` and `[touch]` lines.

## Status and next steps (2026-12-11)

- Not yet tested on the wrist: step counting, raise to wake (turn > ~23° in 1.5 s, then still
  with the screen > ~37° above the horizon), and the battery drain on battery (was ~10 %/h with the screen off before 0.3.0).
- Occasional phantom swipe right reported; swipes now need 70 px and the crown is debounced.
  Check the `[nav]` lines in the serial log the next time it happens.
- Analog face still shows the step count at the bottom.
