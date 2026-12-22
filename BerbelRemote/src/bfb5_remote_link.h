// Optional BLE central bridge to the original Berbel BFB 5 (Model 751A) remote.
//
// Compiled only when ENABLE_REMOTE_BRIDGE is enabled on a REMOTE_BFB_5 build
// (requires NimBLE central + observer roles and MAX_CONNECTIONS >= 2).
// Based on derFrink/Berbel-Bridge-32 (remote_link.h).
#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>

namespace rlink {

// Called in the NimBLE host task for every 8-byte key report from the remote
// (only after encryption, bonding and key-report subscription have completed).
typedef void (*KeyReportFn)(const uint8_t* report, uint16_t len);

// Initialize after NimBLE and the GATT table are up (NVS must be ready).
void setup(Print& log, KeyReportFn onKeyReport);

// Forward the hood's 3-byte LED report so the remote's key LEDs stay in sync.
// When `saveAsLast` is true (normal status, not lamp test), the report is also
// cached and sent immediately whenever the remote connects next.
void sendLeds(const uint8_t* leds, bool saveAsLast = true);

// Call from loop(). Pauses scanning/connecting while hood pairing is active or
// `radioBusy` is true (high-duty directed advertising to the hood overlaps and
// can stall the ESP32 BLE scanner).
void loop(bool hoodPairing, bool radioBusy);

// Cancel any running scan or connect attempt (e.g. right before a hood burst).
void stopScan();

void startPairing();  // 2 min scan for a 751A remote in pairing mode ("1"+"P" > 3 s)
void unpair();
void setEnabled(bool on);
bool enabled();

// mode 0: passive scan then connect; mode 1: direct initiator connect
void setScan(uint8_t mode, uint16_t windowMs, uint16_t intervalMs);

// True when `addr` is the currently bonded original remote, so hood bond
// management skips it.
bool isRemote(const ble_addr_t& addr);
uint16_t connHandle();      // BLE_HS_CONN_HANDLE_NONE when disconnected
bool ready();               // connected, encrypted, bonded and subscribed
int battery();              // percent, or -1 if not read yet
bool consumeDisconnected(); // true once after each remote disconnect

// Appends `,"fb":{...}` to a JSON object string (used by Web UI /api/state).
void appendJson(String& j);

}  // namespace rlink
