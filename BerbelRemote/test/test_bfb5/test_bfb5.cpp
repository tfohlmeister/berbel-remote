/**
 * Host-side unit tests for the Berbel BFB 5 ("Model 751A") BLE HID protocol.
 * Runs in PlatformIO's `native` environment (no ESP32 required):
 *
 *   pio test -e native
 */
#include <unity.h>

#include "bfb5_protocol.h"

using namespace bfb5;

// ----------------------------------------------------------------------------
// buildKeyReport
// ----------------------------------------------------------------------------
void test_build_key_report_press(void) {
  uint8_t report[KEY_REPORT_LEN];
  memset(report, 0xFF, sizeof(report));
  buildKeyReport(KEY_FAN_1, report);

  const uint8_t expected[KEY_REPORT_LEN] = {0x00, 0x00, 0x3A, 0x00, 0x00, 0x00, 0x00, 0x00};
  TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, report, KEY_REPORT_LEN);
}

void test_build_key_report_release(void) {
  uint8_t report[KEY_REPORT_LEN];
  buildKeyReport(0x00, report);

  const uint8_t expected[KEY_REPORT_LEN] = {0};
  TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, report, KEY_REPORT_LEN);
}

// ----------------------------------------------------------------------------
// isLampTest
// ----------------------------------------------------------------------------
void test_lamp_test_all_0xaa(void) {
  const uint8_t report[LED_REPORT_LEN] = {0xAA, 0xAA, 0xAA};
  TEST_ASSERT_TRUE(isLampTest(report));
}

void test_lamp_test_idle_is_false(void) {
  const uint8_t report[LED_REPORT_LEN] = {0x55, 0x55, 0x55};
  TEST_ASSERT_FALSE(isLampTest(report));
}

void test_lamp_test_partial_is_false(void) {
  const uint8_t report[LED_REPORT_LEN] = {0xAA, 0xAA, 0x55};
  TEST_ASSERT_FALSE(isLampTest(report));
}

// ----------------------------------------------------------------------------
// decodeLeds - values measured on a real 2018 Skyline Edge (REVERSE_ENGINEERING.md)
// ----------------------------------------------------------------------------
void test_decode_all_off(void) {
  const uint8_t report[LED_REPORT_LEN] = {0x55, 0x55, 0x55};
  DecodedLeds d = decodeLeds(report);
  TEST_ASSERT_EQUAL_UINT8(0, d.fanSpeed);
  TEST_ASSERT_FALSE(d.lightUp);
  TEST_ASSERT_FALSE(d.lightDown);
  TEST_ASSERT_FALSE(d.nachlauf);
  TEST_ASSERT_FALSE(d.liftUp);
  TEST_ASSERT_FALSE(d.liftDown);
}

void test_decode_fan_steps(void) {
  const uint8_t step1[LED_REPORT_LEN] = {0x56, 0x55, 0x55};
  const uint8_t step2[LED_REPORT_LEN] = {0x59, 0x55, 0x55};
  const uint8_t step3[LED_REPORT_LEN] = {0x65, 0x55, 0x55};
  const uint8_t power[LED_REPORT_LEN] = {0xD5, 0x55, 0x55};  // P blinking (3)

  TEST_ASSERT_EQUAL_UINT8(1, decodeLeds(step1).fanSpeed);
  TEST_ASSERT_EQUAL_UINT8(2, decodeLeds(step2).fanSpeed);
  TEST_ASSERT_EQUAL_UINT8(3, decodeLeds(step3).fanSpeed);
  TEST_ASSERT_EQUAL_UINT8(4, decodeLeds(power).fanSpeed);
}

void test_decode_nachlauf_with_step1(void) {
  // After pressing Power while running: step 1 steady, Nachlauf blinking
  const uint8_t report[LED_REPORT_LEN] = {0x56, 0xD5, 0x55};
  DecodedLeds d = decodeLeds(report);
  TEST_ASSERT_EQUAL_UINT8(1, d.fanSpeed);
  TEST_ASSERT_TRUE(d.nachlauf);
}

void test_decode_lights(void) {
  const uint8_t lightUp[LED_REPORT_LEN]   = {0x55, 0x55, 0x56};
  const uint8_t lightDown[LED_REPORT_LEN] = {0x55, 0x55, 0x59};
  const uint8_t both[LED_REPORT_LEN]      = {0x55, 0x55, 0x5A};

  TEST_ASSERT_TRUE(decodeLeds(lightUp).lightUp);
  TEST_ASSERT_FALSE(decodeLeds(lightUp).lightDown);

  TEST_ASSERT_FALSE(decodeLeds(lightDown).lightUp);
  TEST_ASSERT_TRUE(decodeLeds(lightDown).lightDown);

  TEST_ASSERT_TRUE(decodeLeds(both).lightUp);
  TEST_ASSERT_TRUE(decodeLeds(both).lightDown);
}

