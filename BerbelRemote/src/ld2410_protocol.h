/**
 * HLK-LD2410 24 GHz mmWave radar - pure protocol parser and MQTT publish policy.
 *
 * Dependency-free C++11 so it can be unit-tested on the host with PlatformIO's
 * `native` environment, matching berbel_protocol.h.
 *
 * Wire format (256000 baud, 8N1, default periodic reporting):
 *   Header:      F4 F3 F2 F1                      (4 bytes)
 *   Length:      uint16 LE intra-frame data size  (2 bytes; 0x000D normal, 0x0023 engineering)
 *   Data type:   0x02 normal, 0x01 engineering    (1 byte)
 *   Head marker: 0xAA                             (1 byte)
 *   Target:      0x00 none, 0x01 moving,
 *                0x02 stationary, 0x03 both       (1 byte; >=0x04 calibration)
 *   Moving dist: uint16 LE, cm                    (2 bytes)
 *   Moving eng:  uint8, 0..100                    (1 byte)
 *   Still dist:  uint16 LE, cm                    (2 bytes)
 *   Still eng:   uint8, 0..100                    (1 byte)
 *   Detect dist: uint16 LE, cm                    (2 bytes)
 *   [Engineering mode adds 22 bytes of gate energies, light sensor, OUT pin]
 *   Tail marker: 0x55                             (1 byte)
 *   Check byte:  0x00                             (1 byte)
 *   Footer:      F8 F7 F6 F5                      (4 bytes)
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace ld2410 {

static const uint8_t FRAME_HEADER[4] = {0xF4, 0xF3, 0xF2, 0xF1};
static const uint8_t FRAME_FOOTER[4] = {0xF8, 0xF7, 0xF6, 0xF5};

static const uint8_t DATA_TYPE_ENGINEERING = 0x01;
static const uint8_t DATA_TYPE_NORMAL = 0x02;
static const uint8_t DATA_HEAD = 0xAA;
static const uint8_t DATA_TAIL = 0x55;
static const uint8_t DATA_CHECK = 0x00;

static const uint8_t TARGET_STATE_MAX = 0x03;

static const size_t MIN_PAYLOAD_LEN = 13;
// Engineering frames carry 20 extra bytes (max gates + 9 moving + 9 still) on
// older v1.x firmware (33 bytes total), or 22 extra bytes with light/OUT (35).
static const size_t ENGINEERING_PAYLOAD_MIN = 33;
static const size_t MAX_PAYLOAD_LEN = 48;

struct Reading {
  uint8_t targetState = 0;
  uint16_t movingDistanceCm = 0;
  uint8_t movingEnergy = 0;
  uint16_t stillDistanceCm = 0;
  uint8_t stillEnergy = 0;
  uint16_t detectionDistanceCm = 0;

  bool presence() const { return targetState != 0; }
  bool moving() const { return (targetState & 0x01) != 0; }
  bool stationary() const { return (targetState & 0x02) != 0; }
};

// Streaming byte-by-byte parser for HLK-LD2410 periodic reporting frames.
// Non-blocking: feed one UART byte at a time from loop().
class FrameParser {
public:
  void reset() {
    m_state = WAIT_HEADER;
    m_pos = 0;
    m_payloadLen = 0;
  }

  // Feed one received byte. Returns true and populates `out` when a valid
  // reporting frame completes; leaves `out` untouched otherwise.
  bool feed(uint8_t b, Reading* out) {
    switch (m_state) {
      case WAIT_HEADER:
        if (b == FRAME_HEADER[m_pos]) {
          m_pos++;
          if (m_pos == sizeof(FRAME_HEADER)) {
            m_state = READ_LEN_LO;
            m_pos = 0;
          }
        } else {
          // All four header bytes are distinct, so only 0xF4 can start a new match.
          m_pos = (b == FRAME_HEADER[0]) ? 1 : 0;
        }
        return false;

      case READ_LEN_LO:
        m_payloadLen = b;
        m_state = READ_LEN_HI;
        return false;

      case READ_LEN_HI: {
        uint8_t lenLo = (uint8_t)m_payloadLen;
        m_payloadLen |= (uint16_t)b << 8;
        if (m_payloadLen < MIN_PAYLOAD_LEN || m_payloadLen > MAX_PAYLOAD_LEN) {
          if (lenLo == FRAME_HEADER[0] && b == FRAME_HEADER[1]) {
            m_state = WAIT_HEADER;
            m_pos = 2;
            m_payloadLen = 0;
          } else {
            resyncFromByte(b);
          }
        } else {
          m_state = READ_PAYLOAD;
          m_pos = 0;
        }
        return false;
      }

      case READ_PAYLOAD:
        m_payload[m_pos++] = b;
        if (m_pos == m_payloadLen) {
          m_state = READ_FOOTER;
          m_pos = 0;
        }
        return false;

      case READ_FOOTER:
        if (b != FRAME_FOOTER[m_pos]) {
          resyncFromByte(b);
          return false;
        }
        m_pos++;
        if (m_pos < sizeof(FRAME_FOOTER)) return false;

        bool decoded = decodePayload(out);
        reset();
        return decoded;
    }
    reset();
    return false;
  }

private:
  enum State : uint8_t {
    WAIT_HEADER,
    READ_LEN_LO,
    READ_LEN_HI,
    READ_PAYLOAD,
    READ_FOOTER,
  };

  State m_state = WAIT_HEADER;
  size_t m_pos = 0;
  uint16_t m_payloadLen = 0;
  uint8_t m_payload[MAX_PAYLOAD_LEN] = {0};

  void resyncFromByte(uint8_t b) {
    m_state = WAIT_HEADER;
    m_pos = (b == FRAME_HEADER[0]) ? 1 : 0;
    m_payloadLen = 0;
  }

  static uint16_t readU16LE(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
  }

  bool decodePayload(Reading* out) const {
    const uint8_t dataType = m_payload[0];
    const bool validType =
      (dataType == DATA_TYPE_NORMAL && m_payloadLen == MIN_PAYLOAD_LEN) ||
      (dataType == DATA_TYPE_ENGINEERING && m_payloadLen >= ENGINEERING_PAYLOAD_MIN);
    if (!validType) return false;

    if (m_payload[1] != DATA_HEAD) return false;
    if (m_payload[m_payloadLen - 2] != DATA_TAIL) return false;
    if (m_payload[m_payloadLen - 1] != DATA_CHECK) return false;

    const uint8_t targetState = m_payload[2];
    if (targetState > TARGET_STATE_MAX) return false;

    if (out) {
      Reading r;
      r.targetState = targetState;
      r.movingDistanceCm = readU16LE(&m_payload[3]);
      r.movingEnergy = m_payload[5];
      r.stillDistanceCm = readU16LE(&m_payload[6]);
      r.stillEnergy = m_payload[8];
      r.detectionDistanceCm = readU16LE(&m_payload[9]);
      *out = r;
    }
    return true;
  }
};

// Decides when a new radar reading should be published to MQTT:
//   - Binary state changes (presence, moving, stationary) publish immediately.
//   - Numeric-only changes (distances, energies) wait at least `minIntervalMs`
//     and must exceed their deadband to avoid flooding the broker at 10 Hz.
struct PublishConfig {
  uint32_t minIntervalMs;
  uint16_t distanceDeadbandCm;
  uint8_t energyDeadband;

  explicit PublishConfig(uint32_t minInterval = 1000,
                         uint16_t distanceDeadband = 5,
                         uint8_t energyDeadbandVal = 5)
    : minIntervalMs(minInterval),
      distanceDeadbandCm(distanceDeadband),
      energyDeadband(energyDeadbandVal) {}
};

class PublishTracker {
public:
  void reset() {
    m_hasPublished = false;
    m_lastPublishMs = 0;
  }

  bool hasPublished() const { return m_hasPublished; }

  bool shouldPublish(const Reading& next, uint32_t nowMs,
                     const PublishConfig& cfg) const {
    if (!m_hasPublished) return true;
    if (next.targetState != m_lastPublished.targetState) return true;
    if ((uint32_t)(nowMs - m_lastPublishMs) < cfg.minIntervalMs) return false;

    return changedBy(next.movingDistanceCm, m_lastPublished.movingDistanceCm,
                     cfg.distanceDeadbandCm) ||
           changedBy(next.stillDistanceCm, m_lastPublished.stillDistanceCm,
                     cfg.distanceDeadbandCm) ||
           changedBy(next.detectionDistanceCm, m_lastPublished.detectionDistanceCm,
                     cfg.distanceDeadbandCm) ||
           changedBy(next.movingEnergy, m_lastPublished.movingEnergy,
                     cfg.energyDeadband) ||
           changedBy(next.stillEnergy, m_lastPublished.stillEnergy,
                     cfg.energyDeadband);
  }

  void markPublished(const Reading& published, uint32_t nowMs) {
    m_hasPublished = true;
    m_lastPublished = published;
    m_lastPublishMs = nowMs;
  }

private:
  bool m_hasPublished = false;
  Reading m_lastPublished;
  uint32_t m_lastPublishMs = 0;

  static bool changedBy(uint16_t a, uint16_t b, uint16_t deadband) {
    uint16_t diff = (a > b) ? (uint16_t)(a - b) : (uint16_t)(b - a);
    return diff > 0 && diff >= deadband;
  }
};

}  // namespace ld2410
