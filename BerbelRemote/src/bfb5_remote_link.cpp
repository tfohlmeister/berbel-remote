/**
 * Optional BLE central bridge to the original Berbel BFB 5 (Model 751A) remote.
 *
 * The ESP32 plays the hood towards the physical 751A remote: it connects as BLE
 * central, bonds (legacy Just Works), subscribes to the HID key report and
 * writes the 3-byte LED report back so the remote's key backlighting mirrors
 * the hood. Key reports are passed straight to main.cpp via the callback once
 * the link is encrypted, bonded and subscribed.
 *
 * Based on derFrink/Berbel-Bridge-32 (remote_link.cpp) by Tim Gauding.
 */
#include "config.h"

#if defined(ENABLE_REMOTE_BRIDGE) && ENABLE_REMOTE_BRIDGE

#include "bfb5_remote_link.h"
#include <Preferences.h>
#include "bfb5_protocol.h"

namespace rlink {

// Fixed ATT value handles on the 751A remote (CCCD = value handle + 1).
#define FB_BATTERY_HANDLE     0x11
#define FB_CONSUMER_IN_HANDLE 0x20
#define FB_KEY_IN_HANDLE      0x24
#define FB_LED_OUT_HANDLE     0x28

#define PAIR_SCAN_MS       120000
#define CONNECT_TIMEOUT_MS 3000
// Match the hood link's 30 ms connection interval so both links can interleave.
#define FB_CONN_ITVL       24   // 30 ms (units of 1.25 ms)
#define FB_SUPERVISION_TMO 600  // 6 s (units of 10 ms)

enum State : uint8_t { ST_IDLE, ST_PAIR_SCAN, ST_WAIT, ST_CONNECTING, ST_CONNECTED };
static const char* const STATE_NAMES[] = {
  "unpaired", "pairing", "waiting", "connecting", "connected"
};

static Print* logp = nullptr;
static KeyReportFn keyFn = nullptr;
static Preferences nvs;
static portMUX_TYPE rlinkMux = portMUX_INITIALIZER_UNLOCKED;

// All state below is shared between Core 0 (NimBLE host task) and Core 1 (loop)
// and accessed under `rlinkMux`.
static uint8_t lastLeds[bfb5::LED_REPORT_LEN] = {0x55, 0x55, 0x55};
static bool keySubReady = false;
static bool linkReady = false;
static State state = ST_IDLE;
static bool on = true;
static bool bonded = false;
static ble_addr_t fbAddr = {};
static uint16_t fbConn = BLE_HS_CONN_HANDLE_NONE;
static bool pairingRun = false;
static bool pairRequested = false;
static unsigned long pairUntil = 0;
static bool pendingSaveAddr = false;
static bool disconnectedLatch = false;

static unsigned long lastStartTry = 0;

static uint8_t scanMode = 0;
static uint16_t scanWindowMs = 30;
static uint16_t scanIntervalMs = 150;

static volatile int batteryPct = -1;
// Restart a passive scan that delivers zero advertising reports for 30 s.
#define SCAN_STALL_MS 30000
static volatile uint32_t scanReports = 0;
static unsigned long lastReportAt = 0;
static uint16_t scanRestarts = 0;

// Compact wake-up ring buffer for diagnostics in the Web UI.
#define WAKE_RING 16
struct Wake {
  uint32_t at;
  uint8_t advType;
  int8_t advRssi;
  uint16_t advCount;
  int32_t advToConnMs;
  int32_t connToEncMs;
  int32_t encToKeyMs;
  uint8_t firstKey;
  uint16_t reports;
  uint32_t linkS;
  uint8_t reason;
};
static Wake wakes[WAKE_RING];
static uint16_t wakeCount = 0;
static int16_t curIdx = -1;
static unsigned long advAt = 0;
static unsigned long connAt = 0;
static unsigned long encAt = 0;

// Security (pairing or re-encryption) is initiated from loop() shortly after
// CONNECT rather than inside the GAP callback, with one retry and a hard give-up.
#define SEC_START_MS   500
#define SEC_RETRY_MS   10000
#define SEC_GIVE_UP_MS 45000
static uint8_t secTries = 0;

static int gapEvent(ble_gap_event* event, void* arg);

static void logf(const char* fmt, ...) {
  if (!logp) return;
  char buf[200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  logp->print("[FB] ");
  logp->println(buf);
}

static String addrText(const ble_addr_t& a) {
  char s[18];
  snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X",
           a.val[5], a.val[4], a.val[3], a.val[2], a.val[1], a.val[0]);
  return String(s);
}

static const char* advTypeName(uint8_t t) {
  switch (t) {
    case BLE_HCI_ADV_RPT_EVTYPE_ADV_IND:     return "ADV_IND";
    case BLE_HCI_ADV_RPT_EVTYPE_DIR_IND:     return "DIRECT_IND";
    case BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND:    return "SCAN_IND";
    case BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND: return "NONCONN_IND";
    case BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP:    return "SCAN_RSP";
    case 0xFF:                               return "-";
    default:                                 return "?";
  }
}

static uint8_t hciCode(int status) {
  if (status >= BLE_HS_ERR_HCI_BASE && status < BLE_HS_ERR_HCI_BASE + 0x100) {
    return (uint8_t)(status - BLE_HS_ERR_HCI_BASE);
  }
  return 0xFF;
}

// Caller holds rlinkMux.
static State nextIdleStateLocked(unsigned long now) {
  if (pairRequested && (long)(now - pairUntil) < 0) return ST_PAIR_SCAN;
  pairRequested = false;
  return bonded ? ST_WAIT : ST_IDLE;
}

// Caller holds rlinkMux.
static int16_t startWakeLocked(unsigned long now) {
  int16_t idx = (int16_t)(wakeCount % WAKE_RING);
  Wake& w = wakes[idx];
  w = {};
  w.at = now / 1000;
  w.advType = 0xFF;
  w.advToConnMs = w.connToEncMs = w.encToKeyMs = -1;
  wakeCount++;
  return idx;
}

static uint16_t msToUnits(uint16_t ms) {
  return (uint16_t)((uint32_t)ms * 1000 / 625);
}

static void fillConnParams(ble_gap_conn_params& p) {
  p = {};
  p.scan_itvl = msToUnits(scanIntervalMs);
  p.scan_window = msToUnits(scanWindowMs);
  p.itvl_min = FB_CONN_ITVL;
  p.itvl_max = FB_CONN_ITVL;
  p.latency = 0;
  p.supervision_timeout = FB_SUPERVISION_TMO;
  p.min_ce_len = 0;
  p.max_ce_len = 0;
}

static bool startConnect(const ble_addr_t& peer, int32_t timeoutMs) {
  ble_gap_conn_params p;
  fillConnParams(p);
  portENTER_CRITICAL(&rlinkMux);
  state = ST_CONNECTING;
  portEXIT_CRITICAL(&rlinkMux);

  int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &peer, timeoutMs, &p, gapEvent, nullptr);
  if (rc != 0) {
    unsigned long now = millis();
    portENTER_CRITICAL(&rlinkMux);
    if (state == ST_CONNECTING) state = nextIdleStateLocked(now);
    portEXIT_CRITICAL(&rlinkMux);
    logf("Connect to %s failed to start, rc=%d", addrText(peer).c_str(), rc);
    return false;
  }
  return true;
}

