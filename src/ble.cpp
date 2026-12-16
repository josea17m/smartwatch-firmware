// Bluetooth LE with NimBLE-Arduino. Four jobs:
//  1. GATT *client* of the iPhone's Apple Notification Center Service (ANCS): notifications with no iPhone app.
//     The watch is the BLE peripheral (it advertises the ANCS solicitation UUID so iOS lists it in Settings >
//     Bluetooth); once the link is bonded and encrypted it discovers ANCS on the phone and subscribes.
//     If ANCS is not there (Share System Notifications off, ...) discovery is retried with a back-off and again
//     on Service Changed / re-encryption, instead of giving up.
//  2. GATT client of the Apple Media Service (AMS): now playing + remote commands (Music app).
//  3. GATT client of the iPhone's Current Time Service (CTS): sets the clock + RTC (there is no Wi-Fi/NTP).
//  4. GATT *server*: an encrypted-only service for the WatchLink app (notification / weather / time / steps /
//     command / event / calendar) and the standard Battery Service. Protocol: docs/BLE.md.
// NimBLE callbacks run in the host task and only copy packets into a ring; bleTick() (Arduino loop task) does the
// parsing, the notification list and the UI calls. ANCS discovery uses the raw NimBLE GATT client calls because the
// Arduino NimBLEClient cannot adopt a connection the phone opened to us.
// ANCS protocol: Apple "Apple Notification Center Service Specification" (public). Ideas about the overall flow
// (peripheral + solicitation, bond first, then discover) were cross-checked against github.com/gpont/twatch-s3 (GPL-3.0);
// no code was copied.
#include "ble.h"
#include "watch.h"
#include "host/ble_gap.h"
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <sys/time.h>

// ---------- UUIDs ----------
// Watch service (custom base 7e57a7c0-xxxx-4b1d-9a3c-5d2e8f10c4b7). Keep in sync with swift/WatchLink.swift.
#define U_SVC     "7e57a7c0-0001-4b1d-9a3c-5d2e8f10c4b7"
#define U_NOTIF   "7e57a7c0-0002-4b1d-9a3c-5d2e8f10c4b7"
#define U_WEATHER "7e57a7c0-0003-4b1d-9a3c-5d2e8f10c4b7"
#define U_TIME    "7e57a7c0-0004-4b1d-9a3c-5d2e8f10c4b7"
#define U_STEPS   "7e57a7c0-0005-4b1d-9a3c-5d2e8f10c4b7"
#define U_CMD     "7e57a7c0-0006-4b1d-9a3c-5d2e8f10c4b7"
#define U_EVENT   "7e57a7c0-0007-4b1d-9a3c-5d2e8f10c4b7"
#define U_CAL     "7e57a7c0-0008-4b1d-9a3c-5d2e8f10c4b7"
// Apple ANCS
#define U_ANCS    "7905F431-B5CE-4E99-A40F-4B1E122D00D0"
#define U_ANCS_NS "9FBF120D-6301-42D9-8C58-25E699A21DBD"   // Notification Source (notify)
#define U_ANCS_CP "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9"   // Control Point (write)
#define U_ANCS_DS "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB"   // Data Source (notify)
// Apple AMS
#define U_AMS     "89D3502B-0F36-433A-8EF4-C502AD55F8DC"
#define U_AMS_RC  "9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2"   // Remote Command (write, notify: supported commands)
#define U_AMS_EU  "2F7CABCE-808D-411F-9A0C-BB92BA96C102"   // Entity Update (write to register, notify values)

#define BLE_NAME "Watch-S3"
#define PKT_MAX 512
#define RING_N 12

// ---------- queue between the NimBLE host task and the loop task ----------
enum PktKind : uint8_t { K_NOTIF, K_WEATHER, K_TIME, K_CMD, K_CAL, K_ANCS_NS, K_ANCS_DS, K_ANCS_CP_ERR, K_CTS_TIME, K_CTS_LTI, K_AMS_EU, K_SVC_CHANGED };
struct Pkt { uint8_t kind; uint16_t len; uint8_t d[PKT_MAX]; };
static Pkt *ring = nullptr;                    // PSRAM
static volatile uint8_t ringW = 0, ringR = 0;  // single producer (host task), single consumer (loop task)
static volatile uint32_t ringDrops = 0;

static void ringPush(uint8_t kind, const uint8_t *d, size_t n) {
  if (!ring) return;
  const uint8_t w = ringW, nx = (w + 1) % RING_N;
  if (nx == ringR) { ringDrops = ringDrops + 1; return; }
  if (n > PKT_MAX) n = PKT_MAX;
  ring[w].kind = kind;
  ring[w].len = n;
  if (n) memcpy(ring[w].d, d, n);
  __sync_synchronize();
  ringW = nx;
  hwKickLoop();   // the loop may be parked in a long sleep: handle the packet now
}
static Pkt *ringPeek() { return ringR == ringW ? nullptr : &ring[ringR]; }
static void ringPop() { __sync_synchronize(); ringR = (ringR + 1) % RING_N; }

// ---------- notification list (PSRAM, newest first) ----------
static Notif *store = nullptr;
static int nStore = 0;
static uint32_t nextNotifId = 1, notifRev = 0;

// ANCS actions to send ("negative action" = Clear), drained from bleTick when the control point is free
static uint32_t actQ[16];
static int nActQ = 0;
static void ancsQueueClear(const Notif &n) {
  if (!n.fromAncs || !n.canClear || nActQ == 16) return;
  actQ[nActQ++] = n.uid;
}

int notifCount() { return nStore; }
const Notif *notifAt(int i) { return i >= 0 && i < nStore ? &store[i] : nullptr; }
int notifIndexOfId(uint32_t id) {
  for (int i = 0; i < nStore; i++) if (store[i].id == id) return i;
  return -1;
}
uint32_t notifRevision() { return notifRev; }
int notifUnread() {
  int n = 0;
  for (int i = 0; i < nStore; i++) n += store[i].unread;
  return n;
}
void notifMarkRead(uint32_t id) {
  for (int i = 0; i < nStore; i++) if (!id || store[i].id == id) store[i].unread = false;
}
void notifClear() { nStore = 0; notifRev++; }
void notifRemoveAt(int i) {
  if (i < 0 || i >= nStore) return;
  memmove(&store[i], &store[i + 1], (nStore - i - 1) * sizeof(Notif));
  nStore--;
  notifRev++;
}
void notifClearAt(int i) {
  if (i < 0 || i >= nStore) return;
  ancsQueueClear(store[i]);
  notifRemoveAt(i);
}
void notifClearAll() {
  for (int i = 0; i < nStore; i++) ancsQueueClear(store[i]);
  notifClear();
}
static void notifRemoveUid(uint32_t uid) {
  for (int i = 0; i < nStore; i++) if (store[i].fromAncs && store[i].uid == uid) { notifRemoveAt(i); return; }
}
static int notifFindUid(uint32_t uid) {
  for (int i = 0; i < nStore; i++) if (store[i].fromAncs && store[i].uid == uid) return i;
  return -1;
}
// Returns the id the notification got. A modified ANCS notification keeps its place, id and unread state.
static uint32_t notifAdd(Notif n) {
  if (!store) return 0;
  const int at = n.fromAncs ? notifFindUid(n.uid) : -1;
  notifRev++;
  if (at >= 0) { n.id = store[at].id; n.unread = store[at].unread; store[at] = n; return n.id; }
  n.id = nextNotifId++;
  if (nStore == NOTIF_MAX) nStore--;        // full: the oldest falls off
  memmove(&store[1], &store[0], nStore * sizeof(Notif));
  store[0] = n;
  nStore++;
  return n.id;
}

// ---------- calendar (characteristic 08), PSRAM ----------
static CalEvent *calStore = nullptr;
static int nCal = 0;
static bool calIsKnown = false;
static uint32_t calUpdMs = 0;

static void calPurge() {   // drop events that ended
  const time_t now = time(nullptr);
  if (now < 1767225600) return;   // clock not set
  int w = 0;
  for (int i = 0; i < nCal; i++) if (calStore[i].end > (uint32_t)now) calStore[w++] = calStore[i];
  nCal = w;
}
int calCount() { if (!calStore) return 0; calPurge(); return nCal; }
const CalEvent *calAt(int i) { return calStore && i >= 0 && i < nCal ? &calStore[i] : nullptr; }
bool calKnown() { return calIsKnown; }
uint32_t calUpdatedAt() { return calUpdMs; }

