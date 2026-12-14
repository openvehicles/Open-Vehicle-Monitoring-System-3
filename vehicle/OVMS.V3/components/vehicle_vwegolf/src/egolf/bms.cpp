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
#include <cstdio>

static inline uint16_t U16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

static inline uint32_t U32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline float Round1(float v) { return roundf(v * 10.0f) / 10.0f; }

// Highest plausible lifetime values, far above what a car reaches (200 MWh are about 1 million km). The fill patterns
// 0x7FFFFFFF and 0x80000000 are above them too.
static const float kMaxKwh = 200000.0f, kMaxAh = 600000.0f, kMaxHours = 200000.0f;
// Highest odometer value on the CAN bus; the raw values above it mean "no value".
static const float kMaxOdometerKm = 1045873.0f;

// Value lengths of the DIDs that follow 74CB; 0 = unknown DID.
static size_t DidLength(uint16_t did) {
    switch (did) {
        case VWEGOLF_BMS_DID_SOH_PRECISE: return 2;
        case VWEGOLF_BMS_DID_MODE: return 1;
        case VWEGOLF_BMS_DID_ENERGY: return 16;
        case VWEGOLF_BMS_DID_CONTACTORS: return 13;
        case VWEGOLF_BMS_DID_SHARES: return 33;
        case VWEGOLF_BMS_DID_HOURS: return 29;
        default: return 0;
    }
}

// One counter of 1E32: steps counted upwards from 0 (raw values FF FF FF FE / FF are fill patterns).
static float Counter(int64_t steps, double steps_per_unit, float max) {
    if (steps <= 2) return -1;
    const float value = (float)(steps / steps_per_unit);
    return value <= max ? value : -1;
}

static void ParseContactors(const uint8_t* v, VWeGolfBmsHealth& out) {
    const uint16_t hv = U16(v + 1), ccs = U16(v + 7);
    if (hv < 0xFFFE) out.contactor_hv = hv;
    if (ccs < 0xFFFE) out.contactor_ccs = ccs;
}

static void ParseShares(const uint8_t* v, VWeGolfBmsHealth& out) {
    const uint32_t regen = U32(v + 5), ac = U32(v + 21);
    uint32_t ccs = U32(v + 29);
    if (regen >= 0xFFFFFFFE || ac >= 0xFFFFFFFE) return;  // without one of these the other shares would be wrong
    // No CCS value (a car without the socket may have none): no energy from there.
    const bool has_ccs = ccs < 0xFFFFFFFE;
    if (!has_ccs) ccs = 0;
    const double sum = (double)regen + ac + ccs;
    if (sum <= 0) return;
    out.share_regen = Round1((float)(regen / sum * 100));
    out.share_ac = Round1((float)(ac / sum * 100));
    if (has_ccs) out.share_ccs = Round1((float)(ccs / sum * 100));
}

static void ParseHours(const uint8_t* v, VWeGolfBmsHealth& out) {
    const float ac = U32(v + 13) / 360.0f, dc = U32(v + 17) / 360.0f;
    if (ac <= kMaxHours) out.hours_ac = Round1(ac);
    if (dc <= kMaxHours) out.hours_dc = Round1(dc);
}