static bool startScan() {
  ble_gap_disc_params p = {};
  p.itvl = msToUnits(scanIntervalMs);
  p.window = msToUnits(scanWindowMs);
  p.filter_policy = 0;
  p.limited = 0;
  p.passive = 1;
  p.filter_duplicates = 0;

  int32_t dur = BLE_HS_FOREVER;
  unsigned long now = millis();
  portENTER_CRITICAL(&rlinkMux);
  State st = state;
  unsigned long until = pairUntil;
  portEXIT_CRITICAL(&rlinkMux);
  if (st == ST_PAIR_SCAN) {
    long left = (long)(until - now);
    if (left <= 0) return false;
    dur = left;
  }
  int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, dur, &p, gapEvent, nullptr);
  if (rc != 0 && rc != BLE_HS_EALREADY) {
    logf("Scan start failed, rc=%d", rc);
    return false;
  }
  portENTER_CRITICAL(&rlinkMux);
  lastReportAt = millis();
  portEXIT_CRITICAL(&rlinkMux);
  return true;
}

static void stopMaster() {
  if (ble_gap_disc_active()) {
    int rc = ble_gap_disc_cancel();
    static unsigned long lastFailLog = 0;
    if (rc != 0 && millis() - lastFailLog > 5000) {
      lastFailLog = millis();
      logf("Scan cancel failed, rc=%d", rc);
    }
  }
  if (ble_gap_conn_active()) ble_gap_conn_cancel();
}