// ---------- text ----------
// The notification fonts (src/fonts/inter_*) hold Basic Latin, Latin-1, Latin Extended-A and a few punctuation marks and
// symbols. Text is kept as UTF-8 when every character is in the font; emoji, other scripts, controls and joiners are
// dropped (a run of them leaves nothing; text that was only symbols becomes a bullet so the row is not empty).
static bool inNotifFont(uint32_t c) {
  if ((c >= 0x21 && c <= 0x7E) || (c >= 0xA1 && c <= 0x17F && c != 0xAD)) return true;
  switch (c) {
    case 0x2013: case 0x2014: case 0x2018: case 0x2019: case 0x201A: case 0x201C: case 0x201D: case 0x201E:
    case 0x2022: case 0x2026: case 0x2039: case 0x203A: case 0x20AC: case 0x2122: case 0x2212: return true;
  }
  return false;
}
static size_t putUtf8(char *out, uint32_t c) {
  if (c < 0x80) { out[0] = (char)c; return 1; }
  if (c < 0x800) { out[0] = (char)(0xC0 | c >> 6); out[1] = (char)(0x80 | (c & 0x3F)); return 2; }
  out[0] = (char)(0xE0 | c >> 12); out[1] = (char)(0x80 | ((c >> 6) & 0x3F)); out[2] = (char)(0x80 | (c & 0x3F));
  return 3;
}
static void cleanText(const uint8_t *in, size_t n, char *out, size_t cap, bool keepNl) {
  size_t o = 0;
  bool space = false, dropped = false;
  for (size_t i = 0; i < n && in[i] && o + 5 < cap;) {
    uint32_t c = in[i];
    size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (i + len > n) break;
    if (len > 1) {
      c &= 0xFF >> (len + 1);
      for (size_t k = 1; k < len; k++) c = (c << 6) | (in[i + k] & 0x3F);
    }
    i += len;
    if (c == '\n' || c == 0x2028 || c == 0x2029) { if (keepNl) { if (o > 0 && out[o - 1] != '\n') { out[o++] = '\n'; space = false; } } else space = true; continue; }
    if (c == '\t' || c == ' ' || c == 0xA0 || c == 0x2009 || c == 0x202F) { space = true; continue; }
    if (c >= 0x2010 && c <= 0x2012) c = '-';
    else if (c == 0x2015) c = 0x2014;
    if (!inNotifFont(c)) { if (c >= 0x80 && c != 0xFE0F && c != 0x200D && c != 0x200B && !(c >= 0x1F3FB && c <= 0x1F3FF)) dropped = true; continue; }
    if (space && o > 0 && out[o - 1] != '\n') out[o++] = ' ';
    space = false;
    o += putUtf8(out + o, c);
  }
  while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\n')) o--;
  if (o == 0 && dropped && cap > 4) { o = putUtf8(out, 0x2022); }
  out[o] = 0;
}

static const char *knownApp(const char *id) {
  struct KA { const char *id, *name; };
  static const KA T[] = {
      {"net.whatsapp.WhatsApp", "WhatsApp"}, {"com.apple.MobileSMS", "Messages"}, {"com.apple.mobilemail", "Mail"},
      {"com.apple.mobilephone", "Phone"}, {"com.apple.facetime", "FaceTime"}, {"com.apple.mobilecal", "Calendar"},
      {"com.apple.reminders", "Reminders"}, {"ph.telegra.Telegraph", "Telegram"}, {"com.google.Gmail", "Gmail"},
      {"com.tinyspeck.chatlyio", "Slack"}, {"com.burbn.instagram", "Instagram"}, {"com.apple.Passbook", "Wallet"},
  };
  for (const KA &k : T) if (!strcmp(id, k.id)) return k.name;
  return nullptr;
}
// "com.foo.Bar" -> "Bar"; names without dots stay as they are.
static void appDisplayName(const char *id, char *out, size_t cap) {
  if (const char *k = knownApp(id)) { strlcpy(out, k, cap); return; }
  const char *dot = strrchr(id, '.');
  strlcpy(out, dot && dot[1] ? dot + 1 : id, cap);
}

// ---------- state ----------
static bool up = false;                       // NimBLE stack running
static NimBLEServer *srv = nullptr;
static NimBLECharacteristic *chBatt, *chSteps, *chEvent;
static volatile uint16_t connHandle = BLE_HS_CONN_HANDLE_NONE;
static volatile bool encrypted = false;
static uint32_t tConnected = 0;
static bool paramsSent = false;
static struct ble_gap_event_listener gapListener;

// ANCS client
static struct {
  uint16_t svcStart, svcEnd, nsVal, nsCccd, cpVal, dsVal, dsCccd;
  bool found, subscribed;
} A;
// AMS client
static struct {
  uint16_t svcStart, svcEnd, rcVal, rcCccd, euVal, euCccd;
  bool found, subscribed;
} M;
// GATT service (0x1801): Service Changed tells us the phone's database changed (Share System Notifications toggled...)
static struct { uint16_t svcStart, svcEnd, val; bool subscribed; } SC;
static bool discStarted = false;
// Discovery chain, run by host-task callbacks: 1 ANCS, 2 AMS, 3 Service Changed, 4 CTS, 5 finished.
static volatile uint8_t discPhase = 0;
static uint32_t discStartedAt = 0;
static volatile bool discFinished = false;       // set by the chain, consumed by bleTick
static volatile bool rediscoverReq = false;      // Service Changed indication received
static uint32_t ancsRetryAt = 0;                 // millis(), 0 = none scheduled
static uint8_t ancsTries = 0;
static uint32_t ancsBackoffUntil = 0;            // a control point write was refused (busy): try again shortly
static volatile uint16_t connMtu = 23;
static uint32_t connectCount = 0;
static volatile bool subEvents = false;          // the app subscribed to characteristic 07
static volatile bool helloPending = false;
static uint32_t tAppLinked = 0;
static uint32_t nextNeedWx = 0, nextNeedCal = 0, lastAskWx = 0, lastAskCal = 0, findPhoneAt = 0;
static MusicState music;
static void discNext(uint16_t conn);
static void evClear();
// CTS client
static struct { uint16_t svcStart, svcEnd, timeVal, ltiVal; bool ready; } C;
static bool ltiValid = false;
static int8_t ltiTz = 0;
static uint8_t ltiDst = 0;
static uint32_t ctsNextAt = 0;
// ANCS request pipeline (loop task)
struct Pend { uint32_t uid; uint8_t flags, cat; };
static Pend pend[24];
static int nPend = 0;
static bool inflight = false;
static Pend cur;
static uint32_t inflightAt = 0;
#define DS_MAX 2048
static uint8_t *dsBuf = nullptr;              // PSRAM, 2 KB: one Data Source response (title+subtitle+600 B message+date ~ 0.8 KB)
static size_t dsLen = 0;

static void uuid128(ble_uuid_any_t &u, const char *s) {   // text form -> NimBLE little-endian bytes
  uint8_t be[16];
  int n = 0;
  for (; *s && n < 16; s++) {
    if (*s == '-') continue;
    auto hv = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    be[n++] = hv(s[0]) << 4 | hv(s[1]);
    s++;
  }
  u.u.type = BLE_UUID_TYPE_128;
  for (int i = 0; i < 16; i++) u.u128.value[i] = be[15 - i];
}
static bool uuidIs(const ble_uuid_any_t &u, const char *text) {
  ble_uuid_any_t t;
  uuid128(t, text);
  return ble_uuid_cmp(&u.u, &t.u) == 0;
}
static bool uuidIs16(const ble_uuid_any_t &u, uint16_t v) {
  return u.u.type == BLE_UUID_TYPE_16 && u.u16.value == v;
}

void bleHeapLog(const char *tag) {
  Serial.printf("[heap] %s: internal free %u, largest block %u, min ever %u; PSRAM free %u\n", tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// ---------- GATT client: CTS (runs in the host task, never blocks) ----------
static int ctsReadCb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg) {
  if (err->status != 0 || !attr || !attr->om) { Serial.printf("[cts] read failed %d\n", err->status); return 0; }
  uint8_t buf[16];
  const int n = OS_MBUF_PKTLEN(attr->om);
  if (n > (int)sizeof buf) return 0;
  os_mbuf_copydata(attr->om, 0, n, buf);
  ringPush((uintptr_t)arg == 1 ? K_CTS_LTI : K_CTS_TIME, buf, n);
  if ((uintptr_t)arg == 1 && C.timeVal) ble_gattc_read(conn, C.timeVal, ctsReadCb, (void *)2);   // LTI first, then the time
  return 0;
}
static void ctsRead() {
  const uint16_t conn = connHandle;
  if (conn == BLE_HS_CONN_HANDLE_NONE || !C.ready) return;
  if (C.ltiVal) ble_gattc_read(conn, C.ltiVal, ctsReadCb, (void *)1);
  else if (C.timeVal) ble_gattc_read(conn, C.timeVal, ctsReadCb, (void *)2);
}
static int ctsChrCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
  if (err->status == 0) {
    if (uuidIs16(chr->uuid, 0x2A2B)) C.timeVal = chr->val_handle;
    else if (uuidIs16(chr->uuid, 0x2A0F)) C.ltiVal = chr->val_handle;
  } else if (err->status == BLE_HS_EDONE) {
    Serial.printf("[cts] ready (time handle %u, local time info %u)\n", C.timeVal, C.ltiVal);
    C.ready = C.timeVal != 0;
    ctsRead();
    discNext(conn);   // last phase: nothing else is started on this link by the chain
  } else discNext(conn);
  return 0;
}
static int ctsSvcCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
  if (err->status == 0) { C.svcStart = svc->start_handle; C.svcEnd = svc->end_handle; }
  else if (err->status == BLE_HS_EDONE) {
    if (C.svcStart) ble_gattc_disc_all_chrs(conn, C.svcStart, C.svcEnd, ctsChrCb, nullptr);
    else { Serial.println("[cts] service not found on the phone"); discNext(conn); }
  } else discNext(conn);
  return 0;
}

// ---------- GATT client: discovery chain (host task callbacks, never block) ----------
// Phases: 1 ANCS, 2 AMS, 3 Service Changed, 4 CTS, 5 finished. Every callback ends in discNext(), also on errors,
// so one missing service never stops the others. Everything is logged; "S" over serial shows the result.
static void discNext(uint16_t conn);
static void ancsDiscover(uint16_t conn);
static void amsDiscover(uint16_t conn);
static void scDiscover(uint16_t conn);

