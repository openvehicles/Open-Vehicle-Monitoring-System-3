/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — GPS values from the infotainment
;
;    (C) 2026  nickb24
;
; Permission is hereby granted, free of charge, to any person obtaining a copy
; of this software and associated documentation files (the "Software"), to deal
; in the Software without restriction, including without limitation the rights
; to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
; copies of the Software, and to permit persons to whom the Software is
; furnished to do so, subject to the following conditions:
;
; The above copyright notice and this permission notice shall be included in
; all copies or substantial portions of the Software.
;
; THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
; IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
; FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
; AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
; LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
; OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
; THE SOFTWARE.
*/


// GPS values on KCAN, each frame about every 200 ms while the car is awake. Pure functions, no OVMS dependencies.
// Bits are counted from bit 0 of byte 0, little-endian.
//  - 0x484 NavData_01: VDOP (0-9), HDOP (20-29), PDOP (40-49), 0.025 each, heading = GPS course (50-61, 0.1°),
//    62 = 1 once the values are real.
//  - 0x485 NavData_02: altitude above sea level (20-31, 2 m, -500 m), UTC time (32-63, Unix time).
//  - 0x486 NavPos_01: latitude (0-26) and longitude (27-54) in 1e-6°, 55 = south, 56 = west, satellites in use
//    (57-61), fix type (62-63).
// After a wake, all three carry placeholders until the infotainment sends the first values.

#ifndef __VWEGOLF_GPS_H__
#define __VWEGOLF_GPS_H__

#include <cmath>
#include <cstdint>

// Fix types. 1 = no fix: the coordinates still look valid, but can be old (e.g. from before the last sleep).
constexpr uint8_t VWEGOLF_GPS_FIX_PLACEHOLDER = 0;
constexpr uint8_t VWEGOLF_GPS_FIX_2D = 2;
constexpr uint8_t VWEGOLF_GPS_FIX_3D = 3;

struct VWeGolfGpsPrecision {
    bool valid = false;  // false: placeholders, the other fields are not set
    float hdop = 0;      // 0 = not usable: not set, or a DOP value has wrapped
    float heading = 0;   // degrees
};

struct VWeGolfGpsPosition {
    float latitude = 0;   // degrees, south negative
    float longitude = 0;  // degrees, west negative
    uint8_t satellites = 0;
    uint8_t fix = VWEGOLF_GPS_FIX_PLACEHOLDER;
    // Position of a current fix (2D or 3D, with satellites).
    bool HasFix() const {
        return fix >= VWEGOLF_GPS_FIX_2D && satellites > 0 && latitude >= -90 && latitude <= 90 &&
               longitude >= -180 && longitude <= 180;
    }
};

// The decoders take the 8 data bytes as CAN_frame_t::data.u64.
static inline uint32_t VWeGolfGpsBits(uint64_t d, unsigned start, unsigned len) {
    return (uint32_t)((d >> start) & ((1ULL << len) - 1));
}

// 0x484
static inline VWeGolfGpsPrecision VWeGolfGpsDecodePrecision(uint64_t d) {
    VWeGolfGpsPrecision p;
    p.valid = VWeGolfGpsBits(d, 62, 1) != 0;
    if (p.valid) {
        // DOP values wrap at 25.6 in the frame, so a very bad HDOP can look good. Then the three values no longer fit
        // together: PDOP^2 = HDOP^2 + VDOP^2. The tolerance covers the 0.025 steps and a receiver that rounds to 0.1.
        const float vdop = VWeGolfGpsBits(d, 0, 10) * 0.025F;
        const float pdop = VWeGolfGpsBits(d, 40, 10) * 0.025F;
        const float hdop = VWeGolfGpsBits(d, 20, 10) * 0.025F;
        if (std::fabs(std::sqrt(hdop * hdop + vdop * vdop) - pdop) <= 0.2F) p.hdop = hdop;
        p.heading = VWeGolfGpsBits(d, 50, 12) * 0.1F;
    }
    return p;
}

// 0x485
static inline int VWeGolfGpsDecodeAltitude(uint64_t d) { return (int)VWeGolfGpsBits(d, 20, 12) * 2 - 500; }
static inline uint32_t VWeGolfGpsDecodeUtc(uint64_t d) { return VWeGolfGpsBits(d, 32, 32); }

// 0x486
static inline VWeGolfGpsPosition VWeGolfGpsDecodePosition(uint64_t d) {
    VWeGolfGpsPosition p;
    p.latitude = (float)VWeGolfGpsBits(d, 0, 27) * 0.000001F;
    p.longitude = (float)VWeGolfGpsBits(d, 27, 28) * 0.000001F;
    if (VWeGolfGpsBits(d, 55, 1)) p.latitude = -p.latitude;
    if (VWeGolfGpsBits(d, 56, 1)) p.longitude = -p.longitude;
    p.fix = VWeGolfGpsBits(d, 62, 2);
    if (p.fix != VWEGOLF_GPS_FIX_PLACEHOLDER) p.satellites = VWeGolfGpsBits(d, 57, 5);
    return p;
}

// Latest values of the three frames, handed from the CAN RX task to Ticker1.
struct VWeGolfGpsData {
    VWeGolfGpsPrecision precision;
    int altitude = 0;
    uint32_t utc = 0;
    VWeGolfGpsPosition position;
    bool received = false;     // a 0x486 has arrived; cleared when they stop
    uint32_t received_ms = 0;  // when the last one arrived
};

// Tells whether the car's GPS time (UTC, seconds) advances. If it stands still, the frames repeat an old position.
class VWeGolfGpsClock {
   public:
    enum class State {
        None,     // the car sends no valid time
        Stalled,  // valid, but it has not advanced since the start or for more than max_ms
        Running,
    };
    VWeGolfGpsClock(uint32_t min_utc, uint32_t max_ms) : m_min_utc(min_utc), m_max_ms(max_ms) {}

    void Reset() {
        m_utc = 0;
        m_advanced = false;
    }

    State Update(uint32_t utc, uint32_t now_ms) {
        if (utc != m_utc) {
            // The first time after a start proves nothing: it has to advance from one valid value to the next.
            if (m_utc >= m_min_utc && utc > m_utc) {
                m_advanced = true;
                m_advanced_ms = now_ms;
            }
            m_utc = utc;
        }
        if (m_utc < m_min_utc) return State::None;
        return m_advanced && now_ms - m_advanced_ms <= m_max_ms ? State::Running : State::Stalled;
    }

   private:
    const uint32_t m_min_utc;  // earlier times are not valid
    const uint32_t m_max_ms;
    uint32_t m_utc = 0;
    bool m_advanced = false;
    uint32_t m_advanced_ms = 0;
};

// Signal quality in % for v.p.gpssq, the same formula as for the modem GPS (ovms_cellular, gsmnmea.cpp).
static inline int VWeGolfGpsQuality(int satellites, float hdop) {
    if (hdop <= 0) return 0;
    float sq = (satellites - 1) / (hdop < 0.1F ? 0.1F : hdop) * 10;
    return sq > 100 ? 100 : (int)sq;
}

#endif  // __VWEGOLF_GPS_H__