bool VWeGolfBmsParseEnergy(const uint8_t* data, size_t len, VWeGolfBmsEnergy& out) {
    out = VWeGolfBmsEnergy{};
    if (data == nullptr || len < 16) return false;
    out.ah_in = Counter((int32_t)U32(data), VWEGOLF_BMS_STEPS_PER_AH, kMaxAh);
    out.ah_out = Counter(-(int64_t)(int32_t)U32(data + 4), VWEGOLF_BMS_STEPS_PER_AH, kMaxAh);
    out.kwh_in = Counter((int32_t)U32(data + 8), VWEGOLF_BMS_STEPS_PER_KWH, kMaxKwh);
    out.kwh_out = Counter(-(int64_t)(int32_t)U32(data + 12), VWEGOLF_BMS_STEPS_PER_KWH, kMaxKwh);
    out.kwh_in_steps = U32(data + 8);
    return true;
}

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

    // The other DIDs follow, each with its id; a control unit leaves out DIDs it does not support. Stops at the
    // first unknown id (its length is unknown).
    size_t pos = health_len;
    while (pos + 2 <= len) {
        const uint16_t did = U16(data + pos);
        const size_t size = DidLength(did);
        const uint8_t* value = data + pos + 2;
        pos += 2 + size;
        if (size == 0 || pos > len) break;
        switch (did) {
            case VWEGOLF_BMS_DID_SOH_PRECISE:
                out.has_precise = true;
                out.precise_raw = U16(value);
                out.precise_valid = VWeGolfBmsPreciseSoh(out.precise_raw, out.precise_soh);
                break;
            case VWEGOLF_BMS_DID_MODE:
                out.has_mode = true;
                out.mode = value[0];
                break;
            case VWEGOLF_BMS_DID_ENERGY: VWeGolfBmsParseEnergy(value, size, out.energy); break;
            case VWEGOLF_BMS_DID_CONTACTORS: ParseContactors(value, out); break;
            case VWEGOLF_BMS_DID_SHARES: ParseShares(value, out); break;
            case VWEGOLF_BMS_DID_HOURS: ParseHours(value, out); break;
        }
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

float VWeGolfBmsCycles(float kwh_out, float nominal_kwh) {
    if (nominal_kwh <= 0) return 0;
    return Round1(kwh_out / nominal_kwh);
}

// A batch: values first .. first + count - 1 (0-based) of the cells or the modules.
struct Batch {
    bool cells;
    int first, count;
};
static Batch BatchOf(int batch) {
    const bool cells = batch < VWEGOLF_BMS_CELL_BATCHES;
    const int first = (cells ? batch : batch - VWEGOLF_BMS_CELL_BATCHES) * VWEGOLF_BMS_BATCH_SIZE;
    const int left = (cells ? VWEGOLF_BMS_CELL_GROUPS : VWEGOLF_BMS_MODULES) - first;
    return {cells, first, left < VWEGOLF_BMS_BATCH_SIZE ? left : VWEGOLF_BMS_BATCH_SIZE};
}

static uint16_t ValueDid(const Batch& b, int i) {
    i += b.first;
    if (b.cells) return 0x1E40 + i;
    return i < 16 ? 0x1EAE + i : 0x7425 + i - 16;
}

uint16_t VWeGolfBmsBatchRequest(int batch, std::string& more) {
    const Batch b = BatchOf(batch);
    more.clear();
    for (int i = 1; i < b.count; i++) {
        const uint16_t did = ValueDid(b, i);
        more.push_back((char)(did >> 8));
        more.push_back((char)(did & 0xFF));
    }
    return ValueDid(b, 0);
}

bool VWeGolfBmsParseBatch(int batch, const uint8_t* data, size_t len, VWeGolfBmsCells& out) {
    const Batch b = BatchOf(batch);
    const size_t size = b.cells ? 2 : 1;
    size_t pos = 0;
    for (int i = 0; i < b.count; i++) {
        if (i > 0) {
            if (pos + 2 > len || U16(data + pos) != ValueDid(b, i)) return false;
            pos += 2;
        }
        if (data == nullptr || pos + size > len) return false;
        if (b.cells) {
            const float v = (U16(data + pos) + 1000) / 1000.0f;
            if (v < VWEGOLF_BMS_MIN_CELL_V || v > VWEGOLF_BMS_MAX_CELL_V) return false;
            out.volt[b.first + i] = v;
        } else {
            const float t = data[pos] / 2.0f - 40.0f;
            if (data[pos] >= 0xFE || t < VWEGOLF_BMS_MIN_MODULE_C || t > VWEGOLF_BMS_MAX_MODULE_C) return false;
            out.temp[b.first + i] = t;
        }
        pos += size;
    }
    return true;
}

std::string VWeGolfBmsBatchName(int batch) {
    const Batch b = BatchOf(batch);
    char name[24];
    snprintf(name, sizeof(name), "%s %d-%d", b.cells ? "cells" : "modules", b.first + 1, b.first + b.count);
    return name;
}

VWeGolfBmsExtremes VWeGolfBmsFindExtremes(const float* values, int n) {
    VWeGolfBmsExtremes e;
    for (int i = 0; i < n; i++) {
        if (i == 0 || values[i] > values[e.max_num - 1]) e.max_num = i + 1;
        if (i == 0 || values[i] < values[e.min_num - 1]) e.min_num = i + 1;
    }
    e.max = values[e.max_num - 1];
    e.min = values[e.min_num - 1];
    return e;
}

bool VWeGolfBmsParseHistory(const uint8_t* data, size_t len, VWeGolfBmsHistory& out, std::string& why) {
    out = VWeGolfBmsHistory{};
    char text[64] = "";
    const bool header = data != nullptr && len >= 4;
    const int modules = header ? data[0] : 0, size = header ? data[1] : 0, total = header ? U16(data + 2) : 0;
    if (!header)
        snprintf(text, sizeof(text), "too short (%u bytes)", (unsigned)len);
    else if (modules != VWEGOLF_BMS_MODULES)
        snprintf(text, sizeof(text), "%d modules, %d expected", modules, VWEGOLF_BMS_MODULES);
    else if (total != modules * size)
        snprintf(text, sizeof(text), "total %d, %d x %d expected", total, modules, size);
    else if (len < 4 + (size_t)total)
        snprintf(text, sizeof(text), "cut off (%u of %u bytes)", (unsigned)len, (unsigned)(4 + total));
    if (text[0] != '\0') {
        why = text;
        return false;
    }

    out.size = size;
    for (int m = 0; m < modules; m++) {
        const uint8_t* block = data + 4 + m * size;
        out.cap[m].reserve(size);
        for (int s = 0; s < size && block[s] != 0xFF; s++) out.cap[m].push_back(Round1(block[s] * 0.6f));
        if ((int)out.cap[m].size() > out.steps) out.steps = (int)out.cap[m].size();
    }
    out.min.reserve(out.steps);
    out.max.reserve(out.steps);
    for (int s = 0; s < out.steps; s++) {
        int lo = 0, hi = 0;  // module numbers (1-based), among the modules that have this step
        for (int m = 0; m < modules; m++) {
            if (s >= (int)out.cap[m].size()) continue;
            if (lo == 0 || out.cap[m][s] < out.cap[lo - 1][s]) lo = m + 1;
            if (hi == 0 || out.cap[m][s] > out.cap[hi - 1][s]) hi = m + 1;
        }
        out.min.push_back(out.cap[lo - 1][s]);
        out.max.push_back(out.cap[hi - 1][s]);
        if (out.first < 0 && out.min[s] != out.max[s]) out.first = s;
        out.last.max = out.max[s];
        out.last.min = out.min[s];
        out.last.max_num = hi;
        out.last.min_num = lo;
    }
    return true;
}

bool VWeGolfBmsConsumption(float kwh_out, float share_regen, float odometer_km, float& kwh_per_100km) {
    if (kwh_out < 0 || share_regen < 0 || odometer_km <= 0 || odometer_km > kMaxOdometerKm) return false;
    kwh_per_100km = Round1(kwh_out * (100.0f - share_regen) / odometer_km);
    return true;
}