static void logGattErr(const char *tag, const char *what, const struct ble_gatt_error *err) {
  // 0x0105-0x010F are ATT errors (0x0105 insufficient authentication, 0x010F insufficient encryption)
  Serial.printf("[%s] %s failed: status %d (att 0x%02x)\n", tag, what, err->status, err->status >= 0x100 ? err->status - 0x100 : 0);
}

static void startCts(uint16_t conn) {
  memset(&C, 0, sizeof C);
  static const ble_uuid16_t cts = BLE_UUID16_INIT(0x1805);
  const int rc = ble_gattc_disc_svc_by_uuid(conn, &cts.u, ctsSvcCb, nullptr);
  Serial.printf("[cts] discovering (rc %d)\n", rc);
  if (rc != 0) discNext(conn);
}

// --- ANCS ---
static int subCb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg) {
  const uintptr_t step = (uintptr_t)arg;   // 1: Notification Source done, 2: Data Source done
  if (err->status != 0) { logGattErr("ancs", step == 1 ? "subscribe to Notification Source" : "subscribe to Data Source", err); discNext(conn); return 0; }
  if (step == 1) {
    Serial.println("[ancs] Notification Source subscribed");
    static const uint8_t on[2] = {1, 0};
    const int rc = ble_gattc_write_flat(conn, A.dsCccd, on, 2, subCb, (void *)2);
    if (rc != 0) { Serial.printf("[ancs] Data Source write rc %d\n", rc); discNext(conn); }
  } else {
    A.subscribed = true;
    Serial.println("[ancs] subscribed: notifications will arrive");
    discNext(conn);
  }
  return 0;
}
// NimBLE's descriptor discovery reports the start handle as "chrVal", not each descriptor's characteristic, so
// a descriptor belongs to the characteristic with the highest value handle below it.
static uint16_t dscOwner(uint16_t h, std::initializer_list<uint16_t> vals) {
  uint16_t best = 0;
  for (uint16_t v : vals) if (v && v < h && v > best) best = v;
  return best;
}
static int ancsDscCb(uint16_t conn, const struct ble_gatt_error *err, uint16_t chrVal, const struct ble_gatt_dsc *dsc, void *) {
  if (err->status == 0) {
    if (uuidIs16(dsc->uuid, 0x2902)) {
      const uint16_t own = dscOwner(dsc->handle, {A.nsVal, A.cpVal, A.dsVal});
      if (own == A.nsVal) A.nsCccd = dsc->handle;
      else if (own == A.dsVal) A.dsCccd = dsc->handle;
    }
  } else if (err->status == BLE_HS_EDONE) {
    Serial.printf("[ancs] descriptors: NS cccd %u, DS cccd %u, CP %u\n", A.nsCccd, A.dsCccd, A.cpVal);
    if (A.nsCccd && A.dsCccd && A.cpVal) {
      static const uint8_t on[2] = {1, 0};
      const int rc = ble_gattc_write_flat(conn, A.nsCccd, on, 2, subCb, (void *)1);
      if (rc != 0) { Serial.printf("[ancs] Notification Source write rc %d\n", rc); discNext(conn); }
    } else { Serial.println("[ancs] characteristics incomplete"); discNext(conn); }
  } else { logGattErr("ancs", "descriptor discovery", err); discNext(conn); }
  return 0;
}
static int ancsChrCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
  if (err->status == 0) {
    if (uuidIs(chr->uuid, U_ANCS_NS)) A.nsVal = chr->val_handle;
    else if (uuidIs(chr->uuid, U_ANCS_CP)) A.cpVal = chr->val_handle;
    else if (uuidIs(chr->uuid, U_ANCS_DS)) A.dsVal = chr->val_handle;
  } else if (err->status == BLE_HS_EDONE) {
    Serial.printf("[ancs] characteristics: NS %u, CP %u, DS %u\n", A.nsVal, A.cpVal, A.dsVal);
    const int rc = ble_gattc_disc_all_dscs(conn, A.svcStart, A.svcEnd, ancsDscCb, nullptr);
    if (rc != 0) { Serial.printf("[ancs] descriptor discovery rc %d\n", rc); discNext(conn); }
  } else { logGattErr("ancs", "characteristic discovery", err); discNext(conn); }
  return 0;
}
static int ancsSvcCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
  if (err->status == 0) { A.svcStart = svc->start_handle; A.svcEnd = svc->end_handle; A.found = true; }
  else if (err->status == BLE_HS_EDONE) {
    if (A.found) {
      Serial.printf("[ancs] service found (handles %u-%u)\n", A.svcStart, A.svcEnd);
      const int rc = ble_gattc_disc_all_chrs(conn, A.svcStart, A.svcEnd, ancsChrCb, nullptr);
      if (rc != 0) { Serial.printf("[ancs] characteristic discovery rc %d\n", rc); discNext(conn); }
    } else {
      Serial.println("[ancs] service NOT found (is Share System Notifications on for this device? will retry)");
      discNext(conn);
    }
  } else { logGattErr("ancs", "service discovery", err); discNext(conn); }
  return 0;
}
static void ancsDiscover(uint16_t conn) {
  memset(&A, 0, sizeof A);
  ble_uuid_any_t u;
  uuid128(u, U_ANCS);
  const int rc = ble_gattc_disc_svc_by_uuid(conn, &u.u, ancsSvcCb, nullptr);
  Serial.printf("[ancs] discovering (rc %d)\n", rc);
  if (rc != 0) discNext(conn);
}

// --- AMS ---
static int amsRegCb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *arg) {
  const uintptr_t step = (uintptr_t)arg;   // 1: player registered, 2: track registered
  if (err->status != 0) { logGattErr("ams", step == 1 ? "register Player" : "register Track", err); discNext(conn); return 0; }
  if (step == 1) {
    static const uint8_t trk[] = {2, 0, 2, 3};   // Track: artist, title, duration
    const int rc = ble_gattc_write_flat(conn, M.euVal, trk, sizeof trk, amsRegCb, (void *)2);
    if (rc != 0) { Serial.printf("[ams] register Track rc %d\n", rc); discNext(conn); }
  } else {
    M.subscribed = true;
    Serial.println("[ams] registered Player(name, playbackInfo, volume) + Track(artist, title, duration)");
    discNext(conn);
  }
  return 0;
}
static int amsSubCb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *arg) {
  const uintptr_t step = (uintptr_t)arg;   // 1: Remote Command subscribed (optional), 2: Entity Update subscribed
  if (step == 1) {
    if (err->status != 0) logGattErr("ams", "subscribe to Remote Command (continuing)", err);
    static const uint8_t on[2] = {1, 0};
    const int rc = ble_gattc_write_flat(conn, M.euCccd, on, 2, amsSubCb, (void *)2);
    if (rc != 0) { Serial.printf("[ams] Entity Update write rc %d\n", rc); discNext(conn); }
    return 0;
  }
  if (err->status != 0) { logGattErr("ams", "subscribe to Entity Update", err); discNext(conn); return 0; }
  Serial.println("[ams] Entity Update subscribed");
  static const uint8_t plr[] = {0, 0, 1, 2};   // Player: name, playback info, volume
  const int rc = ble_gattc_write_flat(conn, M.euVal, plr, sizeof plr, amsRegCb, (void *)1);
  if (rc != 0) { Serial.printf("[ams] register Player rc %d\n", rc); discNext(conn); }
  return 0;
}
static int amsDscCb(uint16_t conn, const struct ble_gatt_error *err, uint16_t chrVal, const struct ble_gatt_dsc *dsc, void *) {
  if (err->status == 0) {
    if (uuidIs16(dsc->uuid, 0x2902)) {
      const uint16_t own = dscOwner(dsc->handle, {M.rcVal, M.euVal});
      if (own == M.rcVal) M.rcCccd = dsc->handle;
      else if (own == M.euVal) M.euCccd = dsc->handle;
    }
  } else if (err->status == BLE_HS_EDONE) {
    Serial.printf("[ams] descriptors: RC cccd %u, EU cccd %u\n", M.rcCccd, M.euCccd);
    if (M.euCccd && M.euVal) {
      static const uint8_t on[2] = {1, 0};
      const int rc = ble_gattc_write_flat(conn, M.rcCccd ? M.rcCccd : M.euCccd, on, 2, amsSubCb, (void *)(M.rcCccd ? 1 : 2));
      if (rc != 0) { Serial.printf("[ams] subscribe rc %d\n", rc); discNext(conn); }
    } else { Serial.println("[ams] characteristics incomplete"); discNext(conn); }
  } else { logGattErr("ams", "descriptor discovery", err); discNext(conn); }
  return 0;
}
static int amsChrCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
  if (err->status == 0) {
    if (uuidIs(chr->uuid, U_AMS_RC)) M.rcVal = chr->val_handle;
    else if (uuidIs(chr->uuid, U_AMS_EU)) M.euVal = chr->val_handle;
  } else if (err->status == BLE_HS_EDONE) {
    Serial.printf("[ams] characteristics: RC %u, EU %u\n", M.rcVal, M.euVal);
    const int rc = ble_gattc_disc_all_dscs(conn, M.svcStart, M.svcEnd, amsDscCb, nullptr);
    if (rc != 0) { Serial.printf("[ams] descriptor discovery rc %d\n", rc); discNext(conn); }
  } else { logGattErr("ams", "characteristic discovery", err); discNext(conn); }
  return 0;
}
static int amsSvcCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
  if (err->status == 0) { M.svcStart = svc->start_handle; M.svcEnd = svc->end_handle; M.found = true; }
  else if (err->status == BLE_HS_EDONE) {
    if (M.found) {
      Serial.printf("[ams] service found (handles %u-%u)\n", M.svcStart, M.svcEnd);
      const int rc = ble_gattc_disc_all_chrs(conn, M.svcStart, M.svcEnd, amsChrCb, nullptr);
      if (rc != 0) { Serial.printf("[ams] characteristic discovery rc %d\n", rc); discNext(conn); }
    } else { Serial.println("[ams] service not found on the phone"); discNext(conn); }
  } else { logGattErr("ams", "service discovery", err); discNext(conn); }
  return 0;
}
static void amsDiscover(uint16_t conn) {
  memset(&M, 0, sizeof M);
  ble_uuid_any_t u;
  uuid128(u, U_AMS);
  const int rc = ble_gattc_disc_svc_by_uuid(conn, &u.u, amsSvcCb, nullptr);
  Serial.printf("[ams] discovering (rc %d)\n", rc);
  if (rc != 0) discNext(conn);
}

