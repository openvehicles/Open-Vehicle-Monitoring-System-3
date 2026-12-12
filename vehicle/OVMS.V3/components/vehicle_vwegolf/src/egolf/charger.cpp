/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — AC charging diagnostic values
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

#include "egolf/charger.h"

#include <cmath>

#include "egolf/bms.h"  // VWEGOLF_BMS_DID_MODE

static inline uint16_t U16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

// Plausible mains values. Voltages outside are a phase that is not connected (0 V) or has no value (510 / 511).
static const float kMinAcVolts = 80.0f, kMaxAcVolts = 300.0f;
// Plausible pack values.
static const float kMinPackVolts = 200.0f, kMaxPackVolts = 450.0f, kMaxPackAmps = 500.0f;

// Value bytes of `did` in a reply that starts with the value of `first`, or nullptr. `sizes` lists the DIDs of the
// request with their lengths, ended by {0, 0}; the walk stops at a DID that is not in it (its length is unknown).
struct DidSize { uint16_t did; uint8_t len; };
static const uint8_t* FindDid(const uint8_t* data, size_t len, uint16_t first, uint16_t did, const DidSize* sizes) {
    if (data == nullptr) return nullptr;
    size_t pos = 0;
    uint16_t current = first;
    while (true) {
        const DidSize* s = sizes;
        while (s->did != 0 && s->did != current) s++;
        if (s->did == 0 || pos + s->len > len) return nullptr;
        if (current == did) return data + pos;
        pos += s->len;
        if (pos + 2 > len) return nullptr;
        current = U16(data + pos);
        pos += 2;
    }
}

bool VWeGolfParseCharger(const uint8_t* data, size_t len, VWeGolfChargerReading& out) {
    static const DidSize sizes[] = {{VWEGOLF_CHARGER_DID_AC_CURRENT, 3},
                                    {VWEGOLF_CHARGER_DID_AC_VOLTAGE, 6},
                                    {VWEGOLF_CHARGER_DID_COOLANT, 1},
                                    {0, 0}};
    out = VWeGolfChargerReading{};
    const uint16_t first = VWEGOLF_CHARGER_DID_AC_CURRENT;
    const uint8_t* amps = FindDid(data, len, first, VWEGOLF_CHARGER_DID_AC_CURRENT, sizes);
    const uint8_t* volts = FindDid(data, len, first, VWEGOLF_CHARGER_DID_AC_VOLTAGE, sizes);
    const uint8_t* coolant = FindDid(data, len, first, VWEGOLF_CHARGER_DID_COOLANT, sizes);
    if (coolant != nullptr && *coolant < 0xA0) {  // up to 119 °C; 0xFE / 0xFF = no value
        out.has_coolant = true;
        out.coolant = (float)*coolant - 40.0f;
    }
    if (amps == nullptr || volts == nullptr) return false;

    float u[2], i[2];
    for (int n = 0; n < 2; n++) {
        const float v = U16(volts + 2 * n);
        u[n] = (v >= kMinAcVolts && v <= kMaxAcVolts) ? v : 0;
        i[n] = amps[n] >= 0xFE ? 0 : amps[n] / 10.0f;
    }
    if (amps[0] >= 0xFE && amps[1] >= 0xFE) return true;  // no current reading at all
    if (u[0] == 0 && u[1] == 0) return true;              // no mains voltage: nothing to calculate with

    out.ac_valid = true;
    out.u1 = u[0];
    out.u2 = u[1];
    out.i1 = i[0];
    out.i2 = i[1];
    out.voltage = (u[0] > 0 && u[1] > 0) ? (u[0] + u[1]) / 2 : u[0] + u[1];
    out.current = i[0] + i[1];
    out.power_kw = ((u[0] > 0 ? u[0] : u[1]) * i[0] + (u[1] > 0 ? u[1] : u[0]) * i[1]) / 1000.0f;
    return true;
}

bool VWeGolfParseChgMgr(const uint8_t* data, size_t len, VWeGolfChgMgrReading& out) {
    static const DidSize sizes[] = {{VWEGOLF_CHGMGR_DID_MODE, 2}, {VWEGOLF_CHGMGR_DID_SOCKET, 6}, {0, 0}};
    out = VWeGolfChgMgrReading{};
    const uint8_t* mode = FindDid(data, len, VWEGOLF_CHGMGR_DID_MODE, VWEGOLF_CHGMGR_DID_MODE, sizes);
    if (mode == nullptr) return false;
    out.mode = mode[0];
    const uint8_t* socket = FindDid(data, len, VWEGOLF_CHGMGR_DID_MODE, VWEGOLF_CHGMGR_DID_SOCKET, sizes);
    if (socket != nullptr) {
        out.temp_ac = U16(socket + 2) / 10.0f - 55.0f;
        out.temp_dc = U16(socket + 4) / 10.0f - 55.0f;
        out.has_temp_ac = out.temp_ac < 150.0f;  // FF FE / FF FF = no value
        out.has_temp_dc = out.temp_dc < 150.0f;
    }
    return true;
}

bool VWeGolfParsePack(const uint8_t* data, size_t len, VWeGolfPackReading& out) {
    static const DidSize sizes[] = {{VWEGOLF_BMS_DID_VOLTAGE, 2},
                                    {VWEGOLF_BMS_DID_CURRENT, 2},
                                    {VWEGOLF_BMS_DID_MODE, 1},
                                    {0, 0}};
    out = VWeGolfPackReading{};
    const uint16_t first = VWEGOLF_BMS_DID_VOLTAGE;
    const uint8_t* mode = FindDid(data, len, first, VWEGOLF_BMS_DID_MODE, sizes);
    if (mode != nullptr) {
        out.has_mode = true;
        out.mode = *mode;
    }
    const uint8_t* volts = FindDid(data, len, first, VWEGOLF_BMS_DID_VOLTAGE, sizes);
    const uint8_t* amps = FindDid(data, len, first, VWEGOLF_BMS_DID_CURRENT, sizes);
    if (volts == nullptr || amps == nullptr) return false;
    out.voltage = U16(volts) / 4.0f;
    out.current = ((int)U16(amps) - 2044) / 4.0f;
    out.power_kw = out.voltage * out.current / 1000.0f;
    out.valid = out.voltage >= kMinPackVolts && out.voltage <= kMaxPackVolts && fabsf(out.current) <= kMaxPackAmps;
    return true;
}

bool VWeGolfChargeEfficiency(float pack_kw, float mains_kw, float& percent) {
    if (mains_kw < 0.5f || pack_kw < 0) return false;
    const float p = roundf(pack_kw / mains_kw * 1000.0f) / 10.0f;
    if (p > 100.0f) return false;
    percent = p;
    return true;
}