// Chained post-encryption setup (NimBLE host task only): subscribe key +
// consumer reports, read battery, then mirror the hood's cached LED state.
static uint8_t setupStep = 0;
static bool keySubOk = false;
static void runSetupStep(uint16_t conn);

static bool isActiveConn(uint16_t conn) {
  portENTER_CRITICAL(&rlinkMux);
  bool active = (conn != BLE_HS_CONN_HANDLE_NONE && conn == fbConn);
  portEXIT_CRITICAL(&rlinkMux);
  return active;
}

static int onSetupDone(uint16_t conn, const ble_gatt_error* err, ble_gatt_attr* attr, void*) {
  if (!isActiveConn(conn)) return 0;

  int status = err ? err->status : 0;
  if (status == BLE_HS_ENOTCONN) return 0;

  if (status != 0 && status != BLE_HS_EDONE) {
    logf("Setup step %u error %d (handle 0x%02X)", setupStep, status, err->att_handle);
    if (setupStep == 0) {
      // Without keyboard report notifications the remote cannot send keys.
      keySubOk = false;
      ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
      return 0;
    }
  } else {
    if (setupStep == 0) {
      keySubOk = true;
      portENTER_CRITICAL(&rlinkMux);
      if (conn == fbConn) keySubReady = true;
      portEXIT_CRITICAL(&rlinkMux);
    } else if (setupStep == 2 && attr && attr->om) {
      uint8_t v = 0;
      uint16_t n = 0;
      if (ble_hs_mbuf_to_flat(attr->om, &v, 1, &n) == 0 && n == 1) {
        batteryPct = v;
        logf("Battery %u %%", v);
      }
    }
  }
  setupStep++;
  runSetupStep(conn);
  return 0;
}

static void runSetupStep(uint16_t conn) {
  if (!isActiveConn(conn)) return;

  static const uint8_t notifyOn[2] = {0x01, 0x00};
  int rc = 0;
  switch (setupStep) {
    case 0:
      rc = ble_gattc_write_flat(conn, FB_KEY_IN_HANDLE + 1, notifyOn, 2, onSetupDone, nullptr);
      break;
    case 1:
      rc = ble_gattc_write_flat(conn, FB_CONSUMER_IN_HANDLE + 1, notifyOn, 2, onSetupDone, nullptr);
      break;
    case 2:
      rc = ble_gattc_read(conn, FB_BATTERY_HANDLE, onSetupDone, nullptr);
      break;
    case 3: {
      if (!keySubOk) return;
      uint8_t leds[bfb5::LED_REPORT_LEN];
      unsigned long startedAt = 0;
      portENTER_CRITICAL(&rlinkMux);
      if (conn != fbConn) {
        portEXIT_CRITICAL(&rlinkMux);
        return;
      }
      memcpy(leds, lastLeds, sizeof(leds));
      startedAt = connAt;
      linkReady = true;
      portEXIT_CRITICAL(&rlinkMux);
      rc = ble_gattc_write_no_rsp_flat(conn, FB_LED_OUT_HANDLE, leds, sizeof(leds));
      logf("Subscribed, sent LEDs %02X %02X %02X (rc=%d), %lu ms after connect",
           leds[0], leds[1], leds[2], rc, millis() - startedAt);
      return;
    }
    default:
      return;
  }
  if (rc != 0) {
    logf("Setup step %u failed to start, rc=%d", setupStep, rc);
    if (setupStep == 0) {
      keySubOk = false;
      ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
      return;
    }
    setupStep++;
    runSetupStep(conn);
  }
}