// --- GATT Service Changed: the phone tells us when its attribute table changed ---
static int scSubCb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *) {
  if (err->status != 0) logGattErr("gatt", "subscribe to Service Changed", err);
  else { SC.subscribed = true; Serial.println("[gatt] Service Changed subscribed"); }
  discNext(conn);
  return 0;
}
static int scChrCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
  if (err->status == 0) {
    if (uuidIs16(chr->uuid, 0x2A05)) SC.val = chr->val_handle;
  } else if (err->status == BLE_HS_EDONE) {
    if (SC.val) {
      static const uint8_t ind[2] = {2, 0};   // indications; the CCCD sits right behind the value
      const int rc = ble_gattc_write_flat(conn, SC.val + 1, ind, 2, scSubCb, nullptr);
      if (rc != 0) { Serial.printf("[gatt] Service Changed write rc %d\n", rc); discNext(conn); }
    } else { Serial.println("[gatt] Service Changed characteristic not found"); discNext(conn); }
  } else discNext(conn);
  return 0;
}
static int scSvcCb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
  if (err->status == 0) { SC.svcStart = svc->start_handle; SC.svcEnd = svc->end_handle; }
  else if (err->status == BLE_HS_EDONE) {
    if (SC.svcStart) {
      const int rc = ble_gattc_disc_all_chrs(conn, SC.svcStart, SC.svcEnd, scChrCb, nullptr);
      if (rc != 0) { Serial.printf("[gatt] characteristic discovery rc %d\n", rc); discNext(conn); }
    } else discNext(conn);
  } else discNext(conn);
  return 0;
}
static void scDiscover(uint16_t conn) {
  memset(&SC, 0, sizeof SC);
  static const ble_uuid16_t gatt = BLE_UUID16_INIT(0x1801);
  const int rc = ble_gattc_disc_svc_by_uuid(conn, &gatt.u, scSvcCb, nullptr);
  if (rc != 0) { Serial.printf("[gatt] discovery rc %d\n", rc); discNext(conn); }
}

static void discNext(uint16_t conn) {
  if (conn != connHandle) return;   // the link went away while a callback was in flight
  discPhase = discPhase + 1;
  switch (discPhase) {
    case 1: ancsDiscover(conn); break;
    case 2: amsDiscover(conn); break;
    case 3: scDiscover(conn); break;
    case 4: startCts(conn); break;
    default:
      discPhase = 5;
      discFinished = true;
      hwKickLoop();
  }
}
static void startDiscovery(uint16_t conn) {
  if (discStarted) return;
  discStarted = true;
  discPhase = 0;
  discFinished = false;
  discStartedAt = millis();
  Serial.println("[ble] starting service discovery (ANCS, AMS, Service Changed, CTS)");
  discNext(conn);
}

static int gapListenerCb(struct ble_gap_event *ev, void *) {
  if (ev->type == BLE_GAP_EVENT_NOTIFY_RX) {
    uint8_t buf[PKT_MAX];
    const int n = min<int>(OS_MBUF_PKTLEN(ev->notify_rx.om), sizeof buf);
    os_mbuf_copydata(ev->notify_rx.om, 0, n, buf);
    const uint16_t h = ev->notify_rx.attr_handle;
    if (A.nsVal && h == A.nsVal) ringPush(K_ANCS_NS, buf, n);
    else if (A.dsVal && h == A.dsVal) ringPush(K_ANCS_DS, buf, n);
    else if (M.euVal && h == M.euVal) ringPush(K_AMS_EU, buf, n);
    else if (SC.val && h == SC.val) ringPush(K_SVC_CHANGED, buf, n);
  }
  return 0;
}

static int cpWriteCb(uint16_t, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *) {
  if (err->status != 0) ringPush(K_ANCS_CP_ERR, nullptr, 0);
  return 0;
}

// ---------- server callbacks ----------
static void resetLinkState() {
  discStarted = false;
  discPhase = 0;
  discFinished = false;
  rediscoverReq = false;
  ancsRetryAt = 0;
  ancsTries = 0;
  ancsBackoffUntil = 0;
  subEvents = false;
  helloPending = false;
  connMtu = 23;
  evClear();
  memset(&music, 0, sizeof music);
  music.volume = -1;
  memset(&A, 0, sizeof A);
  memset(&M, 0, sizeof M);
  memset(&SC, 0, sizeof SC);
  memset(&C, 0, sizeof C);
}

static bool repairTried = false;   // one automatic re-pair per connection after a failed encryption

struct ServerCb : NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, NimBLEConnInfo &ci) override {
    connHandle = ci.getConnHandle();
    encrypted = ci.isEncrypted();
    tConnected = millis();
    paramsSent = false;
    connectCount++;
    repairTried = false;
    resetLinkState();
    Serial.printf("[ble] connected %s, encrypted=%d\n", ci.getAddress().toString().c_str(), encrypted);
    if (encrypted) startDiscovery(connHandle);
    else NimBLEDevice::startSecurity(connHandle);   // iOS only keeps ANCS links that are bonded
  }
  void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int reason) override {
    Serial.printf("[ble] disconnected, reason 0x%x\n", reason);
    connHandle = BLE_HS_CONN_HANDLE_NONE;
    encrypted = false;
    resetLinkState();
    inflight = false;
    nPend = 0;
    if (!NimBLEDevice::getAdvertising()->isAdvertising()) NimBLEDevice::getAdvertising()->start();
  }
  void onAuthenticationComplete(NimBLEConnInfo &ci) override {
    encrypted = ci.isEncrypted();
    Serial.printf("[ble] auth complete: encrypted=%d bonded=%d\n", ci.isEncrypted(), ci.isBonded());
    if (!ci.isEncrypted()) {
      // Typical cause: the iPhone "forgot" the watch but the watch still holds the old keys, so encrypting with
      // them fails ("PIN or key missing"). Drop this peer's bond and pair again from scratch, once per link.
      if (!repairTried) {
        repairTried = true;
        const NimBLEAddress peer = ci.getIdAddress();
        const bool had = NimBLEDevice::isBonded(peer);
        if (had) NimBLEDevice::deleteBond(peer);
        Serial.printf("[ble] encryption failed: %s, pairing again\n", had ? "stale bond deleted" : "no bond");
        NimBLEDevice::startSecurity(ci.getConnHandle());
      }
      return;
    }
    if (!discStarted) startDiscovery(ci.getConnHandle());
    else if (discPhase >= 5 && !A.subscribed) { Serial.println("[ble] re-encrypted: ANCS retry now"); ancsRetryAt = millis(); hwKickLoop(); }
    if (subEvents) helloPending = true;   // the app subscribed before the link was encrypted
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo &) override { connMtu = mtu; Serial.printf("[ble] MTU %u\n", mtu); }
  void onConnParamsUpdate(NimBLEConnInfo &ci) override {
    Serial.printf("[ble] conn params: interval %.1f ms, latency %u, timeout %u ms\n", ci.getConnInterval() * 1.25f, ci.getConnLatency(), ci.getConnTimeout() * 10);
  }
};
static ServerCb serverCb;

struct WriteCb : NimBLECharacteristicCallbacks {
  uint8_t kind;
  explicit WriteCb(uint8_t k) : kind(k) {}
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &) override {
    const NimBLEAttValue v = c->getValue();
    ringPush(kind, v.data(), v.size());
  }
};
static WriteCb cbNotif(K_NOTIF), cbWeather(K_WEATHER), cbTime(K_TIME), cbCmd(K_CMD), cbCal(K_CAL);

// The WatchLink app subscribes to the event characteristic (07): that is the signal that it is there.
struct EventCb : NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *, NimBLEConnInfo &ci, uint16_t subValue) override {
    subEvents = subValue & 1;
    Serial.printf("[ble] app %s events (encrypted=%d)\n", subEvents ? "subscribed to" : "unsubscribed from", ci.isEncrypted());
    if (!subEvents) return;
    if (ci.isEncrypted()) { helloPending = true; hwKickLoop(); }
    else NimBLEDevice::startSecurity(ci.getConnHandle());   // hello follows from onAuthenticationComplete
  }
};
static EventCb cbEvent;

// ---------- stack start / stop ----------
static const uint8_t ANCS_SOLICIT[18] = {0x11, 0x15, 0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79};

