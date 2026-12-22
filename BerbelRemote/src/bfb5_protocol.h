/**
 * Berbel BFB 5 ("Model 751A") - pure protocol data and logic (no Arduino/NimBLE).
 *
 * Unlike the BFB 6bT/7bT/8bT remotes, the BFB 5 (shipped with ~2018 hoods such
 * as the Skyline Edge BDL-115-SKE-2-W) is a pure BLE HID keyboard without the
 * proprietary f004 service. Keys are sent as HID keyboard input reports (report
 * ID 2, 8 bytes) and the hood reports its state back via the 3-byte LED output
 * report that drives the remote's key backlighting.
 *
 * Reverse engineered and measured on a real BFB 5 / 751A and Skyline Edge 2018
 * by Tim Gauding (@derFrink, https://github.com/derFrink/Berbel-Bridge-32).
 */
#pragma once

#include <cstdint>
#include <cstring>

#include "berbel_protocol.h"

namespace bfb5 {

// ----------------------------------------------------------------------------
// Identity
// ----------------------------------------------------------------------------
static const char DEVICE_NAME[] = "Hood BLE";
static const uint16_t APPEARANCE = 0x0180;  // Generic Remote Control

// PnP ID: vendor source USB (0x02), VID 0x119B (ruwido), PID 0x2129, ver 0x0001
static const uint8_t PNP_ID[7] = {0x02, 0x9B, 0x11, 0x29, 0x21, 0x01, 0x00};

// HID 1.11, country 0, flags 0x02 (normally connectable)
static const uint8_t HID_INFO[4] = {0x11, 0x01, 0x00, 0x02};

// Battery Level report reference (report ID 4, input)
static const uint8_t BATTERY_REPORT_REF[2] = {0x04, 0x01};

// ----------------------------------------------------------------------------
// Report Map, byte for byte as read from a real 751A (handle 0x1D)
// ----------------------------------------------------------------------------
static const uint8_t REPORT_MAP[] = {
  0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x02, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00,
  0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x75, 0x08,
  0x95, 0x06, 0x15, 0x00, 0x25, 0xFF, 0x05, 0x07, 0x19, 0x00, 0x29, 0xFF, 0x81, 0x00, 0x15, 0x01,
  0x25, 0x03, 0x75, 0x02, 0x05, 0x08, 0x09, 0x3C, 0xA1, 0x02, 0x05, 0x07, 0x19, 0x3A, 0x29, 0x41,
  0xA1, 0x02, 0x05, 0x08, 0x09, 0x41, 0x09, 0x3D, 0x09, 0x3F, 0x95, 0x08, 0x91, 0x00, 0xC0, 0x95,
  0x01, 0x05, 0x07, 0x09, 0x4B, 0xA1, 0x02, 0x09, 0x41, 0x09, 0x3D, 0x09, 0x3F, 0x91, 0x00, 0xC0,
  0x05, 0x07, 0x09, 0x4E, 0xA1, 0x02, 0x09, 0x41, 0x09, 0x3D, 0x09, 0x3F, 0x91, 0x00, 0xC0, 0x05,
  0x07, 0x09, 0x52, 0xA1, 0x02, 0x09, 0x41, 0x09, 0x3D, 0x09, 0x3F, 0x91, 0x00, 0xC0, 0x05, 0x07,
  0x09, 0x51, 0xA1, 0x02, 0x09, 0x41, 0x09, 0x3D, 0x09, 0x3F, 0x91, 0x00, 0xC0, 0xC0, 0xC0, 0x05,
  0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01,
  0x15, 0x00, 0x26, 0xFF, 0x03, 0x81, 0x00, 0xC0, 0x06, 0x00, 0xFF, 0x09, 0x00, 0xA1, 0x01, 0x85,
  0x0F, 0x15, 0x00, 0x25, 0xFF, 0x75, 0x08, 0x95, 0x14, 0x09, 0x00, 0x81, 0x02, 0x09, 0x00, 0x91,
  0x02, 0xC0,
};
static_assert(sizeof(REPORT_MAP) == 194, "Report Map must be the 194 bytes read from the 751A");

// ----------------------------------------------------------------------------
// Advertising payload (exact 751A pairing payload + scan response)
// ----------------------------------------------------------------------------
static const uint8_t ADV_TEMPLATE[] = {
  0x02, 0x01, 0x05,                                    // Flags (byte 2 patched)
  0x03, 0x19, 0x80, 0x01,                              // Appearance 0x0180
  0x05, 0x02, 0x12, 0x18, 0x0F, 0x18,                  // Incomplete 16-bit UUIDs 0x1812, 0x180F
  0x04, 0x0D, 0x0C, 0x05, 0x00,                        // Class of Device 0x00050C
  0x09, 0x09, 'H', 'o', 'o', 'd', ' ', 'B', 'L', 'E',  // Complete local name
};
static const uint8_t SCAN_RSP[] = {
  0x09, 0x09, 'H', 'o', 'o', 'd', ' ', 'B', 'L', 'E',
};
static_assert(sizeof(ADV_TEMPLATE) <= 31, "advertising payload too long");

inline void buildAdvData(bool pairing, uint8_t out[sizeof(ADV_TEMPLATE)], uint8_t* outLen) {
  memcpy(out, ADV_TEMPLATE, sizeof(ADV_TEMPLATE));
  out[2] = pairing ? 0x05 : 0x04;
  *outLen = sizeof(ADV_TEMPLATE);
}

// ----------------------------------------------------------------------------
// Report IDs and sizes
// ----------------------------------------------------------------------------
static const uint8_t RID_KEYBOARD = 0x02;  // input 8 bytes (keys), output 3 bytes (LEDs)
static const uint8_t RID_CONSUMER = 0x03;  // input 2 bytes, unused
static const uint8_t RID_VENDOR   = 0x0F;  // input/output 20 bytes, unused

static const size_t KEY_REPORT_LEN      = 8;
static const size_t LED_REPORT_LEN      = 3;
static const size_t CONSUMER_REPORT_LEN = 2;
static const size_t VENDOR_REPORT_LEN   = 20;

// Report Reference descriptor type values
static const uint8_t REPORT_TYPE_INPUT  = 0x01;
static const uint8_t REPORT_TYPE_OUTPUT = 0x02;

// ----------------------------------------------------------------------------
// Key codes (HID keyboard usages, sent in byte 2 of the 8-byte input report)
// ----------------------------------------------------------------------------
static const uint8_t KEY_POWER      = 0x66;  // Keyboard Power
static const uint8_t KEY_FAN_1      = 0x3A;  // F1
static const uint8_t KEY_FAN_2      = 0x3B;  // F2
static const uint8_t KEY_FAN_3      = 0x3C;  // F3
static const uint8_t KEY_FAN_P      = 0x3D;  // F4 (Power stage)
static const uint8_t KEY_SYNC       = 0x3E;  // F5
static const uint8_t KEY_RECIRC     = 0x3F;  // F6 (Umluft)
static const uint8_t KEY_MULTI      = 0x40;  // F7
static const uint8_t KEY_NACHLAUF   = 0x41;  // F8 (Afterrun)
static const uint8_t KEY_LIGHT_UP   = 0x4B;  // Page Up (Oberlicht / Effekt)
static const uint8_t KEY_LIGHT_DOWN = 0x4E;  // Page Down (Unterlicht / Kochfeld)
static const uint8_t KEY_LIFT_UP    = 0x52;  // Up Arrow
static const uint8_t KEY_LIFT_DOWN  = 0x51;  // Down Arrow

// Build an 8-byte HID keyboard input report for one key (0x00 = release).
inline void buildKeyReport(uint8_t code, uint8_t out[KEY_REPORT_LEN]) {
  memset(out, 0, KEY_REPORT_LEN);
  out[2] = code;
}

// ----------------------------------------------------------------------------
// LED output report (report ID 2, 3 bytes = 12 fields of 2 bits, LSB first)
// ----------------------------------------------------------------------------
enum LedField : uint8_t {
  LED_F1 = 0, LED_F2, LED_F3, LED_F4, LED_F5, LED_F6, LED_F7, LED_F8,
  LED_PGUP, LED_PGDN, LED_UP, LED_DOWN,
  LED_COUNT
};

// Field values as declared in the Report Map (logical 1..3)
static const uint8_t LED_OFF   = 1;  // usage 0x41 Indicator Off
static const uint8_t LED_ON    = 2;  // usage 0x3D Indicator On
static const uint8_t LED_BLINK = 3;  // usage 0x3F Indicator Slow Blink

inline uint8_t ledField(const uint8_t report[LED_REPORT_LEN], uint8_t field) {
  return (report[field / 4] >> ((field % 4) * 2)) & 0x03;
}

inline bool ledActive(const uint8_t report[LED_REPORT_LEN], uint8_t field) {
  uint8_t v = ledField(report, field);
  return v == LED_ON || v == LED_BLINK;
}

// The hood sends AA AA AA on every connect as a lamp test (every LED on).
inline bool isLampTest(const uint8_t report[LED_REPORT_LEN]) {
  return report[0] == 0xAA && report[1] == 0xAA && report[2] == 0xAA;
}

// Hood state derived from the 3-byte LED output report.
struct DecodedLeds {
  uint8_t fanSpeed = 0;  // 0=off, 1-3=Stufe, 4=Power
  bool lightUp = false;
  bool lightDown = false;
  bool nachlauf = false;
  bool liftUp = false;
  bool liftDown = false;
};

inline DecodedLeds decodeLeds(const uint8_t report[LED_REPORT_LEN]) {
  DecodedLeds d;
  if (ledActive(report, LED_F4))      d.fanSpeed = 4;
  else if (ledActive(report, LED_F3)) d.fanSpeed = 3;
  else if (ledActive(report, LED_F2)) d.fanSpeed = 2;
  else if (ledActive(report, LED_F1)) d.fanSpeed = 1;
  d.lightUp   = ledActive(report, LED_PGUP);
  d.lightDown = ledActive(report, LED_PGDN);
  d.nachlauf  = ledActive(report, LED_F8);
  d.liftUp    = ledActive(report, LED_UP);
  d.liftDown  = ledActive(report, LED_DOWN);
  return d;
}

// On the 751A, the lift LEDs indicate position directly (Up LED lit when up or
// moving up, Down LED lit when down or moving down) rather than transient
// movement flags. Map them onto the same HA Position / Cover State strings.
inline berbel::CoverResult nextLiftState(const char* prevState, const char* prevPosition,
                                         bool liftUp, bool liftDown) {
  if (liftUp && !liftDown) return {"up", "Oben"};
  if (liftDown && !liftUp) return {"down", "Unten"};
  return {prevState, prevPosition};
}

// True when an advertising payload identifies a 751A remote in pairing mode:
// Flags with LE Limited Discoverable (bit 0), 16-bit HID service UUID 0x1812,
// and local name "Hood BLE".
inline bool isRemotePairingAdv(const uint8_t* data, uint8_t len) {
  bool name = false, hid = false, limited = false;
  const size_t nameLen = strlen(DEVICE_NAME);
  for (uint8_t i = 0; i + 1 < len;) {
    uint8_t fieldLen = data[i];
    if (fieldLen == 0 || i + 1 + fieldLen > len) break;
    uint8_t type = data[i + 1];
    const uint8_t* val = data + i + 2;
    uint8_t valLen = (uint8_t)(fieldLen - 1);
    if (type == 0x01 && valLen >= 1) limited = (val[0] & 0x01) != 0;
    if ((type == 0x02 || type == 0x03) && valLen >= 2) {
      for (uint8_t k = 0; k + 1 < valLen; k += 2) {
        if (val[k] == 0x12 && val[k + 1] == 0x18) hid = true;
      }
    }
    if ((type == 0x08 || type == 0x09) && valLen == nameLen &&
        memcmp(val, DEVICE_NAME, valLen) == 0) {
      name = true;
    }
    i = (uint8_t)(i + fieldLen + 1);
  }
  return name && hid && limited;
}

}  // namespace bfb5