static int gapEvent(ble_gap_event* event, void*) {
  ble_gap_conn_desc desc;
  switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
      const ble_gap_disc_desc& d = event->disc;
      unsigned long now = millis();
      scanReports++;

      portENTER_CRITICAL(&rlinkMux);
      lastReportAt = now;
      State st = state;
      ble_addr_t target = fbAddr;
      bool hasTarget = bonded;
      portEXIT_CRITICAL(&rlinkMux);

      if (st == ST_PAIR_SCAN) {
        if (d.event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) break;
        if (!bfb5::isRemotePairingAdv(d.data, d.length_data)) break;
        char hex[31 * 3 + 1];
        berbel::formatStatusRaw(d.data, d.length_data, hex, sizeof(hex));
        logf("Found pairing remote %s (type %u), RSSI %d, %s: %s",
             addrText(d.addr).c_str(), d.addr.type, d.rssi, advTypeName(d.event_type), hex);
        ble_gap_disc_cancel();
        portENTER_CRITICAL(&rlinkMux);
        pairingRun = true;
        curIdx = startWakeLocked(now);
        wakes[curIdx].advType = d.event_type;
        wakes[curIdx].advRssi = d.rssi;
        wakes[curIdx].advCount = 1;
        advAt = now;
        portEXIT_CRITICAL(&rlinkMux);
        startConnect(d.addr, CONNECT_TIMEOUT_MS);
        break;
      }
      if (st != ST_WAIT || !hasTarget || ble_addr_cmp(&d.addr, &target) != 0) break;
      portENTER_CRITICAL(&rlinkMux);
      curIdx = startWakeLocked(now);
      wakes[curIdx].advType = d.event_type;
      wakes[curIdx].advRssi = d.rssi;
      wakes[curIdx].advCount = 1;
      advAt = now;
      pairingRun = false;
      portEXIT_CRITICAL(&rlinkMux);
      logf("Remote advertising: %s RSSI %d", advTypeName(d.event_type), d.rssi);
      ble_gap_disc_cancel();
      startConnect(target, CONNECT_TIMEOUT_MS);
      break;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE: {
      unsigned long now = millis();
      bool expired = false;
      portENTER_CRITICAL(&rlinkMux);
      if (state == ST_PAIR_SCAN && (long)(now - pairUntil) >= 0) {
        pairRequested = false;
        state = bonded ? ST_WAIT : ST_IDLE;
        expired = true;
      }
      portEXIT_CRITICAL(&rlinkMux);
      if (expired) logf("Pairing scan timed out, no remote found");
      break;
    }

    case BLE_GAP_EVENT_CONNECT: {
      unsigned long now = millis();
      if (event->connect.status != 0) {
        logf("Connect failed: status %d", event->connect.status);
        portENTER_CRITICAL(&rlinkMux);
        if (curIdx >= 0) {
          wakes[curIdx].reason = 0xFE;
          curIdx = -1;
        }
        advAt = 0;
        pairingRun = false;
        state = nextIdleStateLocked(now);
        portEXIT_CRITICAL(&rlinkMux);
        break;
      }
      portENTER_CRITICAL(&rlinkMux);
      fbConn = event->connect.conn_handle;
      connAt = now;
      encAt = 0;
      secTries = 0;
      keySubReady = false;
      linkReady = false;
      state = ST_CONNECTED;
      if (curIdx < 0) curIdx = startWakeLocked(now);
      if (advAt) wakes[curIdx].advToConnMs = (int32_t)(now - advAt);
      portEXIT_CRITICAL(&rlinkMux);

      if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
        logf("Connected to %s (handle %u), interval %u ms, timeout %u ms",
             addrText(desc.peer_id_addr).c_str(), event->connect.conn_handle,
             desc.conn_itvl * 5 / 4, desc.supervision_timeout * 10);
      }
      break;
    }

    case BLE_GAP_EVENT_DISCONNECT: {
      unsigned long now = millis();
      uint8_t code = hciCode(event->disconnect.reason);
      unsigned long linkMs = 0;
      uint16_t reports = 0;
      portENTER_CRITICAL(&rlinkMux);
      linkMs = now - connAt;
      if (curIdx >= 0) {
        reports = wakes[curIdx].reports;
        wakes[curIdx].linkS = linkMs / 1000;
        wakes[curIdx].reason = code;
        curIdx = -1;
      }
      advAt = 0;
      encAt = 0;
      keySubReady = false;
      linkReady = false;
      fbConn = BLE_HS_CONN_HANDLE_NONE;
      pairingRun = false;
      disconnectedLatch = true;
      state = nextIdleStateLocked(now);
      portEXIT_CRITICAL(&rlinkMux);
      logf("Disconnected: HCI 0x%02X after %lu ms, %u reports", code, linkMs, reports);
      break;
    }

    case BLE_GAP_EVENT_ENC_CHANGE: {
      if (event->enc_change.status != 0) {
        logf("Encryption failed: status %d", event->enc_change.status);
        ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        break;
      }
      if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) != 0 ||
          !desc.sec_state.encrypted || !desc.sec_state.bonded) {
        logf("Peer not encrypted+bonded after ENC_CHANGE, disconnecting");
        ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        break;
      }
      unsigned long now = millis();
      bool isPair = false;
      ble_addr_t oldAddr = {};
      bool deleteOld = false;
      unsigned long encDelay = 0;

      portENTER_CRITICAL(&rlinkMux);
      encAt = now;
      encDelay = now - connAt;
      if (curIdx >= 0) wakes[curIdx].connToEncMs = (int32_t)encDelay;
      isPair = pairingRun;
      if (isPair) {
        if (bonded && ble_addr_cmp(&fbAddr, &desc.peer_id_addr) != 0) {
          oldAddr = fbAddr;
          deleteOld = true;
        }
        fbAddr = desc.peer_id_addr;
        bonded = true;
        pairRequested = false;
        pendingSaveAddr = true;
      }
      portEXIT_CRITICAL(&rlinkMux);

      if (deleteOld) ble_store_util_delete_peer(&oldAddr);
      logf("Encrypted after %lu ms, bonded=%d, key size %u", encDelay,
           desc.sec_state.bonded, desc.sec_state.key_size);
      if (isPair) logf("Saved remote bond for %s", addrText(desc.peer_id_addr).c_str());

      setupStep = 0;
      keySubOk = false;
      runSetupStep(event->enc_change.conn_handle);
      break;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING:
      if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
        logf("Remote re-pairing, replacing old bond");
        ble_store_util_delete_peer(&desc.peer_id_addr);
      }
      return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_NOTIFY_RX: {
      uint8_t buf[bfb5::VENDOR_REPORT_LEN];
      uint16_t n = 0;
      ble_hs_mbuf_to_flat(event->notify_rx.om, buf, sizeof(buf), &n);
      unsigned long now = millis();

      bool allowForward = false;
      portENTER_CRITICAL(&rlinkMux);
      allowForward = keySubReady && event->notify_rx.conn_handle == fbConn && encAt != 0;
      if (curIdx >= 0) {
        wakes[curIdx].reports++;
        if (event->notify_rx.attr_handle == FB_KEY_IN_HANDLE && n >= 3 && buf[2] != 0 &&
            wakes[curIdx].firstKey == 0) {
          wakes[curIdx].firstKey = buf[2];
          if (encAt) wakes[curIdx].encToKeyMs = (int32_t)(now - encAt);
        }
      }
      portEXIT_CRITICAL(&rlinkMux);

      if (allowForward && event->notify_rx.attr_handle == FB_KEY_IN_HANDLE &&
          n == bfb5::KEY_REPORT_LEN && keyFn) {
        keyFn(buf, n);
      }
      break;
    }

    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
    case BLE_GAP_EVENT_L2CAP_UPDATE_REQ:
    case BLE_GAP_EVENT_CONN_UPDATE:
    case BLE_GAP_EVENT_MTU:
    case BLE_GAP_EVENT_NOTIFY_TX:
      break;

    default:
      break;
  }
  return 0;
}