static void stackStart() {
  if (up) return;
  if (!ring) ring = (Pkt *)heap_caps_calloc(RING_N, sizeof(Pkt), MALLOC_CAP_SPIRAM);
  if (!calStore) calStore = (CalEvent *)heap_caps_calloc(CAL_MAX, sizeof(CalEvent), MALLOC_CAP_SPIRAM);
  if (!store) store = (Notif *)heap_caps_calloc(NOTIF_MAX, sizeof(Notif), MALLOC_CAP_SPIRAM);
  if (!dsBuf) dsBuf = (uint8_t *)heap_caps_malloc(DS_MAX, MALLOC_CAP_SPIRAM);
  if (!ring || !store || !dsBuf || !calStore) { Serial.println("[ble] PSRAM allocation failed"); return; }
  ringW = 0;
  ringR = 0;

  NimBLEDevice::init(BLE_NAME);
  NimBLEDevice::setSecurityAuth(true, false, true);                    // bonding, no MITM ("Just Works"), LE Secure Connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setMTU(247);
  srv = NimBLEDevice::createServer();
  srv->setCallbacks(&serverCb, false);

  // Every characteristic needs an encrypted (bonded) link: an unpaired phone gets "insufficient authentication".
  const uint32_t W = NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC;
  NimBLEService *s = srv->createService(U_SVC);
  s->createCharacteristic(U_NOTIF, W, 512)->setCallbacks(&cbNotif);
  s->createCharacteristic(U_WEATHER, W, 512)->setCallbacks(&cbWeather);
  s->createCharacteristic(U_TIME, W, 16)->setCallbacks(&cbTime);
  chSteps = s->createCharacteristic(U_STEPS, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::NOTIFY, 4);
  s->createCharacteristic(U_CMD, W, 256)->setCallbacks(&cbCmd);
  chEvent = s->createCharacteristic(U_EVENT, NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ_ENC, 200);   // notify only: READ_ENC makes it encrypted, not readable
  chEvent->setCallbacks(&cbEvent);
  s->createCharacteristic(U_CAL, W, 512)->setCallbacks(&cbCal);

  NimBLEService *b = srv->createService("180F");   // standard Battery Service
  chBatt = b->createCharacteristic("2A19", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::NOTIFY, 1);
  uint8_t pct = constrain(hw.battPercent, 0, 100);
  chBatt->setValue(&pct, 1);
  const uint32_t steps = hw.steps;
  chSteps->setValue((const uint8_t *)&steps, 4);

  // Advertising: ANCS solicitation in the advertisement (what makes iOS list the watch in Settings > Bluetooth),
  // name + the watch service UUID in the scan response. Slow (1 s) to save power.
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData ad, sr;
  ad.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  ad.addData(ANCS_SOLICIT, sizeof ANCS_SOLICIT);
  sr.setName(BLE_NAME);
  sr.addServiceUUID(U_SVC);
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(sr);
  adv->enableScanResponse(true);
  adv->setMinInterval(1600);   // units of 0.625 ms = 1000 ms
  adv->setMaxInterval(1600);
  adv->start();

  ble_gap_event_listener_register(&gapListener, gapListenerCb, nullptr);
  up = true;
  Serial.printf("[ble] advertising as " BLE_NAME " (bonds: %d)\n", NimBLEDevice::getNumBonds());
}

static void stackStop() {
  if (!up) return;
  ble_gap_event_listener_unregister(&gapListener);
  up = false;
  if (connHandle != BLE_HS_CONN_HANDLE_NONE) { srv->disconnect(connHandle); delay(100); }
  NimBLEDevice::deinit(true);
  srv = nullptr;
  connHandle = BLE_HS_CONN_HANDLE_NONE;
  encrypted = false;
  inflight = false;
  nPend = 0;
  resetLinkState();
  memset(&music, 0, sizeof music);
  Serial.println("[ble] stack stopped");
}

void bleBegin() {
  bleHeapLog("before BLE");
  if (cfg.bluetooth) stackStart();
  bleHeapLog("after BLE");
}
void bleSetEnabled(bool on) { if (on) stackStart(); else stackStop(); }
BleLink bleLink() {
  if (!up) return BLE_OFF;
  if (connHandle == BLE_HS_CONN_HANDLE_NONE) return BLE_ADVERTISING;
  return encrypted ? BLE_PAIRED : BLE_CONNECTED;
}
bool bleConnected() { return up && connHandle != BLE_HS_CONN_HANDLE_NONE; }
int bleBondCount() { return up ? NimBLEDevice::getNumBonds() : 0; }
void bleForget() {
  const bool wasUp = up;
  if (!up) stackStart();   // bonds live in NVS but are only reachable with the stack running
  if (!up) return;
  if (connHandle != BLE_HS_CONN_HANDLE_NONE) { srv->disconnect(connHandle); delay(200); }   // a bond in use can't be deleted
  bool ok = NimBLEDevice::deleteAllBonds();
  if (!ok || NimBLEDevice::getNumBonds() > 0) {   // fall back to one by one
    for (int i = NimBLEDevice::getNumBonds() - 1; i >= 0; i--) NimBLEDevice::deleteBond(NimBLEDevice::getBondedAddress(i));
    ok = NimBLEDevice::getNumBonds() == 0;
  }
  Serial.printf("[ble] bonds deleted: %s (left %d)\n", ok ? "ok" : "FAILED", NimBLEDevice::getNumBonds());
  if (!wasUp) stackStop();
}

// ---------- loop-task side ----------
static void announce(const Notif &n, bool popup) {
  const uint32_t id = notifAdd(n);
  Serial.printf("[notif] %s | %s | %s | %s%s\n", n.app, n.title, n.sub, n.body, popup ? "" : " (stored, no popup)");
  if (!popup || hwNightQuiet()) return;   // night mode: store only (it stays unread: red dot on the face)
  hwWakeScreen();
  hwPoke();
  uiNotifPopup(id);
}

static void handleAppNotif(const uint8_t *d, size_t n) {
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)d, n)) { Serial.println("[ble] notification JSON invalid"); return; }
  Notif x = {};
  char id[64];
  cleanText((const uint8_t *)(doc["app"] | "App"), 63, id, sizeof id, false);
  appDisplayName(id, x.app, sizeof x.app);
  strlcpy(x.appId, id, sizeof x.appId);
  const char *t = doc["title"] | "", *st = doc["subtitle"] | "", *b = doc["body"] | "";
  cleanText((const uint8_t *)t, strlen(t), x.title, sizeof x.title, false);
  cleanText((const uint8_t *)st, strlen(st), x.sub, sizeof x.sub, false);
  cleanText((const uint8_t *)b, strlen(b), x.body, sizeof x.body, true);
  x.unread = true;
  x.when = time(nullptr) > 1767225600 ? time(nullptr) : 0;
  announce(x, true);
}

static void handleWeather(const uint8_t *d, size_t n) {
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)d, n)) { Serial.println("[ble] weather JSON invalid"); return; }
  // Same fields and units as NetState (net.cpp): degrees F, mph, minutes after local midnight.
  net.temp = doc["temp"] | net.temp;
  net.feels = doc["feels"] | net.temp;
  net.tmax = doc["tmax"] | net.temp;
  net.tmin = doc["tmin"] | net.temp;
  net.wind = doc["wind"] | 0.0f;
  net.uv = doc["uv"] | 0.0f;
  net.wcode = doc["wcode"] | 0;
  net.humidity = doc["humidity"] | 0;
  net.rainPct = doc["rainPct"] | 0;
  net.isDay = (int)(doc["isDay"] | 1) != 0;
  net.sunrise = doc["sunrise"] | -1;
  net.sunset = doc["sunset"] | -1;
  if (doc["utcOffset"].is<int>()) netSetUtcOffset(doc["utcOffset"]);
  // hours: [[hour,temp,code,rain],...] (max 12); days: [[wday,hi,lo,code,rain],...] (max 5). Objects with the
  // NetState field names are accepted too, but the compact form is what fits in 512 bytes.
  auto num = [](JsonVariantConst row, int idx, const char *key) -> int {
    return row.is<JsonArrayConst>() ? (int)lroundf(row[idx] | 0.0f) : (int)lroundf(row[key] | 0.0f);
  };
  int k = 0;
  for (JsonVariantConst r : doc["hours"].as<JsonArrayConst>()) {
    if (k >= 12) break;
    net.hours[k++] = {(int8_t)num(r, 0, "hour"), (int16_t)num(r, 1, "temp"), (int8_t)num(r, 2, "code"), (uint8_t)num(r, 3, "rain")};
  }
  net.nHours = k;
  k = 0;
  for (JsonVariantConst r : doc["days"].as<JsonArrayConst>()) {
    if (k >= 5) break;
    net.days[k++] = {(int8_t)num(r, 0, "wday"), (int16_t)num(r, 1, "hi"), (int16_t)num(r, 2, "lo"), (int8_t)num(r, 3, "code"), (uint8_t)num(r, 4, "rain")};
  }
  net.nDays = k;
  net.updatedAt = millis();
  net.weatherOk = true;
  Serial.printf("[ble] weather: %.0fF code %d, %d hours, %d days\n", net.temp, net.wcode, net.nHours, net.nDays);
}

// Same as net.cpp after NTP: system clock (UTC) now, RTC written by the main loop (rtcNeedsWrite).
static void applyTime(uint32_t utc, int32_t offset, const char *src) {
  struct timeval tv = {(time_t)utc, 0};
  settimeofday(&tv, nullptr);
  netSetUtcOffset(offset);
  net.rtcNeedsWrite = true;
  Serial.printf("[ble] clock set from %s: utc %lu, offset %ld s\n", src, (unsigned long)utc, (long)offset);
}

static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + doe - 719468;
}

static void handleCtsTime(const uint8_t *d, size_t n) {
  if (n < 7) return;
  const int year = d[0] | d[1] << 8;
  if (year < 2026 || year > 2100 || d[2] < 1 || d[2] > 12 || d[3] < 1 || d[3] > 31) return;
  const int64_t local = daysFromCivil(year, d[2], d[3]) * 86400 + d[4] * 3600 + d[5] * 60 + d[6];
  int32_t off = ltiValid ? ((int32_t)ltiTz + (ltiDst == 255 ? 0 : ltiDst)) * 900 : net.utcOffset;
  applyTime((uint32_t)(local - off), off, "iPhone (CTS)");
}

