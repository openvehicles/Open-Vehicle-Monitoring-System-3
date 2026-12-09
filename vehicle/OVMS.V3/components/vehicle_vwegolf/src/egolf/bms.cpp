/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — battery management (BMS J840) diagnostic values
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

#include "egolf/bms.h"

#include <cmath>

static inline uint16_t U16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

static inline float Round1(float v) { return roundf(v * 10.0f) / 10.0f; }

bool VWeGolfBmsParseHealth(const uint8_t* data, size_t len, VWeGolfBmsHealth& out) {
    out = VWeGolfBmsHealth{};
    const size_t health_len = 4 + VWEGOLF_BMS_CELL_GROUPS;
    if (data == nullptr || len < health_len || U16(data + 2) != VWEGOLF_BMS_CELL_GROUPS) return false;

    out.capacity_ah = U16(data) / 100.0f;
    for (int i = 0; i < VWEGOLF_BMS_CELL_GROUPS; i++) {
        out.cell_ah[i] = Round1(data[4 + i] * 0.6f);
        if (out.weakest == 0 || out.cell_ah[i] < out.cell_ah[out.weakest - 1]) out.weakest = i + 1;
        if (out.strongest == 0 || out.cell_ah[i] > out.cell_ah[out.strongest - 1]) out.strongest = i + 1;
    }

    // The second DID follows with its id; a control unit leaves out DIDs it does not support.
    const uint8_t* p = data + health_len;
    if (len >= health_len + 4 && U16(p) == VWEGOLF_BMS_DID_SOH_PRECISE) {
        out.has_precise = true;
        out.precise_raw = U16(p + 2);
        out.precise_valid = VWeGolfBmsPreciseSoh(out.precise_raw, out.precise_soh);
    }
    return true;
}

bool VWeGolfBmsPlausible(const VWeGolfBmsHealth& h) {
    if (h.capacity_ah <= 0 || h.capacity_ah > VWEGOLF_BMS_MAX_AH) return false;
    for (int i = 0; i < VWEGOLF_BMS_CELL_GROUPS; i++)
        if (h.cell_ah[i] <= 0 || h.cell_ah[i] > VWEGOLF_BMS_MAX_AH) return false;
    return true;
}

bool VWeGolfBmsPreciseSoh(uint16_t raw, float& soh) {
    if (raw < 14162 || raw > 14949) return false;
    soh = Round1((raw - 14162) * 0.127f);
    return true;
}

float VWeGolfBmsSoh(float capacity_ah, float nominal_ah) {
    if (nominal_ah <= 0) return 0;
    return Round1(capacity_ah / nominal_ah * 100.0f);
}