void setup(Print& log, KeyReportFn onKeyReport) {
  logp = &log;
  keyFn = onKeyReport;
  nvs.begin("fbridge", false);
  bool en = nvs.getBool("on", true);
  scanMode = nvs.getUChar("mode", 0);
  scanWindowMs = nvs.getUShort("win", 30);
  scanIntervalMs = nvs.getUShort("itvl", 150);
  ble_addr_t storedAddr = {};
  bool hasStored = nvs.getBytes("addr", &storedAddr, sizeof(storedAddr)) == sizeof(storedAddr);
  if (hasStored) {
    ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
    int n = 0;
    bool found = false;
    if (ble_store_util_bonded_peers(peers, &n, MYNEWT_VAL(BLE_STORE_MAX_BONDS)) == 0) {
      for (int i = 0; i < n; i++) found |= ble_addr_cmp(&peers[i], &storedAddr) == 0;
    }
    if (!found) {
      logf("Stored remote %s has no bond anymore", addrText(storedAddr).c_str());
      hasStored = false;
      nvs.remove("addr");
    }
  }
  portENTER_CRITICAL(&rlinkMux);
  on = en;
  fbAddr = storedAddr;
  bonded = hasStored;
  state = hasStored ? ST_WAIT : ST_IDLE;
  portEXIT_CRITICAL(&rlinkMux);

  logf("Bridge %s, remote %s, mode %u, scan %u/%u ms",
       en ? "enabled" : "disabled",
       hasStored ? addrText(storedAddr).c_str() : "none",
       scanMode, scanWindowMs, scanIntervalMs);
}