static void handleTimeWrite(const uint8_t *d, size_t n) {
  if (n < 8) { Serial.println("[ble] time write needs 8 bytes"); return; }
  const uint32_t epoch = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24;
  const int32_t tz = (int32_t)(d[4] | d[5] << 8 | d[6] << 16 | (uint32_t)d[7] << 24);
  if (epoch < 1767225600 || tz < -14 * 3600 || tz > 14 * 3600) { Serial.println("[ble] time write out of range"); return; }
  applyTime(epoch, tz, "app");
}

// ---- events to the app (characteristic 07) ----
// Queued and sent from the loop task, one per 80 ms, only on an encrypted link with the app subscribed. A packet
// bigger than the ATT MTU would be cut, so it waits until the MTU exchange is done (iOS does it at once).
#define EVQ_N 8
static char evq[EVQ_N][128];
static uint8_t evW = 0, evR = 0;
static uint32_t lastEvAt = 0;
static void evPush(const char *json) {
  if (!up || !chEvent || !bleConnected()) return;
  const uint8_t nx = (evW + 1) % EVQ_N;
  if (nx == evR) return;   // full: drop (the app is not keeping up)
  strlcpy(evq[evW], json, sizeof evq[0]);
  evW = nx;
}
static void evFlush(uint32_t now) {
  if (evR == evW) return;
  if (!subEvents || !encrypted || now - lastEvAt < 80) return;
  if (connMtu < 100 && now - tConnected < 3000) return;
  const char *j = evq[evR];
  evR = (evR + 1) % EVQ_N;
  lastEvAt = now;
  chEvent->setValue((const uint8_t *)j, min<size_t>(strlen(j), 180));
  chEvent->notify();
}
static void evClear() { evW = evR = 0; }

static void needJson(uint8_t what, char *out, size_t cap) {
  snprintf(out, cap, "{\"ev\":\"need\",\"what\":[%s%s%s]}", (what & NEED_WEATHER) ? "\"weather\"" : "",
           (what & NEED_WEATHER) && (what & NEED_CALENDAR) ? "," : "", (what & NEED_CALENDAR) ? "\"calendar\"" : "");
}
void bleAskPhone(uint8_t what) {
  const uint32_t now = millis();
  uint8_t send = 0;
  if ((what & NEED_WEATHER) && (!lastAskWx || now - lastAskWx > 10000)) { send |= NEED_WEATHER; lastAskWx = now; }
  if ((what & NEED_CALENDAR) && (!lastAskCal || now - lastAskCal > 10000)) { send |= NEED_CALENDAR; lastAskCal = now; }
  if (!send) return;
  char j[64];
  needJson(send, j, sizeof j);
  Serial.printf("[ble] asking the phone: %s\n", j);
  evPush(j);
  hwKickLoop();
}
void bleAskPhoneIfStale(uint8_t what) {
  const uint32_t now = millis();
  uint8_t need = 0;
  if ((what & NEED_WEATHER) && (!net.weatherOk || !net.updatedAt || now - net.updatedAt > 15UL * 60000)) need |= NEED_WEATHER;
  if ((what & NEED_CALENDAR) && (!calIsKnown || now - calUpdMs > 15UL * 60000)) need |= NEED_CALENDAR;
  if (need) bleAskPhone(need);
}
bool bleAppLinked() { return up && bleConnected() && subEvents && encrypted; }
bool bleFindPhone() {
  if (!bleAppLinked()) return false;
  evPush("{\"ev\":\"findPhone\"}");
  findPhoneAt = millis() | 1;
  Serial.println("[ble] findPhone sent");
  hwKickLoop();
  return true;
}
uint32_t bleFindPhoneSentAt() { return findPhoneAt; }

static void handleCommand(const uint8_t *d, size_t n) {
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)d, n)) { evPush("{\"ev\":\"error\",\"msg\":\"bad json\"}"); return; }
  const char *c = doc["cmd"] | "";
  char out[160];
  if (!strcmp(c, "ping")) evPush("{\"ev\":\"pong\"}");
  else if (!strcmp(c, "wake")) { hwWakeScreen(); hwPoke(); evPush("{\"ev\":\"ok\",\"cmd\":\"wake\"}"); }
  else if (!strcmp(c, "clear")) { notifClear(); uiNotifDismiss(); evPush("{\"ev\":\"ok\",\"cmd\":\"clear\"}"); }
  else if (!strcmp(c, "findWatch")) {   // wake the screen, full brightness, blinking "Found!" card (no buzzer on this board)
    hwWakeScreen();
    hwPoke();
    uiFoundWatch();
    evPush("{\"ev\":\"ok\",\"cmd\":\"findWatch\"}");
  } else if (!strcmp(c, "info")) {
    snprintf(out, sizeof out, "{\"ev\":\"info\",\"fw\":\"%s\",\"batt\":%d,\"steps\":%lu,\"notifs\":%d}", FW_VERSION, hw.battPercent, (unsigned long)hw.steps, nStore);
    evPush(out);
  } else {
    snprintf(out, sizeof out, "{\"ev\":\"error\",\"msg\":\"unknown cmd\"}");
    evPush(out);
  }
}

// ---- calendar (characteristic 08) ----
// {"seq":0,"last":false,"ev":[[start,end,allDay,"title","location"],...]}: seq 0 clears the list, later writes append.
static void handleCalendar(const uint8_t *d, size_t n) {
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)d, n)) { Serial.println("[ble] calendar JSON invalid"); return; }
  if (!calStore) return;
  const int seq = doc["seq"] | 0;
  if (seq == 0) nCal = 0;
  for (JsonVariantConst r : doc["ev"].as<JsonArrayConst>()) {
    if (nCal >= CAL_MAX) break;
    CalEvent &e = calStore[nCal];
    e.start = r[0].as<uint32_t>();
    e.end = r[1].as<uint32_t>();
    e.allDay = (int)(r[2] | 0) != 0;
    const char *t = r[3] | "", *l = r[4] | "";
    cleanText((const uint8_t *)t, strlen(t), e.title, sizeof e.title, false);
    cleanText((const uint8_t *)l, strlen(l), e.loc, sizeof e.loc, false);
    if (e.end <= e.start) e.end = e.start + (e.allDay ? 86400 : 3600);
    nCal++;
  }
  if (doc["last"] | false) {
    calIsKnown = true;
    calUpdMs = millis() | 1;
    Serial.printf("[ble] calendar: %d events\n", nCal);
  }
}

// ---- AMS: now playing ----
const MusicState &musicState() { return music; }
float musicElapsed() {
  if (!music.known) return 0;
  float e = music.elapsedS;
  if (music.playing) e += (millis() - music.elapsedAtMs) / 1000.0f * music.rate;
  if (music.durationS && e > music.durationS) e = music.durationS;
  return e < 0 ? 0 : e;
}
static int8_t musicPending = -1;
static uint32_t musicPendingAt = 0;
void musicCommand(MusicCmd c) {
  musicPending = c;
  musicPendingAt = millis();
  hwKickLoop();
}
static int rcWriteCb(uint16_t, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *) {
  if (err->status != 0) Serial.printf("[ams] remote command refused: status %d\n", err->status);
  return 0;
}
// Entity Update notification: [entity, attribute, flags, value...] (flags bit 0: value truncated)
static void amsUpdate(const Pkt &p) {
  if (p.len < 3) return;
  const uint8_t ent = p.d[0], attr = p.d[1];
  const uint8_t *v = p.d + 3;
  const size_t n = p.len - 3;
  char buf[96];
  cleanText(v, n, buf, sizeof buf, false);
  if (ent == 0) {          // Player
    if (attr == 0) strlcpy(music.player, buf, sizeof music.player);
    else if (attr == 1) {  // "state,rate,elapsed": state 0 paused, 1 playing, 2 rewinding, 3 fast-forwarding
      char *e1 = nullptr;
      const long st = strtol(buf, &e1, 10);
      float rate = 1, el = 0;
      if (e1 && *e1 == ',') { char *e2 = nullptr; rate = strtof(e1 + 1, &e2); if (e2 && *e2 == ',') el = strtof(e2 + 1, nullptr); }
      music.playing = st == 1;
      music.rate = rate;
      music.elapsedS = el;
      music.elapsedAtMs = millis();
    } else if (attr == 2) music.volume = constrain((int)lroundf(strtof(buf, nullptr) * 100), 0, 100);
  } else if (ent == 2) {   // Track
    if (attr == 0) strlcpy(music.artist, buf, sizeof music.artist);
    else if (attr == 2) strlcpy(music.title, buf, sizeof music.title);
    else if (attr == 3) music.durationS = (uint32_t)lroundf(strtof(buf, nullptr));
  } else return;
  music.known = music.title[0] || music.player[0];
  music.linked = M.subscribed;
  music.changedAt = millis() | 1;
  Serial.printf("[ams] entity %u attr %u: %s\n", ent, attr, buf);
}

// ---- ANCS ----
static void ancsQueue(uint32_t uid, uint8_t flags, uint8_t cat) {
  for (int i = 0; i < nPend; i++) if (pend[i].uid == uid) { pend[i].flags = flags; pend[i].cat = cat; return; }
  if (nPend == 24) { memmove(&pend[0], &pend[1], 23 * sizeof(Pend)); nPend--; }   // replay of old ones: keep the newest
  pend[nPend++] = {uid, flags, cat};
}

