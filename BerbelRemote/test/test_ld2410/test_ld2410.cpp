/**
 * Host-side unit tests for the HLK-LD2410 frame parser and MQTT publish policy.
 * Runs in PlatformIO's `native` environment (no ESP32 required):
 *
 *   pio test -e native
 */
#include <unity.h>

#include <cstring>

#include "ld2410_protocol.h"

using namespace ld2410;

namespace {

// Build a valid 23-byte normal periodic reporting frame.
void buildNormalFrame(uint8_t out[23],
                      uint8_t targetState,
                      uint16_t movingDist, uint8_t movingEnergy,
                      uint16_t stillDist, uint8_t stillEnergy,
                      uint16_t detectDist) {
  out[0] = 0xF4; out[1] = 0xF3; out[2] = 0xF2; out[3] = 0xF1;
  out[4] = 0x0D; out[5] = 0x00;  // payload length = 13
  out[6] = 0x02;                 // normal target data
  out[7] = 0xAA;                 // head marker
  out[8] = targetState;
  out[9] = (uint8_t)(movingDist & 0xFF);
  out[10] = (uint8_t)(movingDist >> 8);
  out[11] = movingEnergy;
  out[12] = (uint8_t)(stillDist & 0xFF);
  out[13] = (uint8_t)(stillDist >> 8);
  out[14] = stillEnergy;
  out[15] = (uint8_t)(detectDist & 0xFF);
  out[16] = (uint8_t)(detectDist >> 8);
  out[17] = 0x55;                // tail marker
  out[18] = 0x00;                // check byte
  out[19] = 0xF8; out[20] = 0xF7; out[21] = 0xF6; out[22] = 0xF5;
}

bool feedBuffer(FrameParser& parser, const uint8_t* data, size_t len, Reading* out) {
  bool got = false;
  for (size_t i = 0; i < len; i++) {
    if (parser.feed(data[i], out)) {
      got = true;
    }
  }
  return got;
}

}  // namespace