void stopScan() {
  portENTER_CRITICAL(&rlinkMux);
  State st = state;
  portEXIT_CRITICAL(&rlinkMux);
  if (st == ST_PAIR_SCAN || st == ST_WAIT || st == ST_CONNECTING) stopMaster();
  unsigned long now = millis();
  portENTER_CRITICAL(&rlinkMux);
  if (state == ST_CONNECTING) state = nextIdleStateLocked(now);
  portEXIT_CRITICAL(&rlinkMux);
}

void loop(bool hoodPairing, bool radioBusy) {
  // Persist any newly bonded remote address from Core 1 (never inside NimBLE task).
  ble_addr_t addrToSave = {};
  bool doSave = false;
  portENTER_CRITICAL(&rlinkMux);
  if (pendingSaveAddr && bonded) {
    addrToSave = fbAddr;
    pendingSaveAddr = false;
    doSave = true;
  }
  bool enabledNow = on;
  State st = state;
  uint16_t conn = fbConn;
  unsigned long cAt = connAt;
  unsigned long eAt = encAt;
  uint8_t tries = secTries;
  bool isPairRun = pairingRun;
  unsigned long pUntil = pairUntil;
  unsigned long lastRpt = lastReportAt;
  ble_addr_t target = fbAddr;
  portEXIT_CRITICAL(&rlinkMux);

  if (doSave) {
    nvs.putBytes("addr", &addrToSave, sizeof(addrToSave));
  }

  bool idle = !enabledNow || hoodPairing || radioBusy;
  if (idle) {
    if (st == ST_PAIR_SCAN || st == ST_WAIT || st == ST_CONNECTING) stopMaster();
    unsigned long now = millis();
    portENTER_CRITICAL(&rlinkMux);
    if (state == ST_CONNECTING) state = nextIdleStateLocked(now);
    portEXIT_CRITICAL(&rlinkMux);
    return;
  }

  // Sample `now` AFTER reading timestamps under `rlinkMux` so subtraction cannot underflow.
  unsigned long now = millis();
  if (st == ST_CONNECTED && conn != BLE_HS_CONN_HANDLE_NONE && eAt == 0) {
    long since = (long)(now - cAt);
    if (since >= 0) {
      if ((tries == 0 && since >= SEC_START_MS) || (tries == 1 && since >= SEC_RETRY_MS)) {
        if (isPairRun && tries == 0) {
          // Clear any stale bond for this peer so NimBLE pairs fresh instead of
          // failing encryption when the physical remote lost its keys.
          ble_gap_conn_desc desc;
          if (ble_gap_conn_find(conn, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
          }
        }
        int rc = ble_gap_security_initiate(conn);
        logf("Initiated security (%s), rc=%d", isPairRun ? "pairing" : "reconnect", rc);
        portENTER_CRITICAL(&rlinkMux);
        if (fbConn == conn) secTries = tries + 1;
        portEXIT_CRITICAL(&rlinkMux);
      } else if (since >= SEC_GIVE_UP_MS) {
        logf("Not encrypted after %ld s, disconnecting", since / 1000);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        portENTER_CRITICAL(&rlinkMux);
        if (fbConn == conn) connAt = now;
        portEXIT_CRITICAL(&rlinkMux);
      }
    }
  }

  if (st == ST_PAIR_SCAN && (long)(now - pUntil) >= 0) {
    stopMaster();
    portENTER_CRITICAL(&rlinkMux);
    pairRequested = false;
    if (state == ST_PAIR_SCAN) state = bonded ? ST_WAIT : ST_IDLE;
    portEXIT_CRITICAL(&rlinkMux);
    logf("Pairing scan ended");
    return;
  }
  if (st != ST_PAIR_SCAN && st != ST_WAIT) return;

  long silentMs = (long)(now - lastRpt);
  if (ble_gap_disc_active() && silentMs > SCAN_STALL_MS &&
      (long)(now - lastStartTry) > SCAN_STALL_MS) {
    scanRestarts++;
    lastStartTry = now;
    int rc = ble_gap_disc_cancel();
    logf("Scan silent for %ld s, restarting (#%u, cancel rc=%d)",
         silentMs / 1000, scanRestarts, rc);
    return;
  }
  if (ble_gap_disc_active() || ble_gap_conn_active()) return;
  if (lastStartTry != 0 && (long)(now - lastStartTry) < 500) return;
  lastStartTry = now;

  if (st == ST_WAIT && scanMode == 1) {
    portENTER_CRITICAL(&rlinkMux);
    advAt = 0;
    curIdx = -1;
    pairingRun = false;
    portEXIT_CRITICAL(&rlinkMux);
    startConnect(target, BLE_HS_FOREVER);
    return;
  }
  startScan();
}

void startPairing() {
  uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
  unsigned long until = millis() + PAIR_SCAN_MS;
  bool wasOff = false;

  portENTER_CRITICAL(&rlinkMux);
  if (!on) {
    on = true;
    wasOff = true;
  }
  conn = fbConn;
  pairRequested = true;
  pairUntil = until;
  if (conn == BLE_HS_CONN_HANDLE_NONE) {
    state = ST_PAIR_SCAN;
  }
  portEXIT_CRITICAL(&rlinkMux);

  if (wasOff) nvs.putBool("on", true);
  if (conn != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
  }
  stopMaster();
  lastStartTry = 0;
  logf("Scanning 2 min for 751A remote in pairing mode (hold \"1\" + \"P\" > 3 s)");
}

void unpair() {
  uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
  ble_addr_t oldAddr = {};
  bool wasBonded = false;

  portENTER_CRITICAL(&rlinkMux);
  conn = fbConn;
  oldAddr = fbAddr;
  wasBonded = bonded;
  bonded = false;
  pairingRun = false;
  pairRequested = false;
  pendingSaveAddr = false;
  keySubReady = false;
  linkReady = false;
  state = ST_IDLE;
  portEXIT_CRITICAL(&rlinkMux);

  if (conn != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
  }
  stopMaster();
  if (wasBonded) {
    ble_store_util_delete_peer(&oldAddr);
    logf("Removed remote bond %s", addrText(oldAddr).c_str());
  }
  nvs.remove("addr");
}

void setEnabled(bool enable) {
  uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
  portENTER_CRITICAL(&rlinkMux);
  on = enable;
  if (!enable) pairRequested = false;
  conn = fbConn;
  portEXIT_CRITICAL(&rlinkMux);

  nvs.putBool("on", enable);
  if (!enable && conn != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
  }
  logf("Bridge %s", enable ? "enabled" : "disabled");
}

bool enabled() {
  portENTER_CRITICAL(&rlinkMux);
  bool en = on;
  portEXIT_CRITICAL(&rlinkMux);
  return en;
}

void sendLeds(const uint8_t* leds, bool saveAsLast) {
  uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
  bool canSend = false;
  portENTER_CRITICAL(&rlinkMux);
  if (saveAsLast) memcpy(lastLeds, leds, bfb5::LED_REPORT_LEN);
  canSend = linkReady && fbConn != BLE_HS_CONN_HANDLE_NONE;
  conn = fbConn;
  portEXIT_CRITICAL(&rlinkMux);

  if (!canSend) return;
  int rc = ble_gattc_write_no_rsp_flat(conn, FB_LED_OUT_HANDLE, leds, bfb5::LED_REPORT_LEN);
  if (rc != 0) logf("Forwarding LEDs to remote failed, rc=%d", rc);
}

void setScan(uint8_t mode, uint16_t windowMs, uint16_t intervalMs) {
  scanMode = mode;
  scanWindowMs = windowMs;
  scanIntervalMs = intervalMs;
  nvs.putUChar("mode", mode);
  nvs.putUShort("win", windowMs);
  nvs.putUShort("itvl", intervalMs);
  stopMaster();
  unsigned long now = millis();
  portENTER_CRITICAL(&rlinkMux);
  if (state == ST_CONNECTING) state = nextIdleStateLocked(now);
  portEXIT_CRITICAL(&rlinkMux);
  logf("Scan config: mode %u, %u/%u ms", mode, windowMs, intervalMs);
}

bool isRemote(const ble_addr_t& addr) {
  portENTER_CRITICAL(&rlinkMux);
  bool match = bonded && ble_addr_cmp(&addr, &fbAddr) == 0;
  portEXIT_CRITICAL(&rlinkMux);
  return match;
}

uint16_t connHandle() {
  portENTER_CRITICAL(&rlinkMux);
  uint16_t conn = fbConn;
  portEXIT_CRITICAL(&rlinkMux);
  return conn;
}

bool ready() {
  portENTER_CRITICAL(&rlinkMux);
  bool r = linkReady;
  portEXIT_CRITICAL(&rlinkMux);
  return r;
}

int battery() { return batteryPct; }

bool consumeDisconnected() {
  portENTER_CRITICAL(&rlinkMux);
  bool d = disconnectedLatch;
  disconnectedLatch = false;
  portEXIT_CRITICAL(&rlinkMux);
  return d;
}

void appendJson(String& j) {
  Wake snap[WAKE_RING];
  uint16_t wc = 0;
  uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
  State st = ST_IDLE;
  bool en = false;
  bool hasBond = false;
  ble_addr_t addr = {};
  bool encrypted = false;

  portENTER_CRITICAL(&rlinkMux);
  en = on;
  st = state;
  hasBond = bonded;
  addr = fbAddr;
  conn = fbConn;
  encrypted = (conn != BLE_HS_CONN_HANDLE_NONE && encAt != 0);
  wc = wakeCount;
  uint16_t n = wc < WAKE_RING ? wc : WAKE_RING;
  for (uint16_t i = 0; i < n; i++) {
    snap[i] = wakes[(wc - n + i) % WAKE_RING];
  }
  portEXIT_CRITICAL(&rlinkMux);

  int8_t rssi = 0;
  if (conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_conn_rssi(conn, &rssi);

  j += ",\"fb\":{\"on\":"; j += en ? "true" : "false";
  j += ",\"state\":\""; j += STATE_NAMES[st]; j += '"';
  j += ",\"addr\":\""; j += hasBond ? addrText(addr).c_str() : ""; j += '"';
  j += ",\"conn\":"; j += conn != BLE_HS_CONN_HANDLE_NONE ? "true" : "false";
  j += ",\"rssi\":"; j += rssi;
  j += ",\"enc\":"; j += encrypted ? "true" : "false";
  j += ",\"battery\":"; j += batteryPct;
  j += ",\"mode\":"; j += scanMode;
  j += ",\"win\":"; j += scanWindowMs;
  j += ",\"itvl\":"; j += scanIntervalMs;
  j += ",\"wakes\":"; j += wc;
  j += ",\"scan_active\":"; j += ble_gap_disc_active() ? "true" : "false";
  j += ",\"scan_reports\":"; j += scanReports;
  j += ",\"scan_restarts\":"; j += scanRestarts;
  j += ",\"wake_log\":[";
  for (uint16_t i = 0; i < n; i++) {
    const Wake& w = snap[i];
    char rec[128];
    snprintf(rec, sizeof(rec), "%s[%lu,\"%s\",%d,%u,%ld,%ld,%ld,\"%02X\",%u,%lu,\"0x%02X\"]",
             i ? "," : "", (unsigned long)w.at, advTypeName(w.advType), w.advRssi, w.advCount,
             (long)w.advToConnMs, (long)w.connToEncMs, (long)w.encToKeyMs, w.firstKey,
             w.reports, (unsigned long)w.linkS, w.reason);
    j += rec;
  }
  j += "]}";
}

}  // namespace rlink

#endif  // ENABLE_REMOTE_BRIDGE
