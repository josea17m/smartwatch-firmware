#pragma once
// Bluetooth LE (NimBLE): iPhone notifications over ANCS, music over AMS, time over CTS, and an encrypted GATT
// service for the WatchLink app (weather, calendar, find my phone). Protocol: docs/BLE.md.
// All state below is touched from the Arduino loop task only (bleTick); the NimBLE host task just queues packets.
#include <Arduino.h>

// Text is UTF-8 limited to what the Inter notification fonts contain (Basic Latin, Latin-1, Latin Extended-A, common
// punctuation, euro): accents survive, emoji and other scripts are dropped (see cleanText in ble.cpp).
struct Notif {
  uint32_t id;         // serial number assigned by the store, never reused while the watch runs (list indexes shift, ids do not)
  uint32_t uid;        // ANCS notification uid (0 for notifications pushed by an app)
  uint32_t when;       // unix time (UTC) of the notification (ANCS date if valid, else arrival), 0 if the clock was not set
  bool fromAncs;
  bool unread;         // not seen yet on the watch (drives the red dot on the face)
  bool canClear;       // ANCS offers the negative action ("Clear") for it: clearing here clears it on the iPhone too
  uint8_t category;    // ANCS category id (1 = incoming call)
  char appId[40];      // group key: bundle id ("net.whatsapp.WhatsApp"), or the app name for notifications pushed by an app
  char app[24];        // display name: "WhatsApp", "Messages", else the last component of the bundle id
  char title[64];
  char sub[64];        // ANCS subtitle (sender inside a group chat, ...), may be empty
  char body[608];      // up to 600 bytes of message
};

enum BleLink : uint8_t { BLE_OFF, BLE_ADVERTISING, BLE_CONNECTED, BLE_PAIRED };   // PAIRED = encrypted, ANCS ready

void bleBegin();                 // call once from setup(): starts the stack if cfg.bluetooth
void bleSetEnabled(bool on);     // Settings switch: starts/stops the stack at run time
void bleTick();                  // every loop iteration: handles queued packets, notifications, battery/steps
uint32_t bleNextWorkMs();         // ms until bleTick has something to do on its own (the loop may sleep that long)
BleLink bleLink();
bool bleConnected();             // an iPhone is connected (bonded or not)
uint32_t bleConnectCount();      // connections accepted since boot (battery log column)
bool bleUp();                    // the NimBLE stack is running (advertising or connected)
int bleBondCount();
void bleForget();                // delete every bond, drop the connection, keep advertising

// Notification list, newest first, up to NOTIF_MAX (PSRAM).
#define NOTIF_MAX 40
int notifCount();
const Notif *notifAt(int i);
int notifIndexOfId(uint32_t id);   // -1 if it is gone
uint32_t notifRevision();          // changes whenever the list changes (UI refresh)
int notifUnread();                 // how many are unread
void notifMarkRead(uint32_t id);   // id 0 = all
void notifClear();                 // local only
void notifRemoveAt(int i);         // local only
void notifClearAt(int i);          // remove, and tell the iPhone (ANCS negative action) if the notification supports it
void notifClearAll();              // same for every notification

// ---- WatchLink app (docs/BLE.md) ----
bool bleAppLinked();                     // the app subscribed to the event characteristic (link is encrypted)
enum : uint8_t { NEED_WEATHER = 1, NEED_CALENDAR = 2 };
void bleAskPhone(uint8_t what);          // {"ev":"need",...} now (at most once per 10 s per kind)
void bleAskPhoneIfStale(uint8_t what);   // same, only if the data is missing or older than 15 min
bool bleFindPhone();                     // {"ev":"findPhone"}; false if the app is not linked
uint32_t bleFindPhoneSentAt();           // millis() of the last findPhone, 0 = never (UI feedback)

// Calendar (characteristic 08): today's and tomorrow's events, sorted by start. Events that ended are dropped.
#define CAL_MAX 12
struct CalEvent { uint32_t start, end; bool allDay; char title[44]; char loc[28]; };
int calCount();
const CalEvent *calAt(int i);
bool calKnown();                         // a complete list was received since boot
uint32_t calUpdatedAt();                 // millis() of the last complete list

// ---- Music (Apple Media Service) ----
struct MusicState {
  bool linked;                // AMS found and subscribed on this link
  bool known;                 // the iPhone reported a player or a track
  bool playing;
  char player[24], title[64], artist[48];
  uint32_t durationS;         // 0 = unknown
  int volume;                 // 0-100, -1 unknown
  float elapsedS, rate;       // position at elapsedAtMs, playback rate (1 = normal)
  uint32_t elapsedAtMs;
  uint32_t changedAt;         // millis() of the last update: the UI redraws when it changes
};
const MusicState &musicState();
float musicElapsed();                    // current position in seconds, 0 if unknown
enum MusicCmd : uint8_t { MC_PLAY = 0, MC_PAUSE = 1, MC_TOGGLE = 2, MC_NEXT = 3, MC_PREV = 4, MC_VOL_UP = 5, MC_VOL_DOWN = 6 };
void musicCommand(MusicCmd c);

void bleHeapLog(const char *tag);   // prints internal/PSRAM heap to serial
void bleDebug(char c);              // serial test hooks: 'E' toggle Bluetooth, 'X' fake notification, 'S' status

// Provided by main.cpp / ui.cpp
bool hwNightQuiet();                                                      // 23:00-07:00 by the watch clock
bool hwScreenOn();
void uiNotifPopup(uint32_t id);                                           // "long look" card for a notification just stored (notif.cpp)
void uiNotifDismiss();