// ANCS event flags (Notification Source byte 1)
#define ANCS_F_SILENT 0x01
#define ANCS_F_PREEXISTING 0x04
#define ANCS_F_NEGATIVE 0x10   // the notification has a negative action ("Clear")
#define ANCS_CAT_INCOMING_CALL 1
#define ANCS_ATTRS 5           // requested below, answered in the same order
#define ANCS_MSG_MAX 600

static void ancsRequest(const Pend &p) {
  // GetNotificationAttributes (ANCS spec 3.3): app identifier, title (max 64 B), subtitle (max 64 B), message (max 600 B), date
  uint8_t c[20] = {0, (uint8_t)p.uid, (uint8_t)(p.uid >> 8), (uint8_t)(p.uid >> 16), (uint8_t)(p.uid >> 24),
                   0, 1, 64, 0, 2, 64, 0, 3, (uint8_t)ANCS_MSG_MAX, (uint8_t)(ANCS_MSG_MAX >> 8), 5};
  dsLen = 0;
  cur = p;
  const int rc = ble_gattc_write_flat(connHandle, A.cpVal, c, 16, cpWriteCb, nullptr);
  if (rc != 0) {   // busy (another GATT procedure is running): put it back and try again in a moment
    Serial.printf("[ancs] control point write rc %d, retrying\n", rc);
    memmove(&pend[1], &pend[0], min(nPend, 23) * sizeof(Pend));
    pend[0] = p;
    if (nPend < 24) nPend++;
    ancsBackoffUntil = millis() + 300;
    return;
  }
  inflight = true;
  inflightAt = millis();
}

// PerformNotificationAction (ANCS spec 3.5), negative action = Clear. Only queued for notifications that advertise it.
static void ancsSendClear(uint32_t uid) {
  uint8_t c[6] = {2, (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16), (uint8_t)(uid >> 24), 1};
  const int rc = ble_gattc_write_flat(connHandle, A.cpVal, c, 6, cpWriteCb, nullptr);
  Serial.printf("[ancs] clear uid %lu rc %d\n", (unsigned long)uid, rc);
  ancsBackoffUntil = millis() + 400;   // let a possible error answer arrive before the next request is in flight
}

// "20151223T093000" (phone local time) -> unix UTC using the watch's UTC offset; 0 if it does not parse
static uint32_t ancsDate(const char *d, size_t n) {
  if (n < 15 || d[8] != 'T') return 0;
  for (int i = 0; i < 15; i++) if (i != 8 && (d[i] < '0' || d[i] > '9')) return 0;
  auto num = [&](int at, int len) { int v = 0; for (int i = 0; i < len; i++) v = v * 10 + (d[at + i] - '0'); return v; };
  struct tm t = {};
  t.tm_year = num(0, 4) - 1900; t.tm_mon = num(4, 2) - 1; t.tm_mday = num(6, 2);
  t.tm_hour = num(9, 2); t.tm_min = num(11, 2); t.tm_sec = num(13, 2);
  if (t.tm_year < 125 || t.tm_mon > 11) return 0;
  // days from civil (UTC), no timegm dependency
  const int y = t.tm_year + 1900 - (t.tm_mon < 2);
  const int era = y / 400, yoe = y - era * 400, mp = (t.tm_mon + 10) % 12;   // tm_mon is 0-based: March -> 0
  const int doy = (153 * mp + 2) / 5 + t.tm_mday - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = (int64_t)era * 146097 + doe - 719468;
  const int64_t u = days * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec - net.utcOffset;
  return u > 0 ? (uint32_t)u : 0;
}

// Returns true when a whole response was parsed.
static bool ancsParse() {
  if (dsLen < 5) return false;
  uint32_t uid = dsBuf[1] | dsBuf[2] << 8 | dsBuf[3] << 16 | (uint32_t)dsBuf[4] << 24;
  if (dsBuf[0] != 0 || uid != cur.uid) { dsLen = 0; inflight = false; return false; }
  size_t pos = 5;
  char app[64] = "", title[64] = "", sub[64] = "", date[16] = "";
  static char body[ANCS_MSG_MAX + 8];   // loop task only
  body[0] = 0;
  int got = 0;
  while (got < ANCS_ATTRS) {
    if (pos + 3 > dsLen) return false;
    const uint8_t id = dsBuf[pos];
    const size_t len = dsBuf[pos + 1] | dsBuf[pos + 2] << 8;
    if (pos + 3 + len > dsLen) return false;
    const uint8_t *v = dsBuf + pos + 3;
    if (id == 0) cleanText(v, len, app, sizeof app, false);
    else if (id == 1) cleanText(v, len, title, sizeof title, false);
    else if (id == 2) cleanText(v, len, sub, sizeof sub, false);
    else if (id == 3) cleanText(v, len, body, sizeof body, true);
    else if (id == 5) { memcpy(date, v, min(len, sizeof date - 1)); date[min(len, sizeof date - 1)] = 0; }
    pos += 3 + len;
    got++;
  }
  inflight = false;
  Notif x = {};
  x.uid = uid;
  x.fromAncs = true;
  strlcpy(x.appId, app, sizeof x.appId);
  appDisplayName(app, x.app, sizeof x.app);
  strlcpy(x.title, title, sizeof x.title);
  strlcpy(x.sub, sub, sizeof x.sub);
  strlcpy(x.body, body, sizeof x.body);
  x.category = cur.cat;
  x.canClear = (cur.flags & ANCS_F_NEGATIVE) && cur.cat != ANCS_CAT_INCOMING_CALL;
  const uint32_t arrival = time(nullptr) > 1767225600 ? time(nullptr) : 0;
  uint32_t when = arrival ? ancsDate(date, strlen(date)) : 0;
  if (!when || when > arrival) when = arrival;   // no date, unparsable, or "in the future" because of a time zone mismatch
  x.when = when;
  const bool silent = cur.flags & ANCS_F_SILENT, preExisting = cur.flags & ANCS_F_PREEXISTING;
  x.unread = !preExisting;
  announce(x, !silent && !preExisting);
  return true;
}

static void ancsPacket(const Pkt &p) {
  if (p.kind == K_ANCS_NS) {
    if (p.len < 8) return;
    const uint8_t event = p.d[0], flags = p.d[1], cat = p.d[2];
    const uint32_t uid = p.d[4] | p.d[5] << 8 | p.d[6] << 16 | (uint32_t)p.d[7] << 24;
    if (event == 2) {   // removed on the phone
      notifRemoveUid(uid);
      for (int i = 0; i < nPend; i++) if (pend[i].uid == uid) { memmove(&pend[i], &pend[i + 1], (nPend - i - 1) * sizeof(Pend)); nPend--; break; }
    } else if (event == 0 || (event == 1 && notifFindUid(uid) < 0)) {
      if (!(event == 0 && (flags & ANCS_F_PREEXISTING) && notifFindUid(uid) >= 0)) ancsQueue(uid, flags, cat);   // pre-existing and already listed: skip
    } else if (event == 1) ancsQueue(uid, flags | ANCS_F_PREEXISTING, cat);   // modified: refresh quietly
  } else if (p.kind == K_ANCS_DS) {
    if (!inflight || dsLen + p.len > DS_MAX) { dsLen = 0; return; }
    memcpy(dsBuf + dsLen, p.d, p.len);
    dsLen += p.len;
    ancsParse();
  } else if (p.kind == K_ANCS_CP_ERR) {
    Serial.println("[ancs] control point write refused");
    inflight = false;
  }
}

// Retry back-off for ANCS discovery while it is missing: 10 s, 20 s, 40 s, 1 min, 2 min, then every 5 min.
static uint32_t ancsRetryDelayMs() {
  static const uint16_t S[] = {10, 20, 40, 60, 120, 300};
  return S[min<uint8_t>(ancsTries, 5)] * 1000UL;
}
static void restartDiscovery(const char *why) {
  if (!bleConnected() || !encrypted) return;
  Serial.printf("[ble] restarting discovery (%s)\n", why);
  ancsRetryAt = 0;
  discStarted = false;
  discPhase = 0;
  discFinished = false;
  startDiscovery(connHandle);
}