// ----------------------------------------------------------------------------
// FrameParser - valid normal frames
// ----------------------------------------------------------------------------
void test_parse_no_target(void) {
  uint8_t frame[23];
  buildNormalFrame(frame, 0x00, 0, 0, 0, 0, 0);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT8(0x00, r.targetState);
  TEST_ASSERT_FALSE(r.presence());
  TEST_ASSERT_FALSE(r.moving());
  TEST_ASSERT_FALSE(r.stationary());
  TEST_ASSERT_EQUAL_UINT16(0, r.movingDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(0, r.movingEnergy);
  TEST_ASSERT_EQUAL_UINT16(0, r.stillDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(0, r.stillEnergy);
  TEST_ASSERT_EQUAL_UINT16(0, r.detectionDistanceCm);
}

void test_parse_moving_only(void) {
  uint8_t frame[23];
  buildNormalFrame(frame, 0x01, 310, 72, 0, 10, 310);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT8(0x01, r.targetState);
  TEST_ASSERT_TRUE(r.presence());
  TEST_ASSERT_TRUE(r.moving());
  TEST_ASSERT_FALSE(r.stationary());
  TEST_ASSERT_EQUAL_UINT16(310, r.movingDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(72, r.movingEnergy);
  TEST_ASSERT_EQUAL_UINT16(0, r.stillDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(10, r.stillEnergy);
  TEST_ASSERT_EQUAL_UINT16(310, r.detectionDistanceCm);
}

void test_parse_stationary_only(void) {
  uint8_t frame[23];
  buildNormalFrame(frame, 0x02, 0, 5, 185, 88, 185);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT8(0x02, r.targetState);
  TEST_ASSERT_TRUE(r.presence());
  TEST_ASSERT_FALSE(r.moving());
  TEST_ASSERT_TRUE(r.stationary());
  TEST_ASSERT_EQUAL_UINT16(185, r.stillDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(88, r.stillEnergy);
  TEST_ASSERT_EQUAL_UINT16(185, r.detectionDistanceCm);
}

void test_parse_moving_and_stationary_little_endian(void) {
  // Distances > 255 cm exercise both low and high bytes of uint16 LE.
  uint8_t frame[23];
  buildNormalFrame(frame, 0x03, 0x0258, 95, 0x0190, 64, 0x01F4);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT8(0x03, r.targetState);
  TEST_ASSERT_TRUE(r.presence());
  TEST_ASSERT_TRUE(r.moving());
  TEST_ASSERT_TRUE(r.stationary());
  TEST_ASSERT_EQUAL_UINT16(600, r.movingDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(95, r.movingEnergy);
  TEST_ASSERT_EQUAL_UINT16(400, r.stillDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(64, r.stillEnergy);
  TEST_ASSERT_EQUAL_UINT16(500, r.detectionDistanceCm);
}

// ----------------------------------------------------------------------------
// FrameParser - engineering mode frame (data type 0x01, 35-byte payload)
// ----------------------------------------------------------------------------
void test_parse_engineering_frame(void) {
  uint8_t frame[45];
  memset(frame, 0, sizeof(frame));
  frame[0] = 0xF4; frame[1] = 0xF3; frame[2] = 0xF2; frame[3] = 0xF1;
  frame[4] = 0x23; frame[5] = 0x00;  // payload length = 35
  frame[6] = 0x01;                   // engineering mode
  frame[7] = 0xAA;                   // head marker
  frame[8] = 0x03;                   // moving + stationary
  frame[9] = 0x78; frame[10] = 0x00; // moving dist = 120 cm
  frame[11] = 80;                    // moving energy
  frame[12] = 0x96; frame[13] = 0x00;// still dist = 150 cm
  frame[14] = 90;                    // still energy
  frame[15] = 0x78; frame[16] = 0x00;// detect dist = 120 cm
  frame[17] = 0x08;                  // max moving gate
  frame[18] = 0x08;                  // max still gate
  frame[39] = 0x55;                  // tail marker
  frame[40] = 0x00;                  // check byte
  frame[41] = 0xF8; frame[42] = 0xF7; frame[43] = 0xF6; frame[44] = 0xF5;

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT8(0x03, r.targetState);
  TEST_ASSERT_EQUAL_UINT16(120, r.movingDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(80, r.movingEnergy);
  TEST_ASSERT_EQUAL_UINT16(150, r.stillDistanceCm);
  TEST_ASSERT_EQUAL_UINT8(90, r.stillEnergy);
  TEST_ASSERT_EQUAL_UINT16(120, r.detectionDistanceCm);
}

// ----------------------------------------------------------------------------
// FrameParser - resync, garbage, overlapping headers, consecutive frames
// ----------------------------------------------------------------------------
void test_ignores_leading_garbage_and_command_ack(void) {
  // Command ACK frame (FD FC FB FA ... 04 03 02 01) followed by valid report.
  uint8_t ack[] = {0xFD, 0xFC, 0xFB, 0xFA, 0x04, 0x00, 0xFF, 0x01, 0x00, 0x00,
                   0x04, 0x03, 0x02, 0x01};
  uint8_t frame[23];
  buildNormalFrame(frame, 0x01, 140, 50, 0, 0, 140);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_FALSE(feedBuffer(parser, ack, sizeof(ack), &r));
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT16(140, r.movingDistanceCm);
}

void test_resyncs_on_repeated_header_start_byte(void) {
  uint8_t frame[23];
  buildNormalFrame(frame, 0x02, 0, 0, 220, 77, 220);

  FrameParser parser;
  Reading r;
  // Leading 0xF4 directly before real F4 F3 F2 F1 must not eat the real header.
  TEST_ASSERT_FALSE(parser.feed(0xF4, &r));
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT16(220, r.stillDistanceCm);

  // Partial F4 F3 followed immediately by F4 F3 F2 F1.
  TEST_ASSERT_FALSE(parser.feed(0xF4, &r));
  TEST_ASSERT_FALSE(parser.feed(0xF3, &r));
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT16(220, r.stillDistanceCm);

  // Full F4 F3 F2 F1 header truncated right before a real frame must still
  // parse the following frame without dropping it.
  uint8_t truncatedHeader[] = {0xF4, 0xF3, 0xF2, 0xF1};
  TEST_ASSERT_FALSE(feedBuffer(parser, truncatedHeader, sizeof(truncatedHeader), &r));
  TEST_ASSERT_TRUE(feedBuffer(parser, frame, sizeof(frame), &r));
  TEST_ASSERT_EQUAL_UINT16(220, r.stillDistanceCm);
}

void test_parses_back_to_back_frames(void) {
  uint8_t f1[23], f2[23];
  buildNormalFrame(f1, 0x01, 100, 40, 0, 0, 100);
  buildNormalFrame(f2, 0x02, 0, 0, 250, 90, 250);

  FrameParser parser;
  Reading r;
  TEST_ASSERT_TRUE(feedBuffer(parser, f1, sizeof(f1), &r));
  TEST_ASSERT_EQUAL_UINT8(0x01, r.targetState);
  TEST_ASSERT_EQUAL_UINT16(100, r.movingDistanceCm);

  TEST_ASSERT_TRUE(feedBuffer(parser, f2, sizeof(f2), &r));
  TEST_ASSERT_EQUAL_UINT8(0x02, r.targetState);
  TEST_ASSERT_EQUAL_UINT16(250, r.stillDistanceCm);
}

// ----------------------------------------------------------------------------
// FrameParser - malformed frames rejected cleanly and parser recovers
// ----------------------------------------------------------------------------
void test_rejects_bad_markers_and_footer(void) {
  uint8_t valid[23];
  buildNormalFrame(valid, 0x03, 90, 60, 110, 70, 90);

  // Bad head marker (0xAA -> 0xAB)
  {
    uint8_t bad[23];
    memcpy(bad, valid, sizeof(bad));
    bad[7] = 0xAB;
    FrameParser parser;
    Reading r;
    r.movingDistanceCm = 999;
    TEST_ASSERT_FALSE(feedBuffer(parser, bad, sizeof(bad), &r));
    TEST_ASSERT_EQUAL_UINT16(999, r.movingDistanceCm);
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
    TEST_ASSERT_EQUAL_UINT16(90, r.movingDistanceCm);
  }

  // Bad tail marker (0x55 -> 0x54)
  {
    uint8_t bad[23];
    memcpy(bad, valid, sizeof(bad));
    bad[17] = 0x54;
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, bad, sizeof(bad), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
  }

  // Bad check byte (0x00 -> 0x01)
  {
    uint8_t bad[23];
    memcpy(bad, valid, sizeof(bad));
    bad[18] = 0x01;
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, bad, sizeof(bad), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
  }

  // Bad footer byte (0xF5 -> 0x00)
  {
    uint8_t bad[23];
    memcpy(bad, valid, sizeof(bad));
    bad[22] = 0x00;
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, bad, sizeof(bad), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
  }

  // Bad footer that immediately starts the next frame with 0xF4
  {
    uint8_t truncated[20];
    memcpy(truncated, valid, 20);  // ends after first footer byte 0xF8
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, truncated, sizeof(truncated), &r));
    // Next byte is 0xF4 (start of `valid`), mismatching expected 0xF7
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
    TEST_ASSERT_EQUAL_UINT16(90, r.movingDistanceCm);
  }
}

void test_rejects_invalid_length_and_data_type(void) {
  uint8_t valid[23];
  buildNormalFrame(valid, 0x01, 75, 55, 0, 0, 75);

  // Length too short (5 bytes)
  {
    uint8_t shortLen[] = {0xF4, 0xF3, 0xF2, 0xF1, 0x05, 0x00};
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, shortLen, sizeof(shortLen), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
    TEST_ASSERT_EQUAL_UINT16(75, r.movingDistanceCm);
  }

  // Length too large (0x0100 = 256 bytes)
  {
    uint8_t hugeLen[] = {0xF4, 0xF3, 0xF2, 0xF1, 0x00, 0x01};
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, hugeLen, sizeof(hugeLen), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
    TEST_ASSERT_EQUAL_UINT16(75, r.movingDistanceCm);
  }

  // Unknown data type (0x03)
  {
    uint8_t badType[23];
    memcpy(badType, valid, sizeof(badType));
    badType[6] = 0x03;
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, badType, sizeof(badType), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
  }

  // Engineering data type (0x01) with normal 13-byte payload must be rejected
  {
    uint8_t shortEng[23];
    memcpy(shortEng, valid, sizeof(shortEng));
    shortEng[6] = 0x01;
    FrameParser parser;
    Reading r;
    TEST_ASSERT_FALSE(feedBuffer(parser, shortEng, sizeof(shortEng), &r));
    TEST_ASSERT_TRUE(feedBuffer(parser, valid, sizeof(valid), &r));
  }
}

void test_ignores_background_calibration_target_states(void) {
  uint8_t frame[23];
  FrameParser parser;
  Reading r;
  r.targetState = 0x02;

  // 0x04=calibrating, 0x05=success, 0x06=failed must not be treated as presence.
  for (uint8_t state = 0x04; state <= 0x06; state++) {
    buildNormalFrame(frame, state, 100, 50, 100, 50, 100);
    TEST_ASSERT_FALSE(feedBuffer(parser, frame, sizeof(frame), &r));
    TEST_ASSERT_EQUAL_UINT8(0x02, r.targetState);
  }
}

// ----------------------------------------------------------------------------
// PublishTracker - immediate binary changes, throttled numeric updates
// ----------------------------------------------------------------------------
void test_publish_first_reading_immediately(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  Reading r;
  TEST_ASSERT_FALSE(tracker.hasPublished());
  TEST_ASSERT_TRUE(tracker.shouldPublish(r, 0, cfg));
}

void test_publish_binary_state_change_bypasses_throttle(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  cfg.minIntervalMs = 1000;

  Reading empty;
  tracker.markPublished(empty, 5000);

  Reading moving;
  moving.targetState = 0x01;
  moving.movingDistanceCm = 120;
  // Only 50 ms later: must still publish immediately.
  TEST_ASSERT_TRUE(tracker.shouldPublish(moving, 5050, cfg));

  tracker.markPublished(moving, 5050);
  // Same state and same values: suppress even after minIntervalMs.
  TEST_ASSERT_FALSE(tracker.shouldPublish(moving, 7000, cfg));

  // Transition moving -> stationary: immediate.
  Reading still;
  still.targetState = 0x02;
  still.stillDistanceCm = 120;
  TEST_ASSERT_TRUE(tracker.shouldPublish(still, 5100, cfg));
}

void test_publish_distance_respects_interval_and_deadband(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  cfg.minIntervalMs = 1000;
  cfg.distanceDeadbandCm = 5;
  cfg.energyDeadband = 5;

  Reading base;
  base.targetState = 0x01;
  base.movingDistanceCm = 150;
  base.movingEnergy = 50;
  base.detectionDistanceCm = 150;
  tracker.markPublished(base, 10000);

  // Small jitter (3 cm < 5 cm deadband): suppressed even after interval.
  Reading jitter = base;
  jitter.movingDistanceCm = 153;
  jitter.detectionDistanceCm = 153;
  TEST_ASSERT_FALSE(tracker.shouldPublish(jitter, 12000, cfg));

  // Large change (10 cm >= 5 cm) before interval elapses: suppressed.
  Reading moved = base;
  moved.movingDistanceCm = 160;
  TEST_ASSERT_FALSE(tracker.shouldPublish(moved, 10999, cfg));

  // Same large change once minIntervalMs elapsed: published.
  TEST_ASSERT_TRUE(tracker.shouldPublish(moved, 11000, cfg));
}

void test_publish_energy_respects_interval_and_deadband(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  cfg.minIntervalMs = 1000;
  cfg.distanceDeadbandCm = 5;
  cfg.energyDeadband = 5;

  Reading base;
  base.targetState = 0x02;
  base.stillEnergy = 60;
  tracker.markPublished(base, 1000);

  Reading small = base;
  small.stillEnergy = 64;
  TEST_ASSERT_FALSE(tracker.shouldPublish(small, 3000, cfg));

  Reading large = base;
  large.stillEnergy = 65;
  TEST_ASSERT_FALSE(tracker.shouldPublish(large, 1500, cfg));
  TEST_ASSERT_TRUE(tracker.shouldPublish(large, 2000, cfg));
}

void test_publish_handles_millis_wraparound(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  cfg.minIntervalMs = 1000;
  cfg.distanceDeadbandCm = 5;

  Reading base;
  base.targetState = 0x01;
  base.movingDistanceCm = 100;
  tracker.markPublished(base, 0xFFFFFF00UL);

  Reading moved = base;
  moved.movingDistanceCm = 150;
  // 0xFFFFFF00 + 500 ms wraps past 2^32 - 1, still < 1000 ms.
  TEST_ASSERT_FALSE(tracker.shouldPublish(moved, 0x000000F4UL, cfg));
  // 0xFFFFFF00 + 1000 ms = 0x000002E8 -> interval reached.
  TEST_ASSERT_TRUE(tracker.shouldPublish(moved, 0x000002E8UL, cfg));
}

void test_publish_zero_deadband_suppresses_identical_values(void) {
  PublishTracker tracker;
  PublishConfig cfg;
  cfg.minIntervalMs = 500;
  cfg.distanceDeadbandCm = 0;
  cfg.energyDeadband = 0;

  Reading base;
  base.targetState = 0x01;
  base.movingDistanceCm = 100;
  tracker.markPublished(base, 1000);

  TEST_ASSERT_FALSE(tracker.shouldPublish(base, 2000, cfg));

  Reading changed = base;
  changed.movingDistanceCm = 101;
  TEST_ASSERT_TRUE(tracker.shouldPublish(changed, 2000, cfg));
}

// ----------------------------------------------------------------------------
// Test runner
// ----------------------------------------------------------------------------
int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_parse_no_target);
  RUN_TEST(test_parse_moving_only);
  RUN_TEST(test_parse_stationary_only);
  RUN_TEST(test_parse_moving_and_stationary_little_endian);
  RUN_TEST(test_parse_engineering_frame);
  RUN_TEST(test_ignores_leading_garbage_and_command_ack);
  RUN_TEST(test_resyncs_on_repeated_header_start_byte);
  RUN_TEST(test_parses_back_to_back_frames);
  RUN_TEST(test_rejects_bad_markers_and_footer);
  RUN_TEST(test_rejects_invalid_length_and_data_type);
  RUN_TEST(test_ignores_background_calibration_target_states);

  RUN_TEST(test_publish_first_reading_immediately);
  RUN_TEST(test_publish_binary_state_change_bypasses_throttle);
  RUN_TEST(test_publish_distance_respects_interval_and_deadband);
  RUN_TEST(test_publish_energy_respects_interval_and_deadband);
  RUN_TEST(test_publish_handles_millis_wraparound);
  RUN_TEST(test_publish_zero_deadband_suppresses_identical_values);

  return UNITY_END();
}