void test_decode_lift_leds(void) {
  const uint8_t liftUp[LED_REPORT_LEN]   = {0x55, 0x55, 0x65};
  const uint8_t liftDown[LED_REPORT_LEN] = {0x55, 0x55, 0x95};

  DecodedLeds up = decodeLeds(liftUp);
  TEST_ASSERT_TRUE(up.liftUp);
  TEST_ASSERT_FALSE(up.liftDown);

  DecodedLeds down = decodeLeds(liftDown);
  TEST_ASSERT_FALSE(down.liftUp);
  TEST_ASSERT_TRUE(down.liftDown);
}

// ----------------------------------------------------------------------------
// nextLiftState
// ----------------------------------------------------------------------------
void test_next_lift_state(void) {
  berbel::CoverResult up = nextLiftState("down", "Unten", true, false);
  TEST_ASSERT_EQUAL_STRING("up", up.state);
  TEST_ASSERT_EQUAL_STRING("Oben", up.position);

  berbel::CoverResult down = nextLiftState("up", "Oben", false, true);
  TEST_ASSERT_EQUAL_STRING("down", down.state);
  TEST_ASSERT_EQUAL_STRING("Unten", down.position);

  // Neither or both LEDs lit: keep previous state
  berbel::CoverResult neither = nextLiftState("down", "Unten", false, false);
  TEST_ASSERT_EQUAL_STRING("down", neither.state);
  TEST_ASSERT_EQUAL_STRING("Unten", neither.position);

  berbel::CoverResult both = nextLiftState("up", "Oben", true, true);
  TEST_ASSERT_EQUAL_STRING("up", both.state);
  TEST_ASSERT_EQUAL_STRING("Oben", both.position);
}

// ----------------------------------------------------------------------------
// buildAdvData
// ----------------------------------------------------------------------------
void test_build_adv_data_pairing_and_normal(void) {
  uint8_t adv[sizeof(ADV_TEMPLATE)];
  uint8_t len = 0;

  buildAdvData(true, adv, &len);
  TEST_ASSERT_EQUAL_UINT8(sizeof(ADV_TEMPLATE), len);
  TEST_ASSERT_EQUAL_UINT8(0x05, adv[2]);  // limited discoverable

  buildAdvData(false, adv, &len);
  TEST_ASSERT_EQUAL_UINT8(sizeof(ADV_TEMPLATE), len);
  TEST_ASSERT_EQUAL_UINT8(0x04, adv[2]);  // non-discoverable
}

// ----------------------------------------------------------------------------
// parseStatusRaw with 3-byte BFB 5 LED report
// ----------------------------------------------------------------------------
void test_parse_status_raw_three_bytes(void) {
  uint8_t out[berbel::STATUS_MAX_LEN] = {0};
  size_t n = berbel::parseStatusRaw("56 D5 55", out, sizeof(out), LED_REPORT_LEN);
  TEST_ASSERT_EQUAL_UINT(3, n);
  TEST_ASSERT_EQUAL_HEX8(0x56, out[0]);
  TEST_ASSERT_EQUAL_HEX8(0xD5, out[1]);
  TEST_ASSERT_EQUAL_HEX8(0x55, out[2]);
}

void test_is_remote_pairing_adv(void) {
  uint8_t adv[sizeof(ADV_TEMPLATE)];
  uint8_t len = 0;

  buildAdvData(true, adv, &len);
  TEST_ASSERT_TRUE(isRemotePairingAdv(adv, len));

  buildAdvData(false, adv, &len);
  TEST_ASSERT_FALSE(isRemotePairingAdv(adv, len));

  // Malformed length byte must not crash or match
  const uint8_t bad[] = {0x02, 0x01, 0x05, 0xFF, 0x09};
  TEST_ASSERT_FALSE(isRemotePairingAdv(bad, sizeof(bad)));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_build_key_report_press);
  RUN_TEST(test_build_key_report_release);
  RUN_TEST(test_lamp_test_all_0xaa);
  RUN_TEST(test_lamp_test_idle_is_false);
  RUN_TEST(test_lamp_test_partial_is_false);
  RUN_TEST(test_decode_all_off);
  RUN_TEST(test_decode_fan_steps);
  RUN_TEST(test_decode_nachlauf_with_step1);
  RUN_TEST(test_decode_lights);
  RUN_TEST(test_decode_lift_leds);
  RUN_TEST(test_next_lift_state);
  RUN_TEST(test_build_adv_data_pairing_and_normal);
  RUN_TEST(test_parse_status_raw_three_bytes);
  RUN_TEST(test_is_remote_pairing_adv);
  return UNITY_END();
}