void bleTick() {
  if (!up) return;
  while (Pkt *p = ringPeek()) {
    switch (p->kind) {
      case K_NOTIF: handleAppNotif(p->d, p->len); break;
      case K_WEATHER: handleWeather(p->d, p->len); break;
      case K_TIME: handleTimeWrite(p->d, p->len); break;
      case K_CMD: handleCommand(p->d, p->len); break;
      case K_CAL: handleCalendar(p->d, p->len); break;
      case K_AMS_EU: amsUpdate(*p); break;
      case K_SVC_CHANGED:
        Serial.println("[gatt] Service Changed from the phone: discovering again");
        rediscoverReq = true;
        break;
      case K_CTS_LTI:
        if (p->len >= 2) { ltiTz = (int8_t)p->d[0]; ltiDst = p->d[1]; ltiValid = true; }
        break;
      case K_CTS_TIME: handleCtsTime(p->d, p->len); ctsNextAt = millis() + 3600UL * 1000; break;
      default: ancsPacket(*p); break;
    }
    ringPop();
  }
  const uint32_t now = millis();
  if (!bleConnected()) return;

  // Discovery bookkeeping: summary, retry while ANCS is missing, re-discovery on Service Changed
  if (discFinished) {
    discFinished = false;
    music.linked = M.subscribed;
    Serial.printf("[ble] discovery finished: ANCS %s, AMS %s, CTS %s, Service Changed %s\n",
                  A.subscribed ? "ok" : A.found ? "found but not subscribed" : "NOT FOUND", M.subscribed ? "ok" : M.found ? "found but not registered" : "not found",
                  C.ready ? "ok" : "not found", SC.subscribed ? "ok" : "no");
    if (A.subscribed) ancsTries = 0;
    else if (encrypted) {
      ancsRetryAt = (now + ancsRetryDelayMs()) | 1;
      Serial.printf("[ancs] retrying discovery in %lu s (attempt %u)\n", (unsigned long)(ancsRetryDelayMs() / 1000), ancsTries + 1);
      if (ancsTries < 250) ancsTries++;
    }
  }
  bool discBusy = discPhase > 0 && discPhase < 5;
  if (discBusy && now - discStartedAt > 30000) {   // a GATT procedure never answered: finish with what we have
    Serial.printf("[ble] discovery stuck in phase %u for 30 s, giving this round up\n", (unsigned)discPhase);
    discPhase = 5;
    discFinished = true;
    discBusy = false;
  }
  if (rediscoverReq && !discBusy) {
    rediscoverReq = false;
    ancsTries = 0;
    restartDiscovery("Service Changed");
  }
  if (ancsRetryAt && (int32_t)(now - ancsRetryAt) >= 0 && !discBusy && encrypted) restartDiscovery("ANCS missing");

  if (inflight && now - inflightAt > 15000) { Serial.println("[ancs] request timed out"); inflight = false; }
  if (!inflight && A.subscribed && nPend > 0 && discPhase >= 5 && (int32_t)(now - ancsBackoffUntil) >= 0) {
    const Pend p = pend[0];
    memmove(&pend[0], &pend[1], (nPend - 1) * sizeof(Pend));
    nPend--;
    ancsRequest(p);
  }
  if (!inflight && A.subscribed && nActQ > 0 && discPhase >= 5 && (int32_t)(now - ancsBackoffUntil) >= 0) {
    const uint32_t uid = actQ[0];
    memmove(&actQ[0], &actQ[1], (nActQ - 1) * sizeof(uint32_t));
    nActQ--;
    ancsSendClear(uid);
  } else if (nActQ > 0 && !A.subscribed) nActQ = 0;   // no ANCS link: the clear stays local
  if (C.ready && ctsNextAt && now >= ctsNextAt) { ctsNextAt = 0; ctsRead(); }   // hourly re-sync of the clock

  // AMS remote command (previous / play-pause / next / volume): retried for 2 s if the link is busy
  if (musicPending >= 0) {
    if (!M.subscribed || !M.rcVal || discPhase < 5 || now - musicPendingAt > 2000) { musicPending = -1; }
    else {
      const uint8_t cmd = (uint8_t)musicPending;
      if (ble_gattc_write_flat(connHandle, M.rcVal, &cmd, 1, rcWriteCb, nullptr) == 0) musicPending = -1;
    }
  }

  // App link: hello + first "need" when it subscribes, then the periodic "need"s (this is what gives the
  // iPhone app background time: iOS wakes a bluetooth-central app when a subscribed characteristic notifies).
  if (helloPending && subEvents && encrypted) {
    helloPending = false;
    char j[64];
    snprintf(j, sizeof j, "{\"ev\":\"hello\",\"fw\":\"%s\"}", FW_VERSION);
    evClear();
    evPush(j);
    needJson(NEED_WEATHER | NEED_CALENDAR, j, sizeof j);
    evPush(j);
    nextNeedWx = (now + 30UL * 60000) | 1;
    nextNeedCal = (now + 60UL * 60000) | 1;
    tAppLinked = now;
    Serial.println("[ble] app linked: hello + need sent");
  }
  if (bleAppLinked()) {
    char j[64];
    if (nextNeedWx && (int32_t)(now - nextNeedWx) >= 0) { nextNeedWx = (now + 30UL * 60000) | 1; needJson(NEED_WEATHER, j, sizeof j); evPush(j); }
    if (nextNeedCal && (int32_t)(now - nextNeedCal) >= 0) { nextNeedCal = (now + 60UL * 60000) | 1; needJson(NEED_CALENDAR, j, sizeof j); evPush(j); }
  }
  evFlush(now);

  // Relaxed connection parameters once the phone has settled (Apple: interval max x (latency+1) <= 2 s)
  if (!paramsSent && now - tConnected > 4000) {
    paramsSent = true;
    srv->updateConnParams(connHandle, 144, 320, 2, 600);   // 180-400 ms, latency 2, timeout 6 s
  }

  // Battery Service + steps: notify on change (steps at most every 5 s)
  static uint8_t lastPct = 255;
  static uint32_t lastSteps = 0xFFFFFFFF, tSteps = 0;
  const uint8_t pct = constrain(hw.battPercent, 0, 100);
  if (pct != lastPct) { lastPct = pct; chBatt->setValue(&pct, 1); chBatt->notify(); }
  if (hw.steps != lastSteps && now - tSteps > 5000) {
    tSteps = now;
    lastSteps = hw.steps;
    const uint32_t s = hw.steps;
    chSteps->setValue((const uint8_t *)&s, 4);
    chSteps->notify();
  }
}

// Wake time the loop can sleep until: the next thing bleTick has to do on its own (timers, retries).
uint32_t bleNextWorkMs() {
  if (!up || !bleConnected()) return 60000;
  const uint32_t now = millis();
  uint32_t ms = 60000;
  auto upTo = [&](uint32_t at) { if (at) { const int32_t d = (int32_t)(at - now); ms = min<uint32_t>(ms, d > 0 ? d : 0); } };
  upTo(ancsRetryAt);
  upTo(nextNeedWx);
  upTo(nextNeedCal);
  upTo(ctsNextAt);
  if (evR != evW || musicPending >= 0 || nPend > 0 || helloPending || rediscoverReq) ms = min<uint32_t>(ms, 100);
  if (!paramsSent) ms = min<uint32_t>(ms, 1000);
  return ms;
}

// Serial test hooks (main.cpp): 'E' toggles Bluetooth, 'X' injects a fake notification, 'S' prints the link status.
static void bleStatus() {
  Serial.printf("[ble] S: stack %s, link %s, conn %d, bonds %d, encrypted %d, MTU %u\n", up ? "up" : "OFF",
                bleLink() == BLE_OFF ? "off" : bleLink() == BLE_ADVERTISING ? "advertising" : bleLink() == BLE_CONNECTED ? "connected (not encrypted)" : "connected + encrypted",
                (int)connHandle, up ? NimBLEDevice::getNumBonds() : 0, encrypted, (unsigned)connMtu);
  struct ble_gap_conn_desc d;
  if (up && bleConnected() && ble_gap_conn_find(connHandle, &d) == 0)
    Serial.printf("[ble] S: stack says encrypted %d authenticated %d bonded %d key size %u; interval %.1f ms latency %u timeout %u ms\n", d.sec_state.encrypted, d.sec_state.authenticated,
                  d.sec_state.bonded, d.sec_state.key_size, d.conn_itvl * 1.25f, d.conn_latency, d.supervision_timeout * 10);
  Serial.printf("[ble] S: ANCS found %d subscribed %d | AMS found %d registered %d | CTS ready %d | Service Changed %d | discovery phase %u/5\n", A.found, A.subscribed, M.found,
                M.subscribed, C.ready, SC.subscribed, (unsigned)discPhase);
  const uint32_t now = millis();
  if (ancsRetryAt) Serial.printf("[ble] S: ANCS retry in %ld s (tries %u)\n", (long)((int32_t)(ancsRetryAt - now) / 1000), ancsTries);
  Serial.printf("[ble] S: ANCS queue %d, in flight %d, stored notifications %d, ring drops %lu\n", nPend, inflight, nStore, (unsigned long)ringDrops);
  Serial.printf("[ble] S: app linked %d (events subscribed %d), weather %s, calendar %s (%d events)\n", bleAppLinked(), subEvents,
                net.weatherOk ? "yes" : "none", calIsKnown ? "yes" : "none", nCal);
  Serial.printf("[ble] S: music known %d playing %d \"%s\" - \"%s\" (%s) vol %d\n", music.known, music.playing, music.title, music.artist, music.player, music.volume);
  bleHeapLog("S");
}

void bleDebug(char c) {
  if (c == 'E') {
    cfg.bluetooth = !cfg.bluetooth;
    bleHeapLog(cfg.bluetooth ? "before start" : "before stop");
    bleSetEnabled(cfg.bluetooth);
    bleHeapLog(cfg.bluetooth ? "after start" : "after stop");
  } else if (c == 'S') {
    bleStatus();
  } else if (c == 'Z') {
    bleForget();
  } else if (c == 'X') {
    const char *j = "{\"app\":\"net.whatsapp.WhatsApp\",\"title\":\"Jos\\u00e9 Garc\\u00eda\",\"subtitle\":\"Mam\\u00e1\",\"body\":\"\\u00bfC\\u00f3mo est\\u00e1s? Esta es una prueba larga con acentos (\\u00e1 \\u00e9 \\u00ed \\u00f3 \\u00fa \\u00f1 \\u00fc), \\u00a1comillas \\u201ctipogr\\u00e1ficas\\u201d y euro \\u20ac5 \\ud83d\\ude02 para comprobar el ajuste de l\\u00ednea y el desplazamiento.\"}";
    if (!ring) return;
    handleAppNotif((const uint8_t *)j, strlen(j));
  }
}
bool bleUp() { return up; }
uint32_t bleConnectCount() { return connectCount; }
