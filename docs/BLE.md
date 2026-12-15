# Bluetooth LE: watch <-> iPhone

The watch has no Wi-Fi. Everything from the outside world comes from the iPhone over BLE:

| What | How | Needs the companion app? |
|---|---|---|
| Notifications (WhatsApp, Messages, ...) | Apple **ANCS**, watch is GATT client | No |
| Music control (Spotify, Apple Music, anything "Now Playing") | Apple **AMS**, watch is GATT client | No |
| Time and time zone | **CTS** (0x1805) on the iPhone, watch is GATT client | No |
| Weather, calendar, find-my-phone | Custom service below, companion app **WatchLink** is GATT client | Yes |

The watch is always the BLE peripheral. It advertises as `Watch-S3` with the ANCS solicitation UUID (so iOS lists
it in Settings > Bluetooth) and the custom service UUID in the scan response. Pairing is "Just Works" with LE
Secure Connections and bonding; ANCS/AMS only work on a bonded, encrypted link. The user pairs once in
Settings > Bluetooth and turns on "Share System Notifications".

The companion app does NOT scan for a new device: the watch is already connected to the phone at system level, so
the app calls `retrieveConnectedPeripherals(withServices: [service])` (falling back to a scan for the service
UUID) and connects to that peripheral. It reuses the system bond, so every characteristic of the custom service
requires encryption.

## Custom service `7e57a7c0-0001-4b1d-9a3c-5d2e8f10c4b7`

All characteristics are `7e57a7c0-00NN-4b1d-9a3c-5d2e8f10c4b7`. Every read/write requires an encrypted link.
JSON is UTF-8, max 512 bytes per write (MTU 247 negotiated; iOS does long writes for `.withResponse`).

| NN | Name | Props | Payload |
|---|---|---|---|
| 02 | notification | write | `{"app","title","subtitle"?,"body"}`: stored and shown like an ANCS notification (body up to 600 bytes UTF-8; emoji and non-Latin text are dropped) |
| 03 | weather | write | see Weather |
| 04 | time | write | 8 bytes LE: `uint32 unix UTC`, `int32 UTC offset seconds` |
| 05 | steps | read, notify | `uint32 LE` steps today |
| 06 | command | write | `{"cmd": ...}` see Commands |
| 07 | event | notify | `{"ev": ...}` see Events (watch -> app) |
| 08 | calendar | write | see Calendar |

Battery Service 0x180F / 0x2A19 (read, notify) is also exposed.

### Weather (03)

Units are the watch's internal units: **degrees F, mph**, times in minutes after local midnight.

```json
{"temp":71.2,"feels":70,"tmax":75,"tmin":60,"wind":5.1,"uv":3,"wcode":2,"humidity":40,"rainPct":10,
 "isDay":1,"sunrise":412,"sunset":1065,"utcOffset":-25200,"place":"Phoenix",
 "hours":[[14,72,2,10],...],          // up to 12: [hour 0-23, temp F, WMO code, rain %]
 "days":[[1,75,60,2,10],...]}          // up to 5: [weekday 0=Sun, hi F, lo F, WMO code, rain %]
```

`wcode` is the WMO weather code as returned by Open-Meteo. `place` (max 24 chars) is shown on the weather app.
The app must keep the JSON under 512 bytes (round numbers to integers except `temp`).

### Calendar (08)

The app sends today's and tomorrow's events (max 12, sorted by start) in one or more writes:

```json
{"seq":0,"last":false,"ev":[[1765800000,1765803600,0,"Standup","Room 2"], ...]}
```

Each event: `[start unix UTC, end unix UTC, allDay 0/1, title (max 40 chars), location (max 24 chars, may be "")]`.
`seq` 0 clears the watch's list; later writes append; `last:true` marks the list complete. The watch keeps the
list in PSRAM and drops events whose end has passed.

### Commands (06, app -> watch)

`{"cmd":"ping"}` -> `{"ev":"pong"}` · `{"cmd":"wake"}` · `{"cmd":"clear"}` (clear notifications) ·
`{"cmd":"info"}` -> `{"ev":"info","fw","batt","steps","notifs"}` · `{"cmd":"findWatch"}` (buzz/flash the screen).

### Events (07, watch -> app)

- `{"ev":"hello","fw":"x.y"}` when the app subscribes to 07.
- `{"ev":"need","what":["weather","calendar"]}` sent when the app subscribes, and then every 30 minutes while
  connected (weather) / every 60 minutes (calendar), and when the user opens the weather or calendar app on the
  watch and the data is older than 15 minutes. **This is how the iPhone app gets background time:** iOS wakes
  an app with the `bluetooth-central` background mode when a subscribed characteristic notifies.
- `{"ev":"findPhone"}`: the user tapped "Find iPhone" on the watch. The app plays a sound / posts a local
  notification.

## Apple services used as client (watch side)

- ANCS `7905F431-B5CE-4E99-A40F-4B1E122D00D0`: NS `9FBF120D-...`, CP `69D1D8F3-...`, DS `22EAC6E9-...`.
- AMS `89D3502B-0F36-433A-8EF4-C502AD55F8DC`: Remote Command `9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2`
  (write a command id, notify = list of supported commands), Entity Update `2F7CABCE-808D-411F-9A0C-BB92BA96C102`
  (write `[entity, attr...]` to register, notify `[entity, attr, flags, value...]`), Entity Attribute
  `C6B2F38C-23AB-46D8-A6AB-A3A870BBD5D7`. Register Player (0): name, playbackInfo, volume; Track (2): artist,
  album, title, duration. Commands: 0 play, 1 pause, 2 toggle, 3 next, 4 previous, 5 vol+, 6 vol-.
- CTS `1805`: Current Time `2A2B`, Local Time Information `2A0F`.
