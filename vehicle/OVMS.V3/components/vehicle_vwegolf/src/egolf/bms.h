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

// Battery health values and lifetime counters from the battery management system (UDS ReadDataByIdentifier), one
// request `22 74CB 51E0 7448 1E32 74CE 74CF 74D0 74BE`. Pure functions, no OVMS dependencies.
//  - 74CB: pack capacity (U16, 0.01 Ah), cell-group count (U16, 88), then one byte per cell group (x 0.6 Ah).
//    State of health estimate = capacity / nominal capacity (75 or 111 Ah, from the battery variant).
//  - 51E0: precise state of health, only after the measurement procedure (discharge below 10 %, rest, charge in
//    one go to 90 % or more, rest). Raw 14162..14949 = 0..100 % in 0.127 % steps; anything else (0xFFFE seen)
//    = no value.
//  - 7448: BMS mode (1 byte), so a read outside the regular poll list also has it.
//  - 1E32: charge and energy into / out of the battery since new (4 x S32: Ah in, Ah out, kWh in, kWh out; "out" is
//    negative). "In" is charging and recuperation. The BMS counts continuously, one energy step is about 0.1 Wh.
//  - 74CE: switching counts of the HV and the CCS contactors (U16 each).
//  - 74CF: energy into the battery from recuperation, AC and CCS charging (U32 each). The unit is not documented:
//    only the shares are used.
//  - 74D0: charging time AC and DC (U32 each, 10 s steps). Its standing-time counters are wrong on the e-Golf.
//  - 74BE: time the car stood parked, split into 6 charge-level bands x 8 temperature
//    bands: 6, 8, 48, then 48 x U32 seconds; counter i = charge-level band i % 6 (0 lowest) and temperature band i / 6
//    (0 coldest). The band limits are not documented: "full" = the highest charge-level band (VW's "idle time fully
//    charged"), "empty" = the lowest; "cold" = temperature bands 0-2 and "hot" = 5-7 are the e-Up's assumption
//    (below 0 / above 30 °C).
// Cell voltages and module temperatures:
//  - 1E40-1E97: one cell group each (U16, mV above 1 V); 1EAE-1EBD and 7425-742F: one module temperature each (U8,
//    0.5 °C steps from -40 °C). Read 8 per request. Which cell group sits in which module is not known.
// Insulation and current limits, their own request `22 1E17 1E18 1E19 1E1A 1E1B 1E1C 1E1D 1E1E` (the BMS refuses
// requests with more than about 10 DIDs):
//  - 1E17-1E1A: insulation resistance of the HV system (+), HV battery (+), HV system (-), HV battery (-), measured by
//    the module monitor (J497): U16 x 10 kOhm, then one byte of unknown meaning.
//  - 1E1B-1E1E: current the BMS allows: charge, discharge (now), charge, discharge (predictive), U16 A.
// Capacity history, its own request `22 74CC`:
//  - 74CC: one capacity value per module and quarter (91 days) since the battery was built: module count (U8, 27),
//    steps per module (U8), total (U16 = modules x steps), then one block of steps per module, oldest first; value
//    x 0.6 Ah, 0xFF = not filled yet.

#ifndef __VWEGOLF_BMS_H__
#define __VWEGOLF_BMS_H__

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

constexpr uint16_t VWEGOLF_BMS_DID_HEALTH = 0x74CB;
constexpr uint16_t VWEGOLF_BMS_DID_SOH_PRECISE = 0x51E0;
constexpr uint16_t VWEGOLF_BMS_DID_MODE = 0x7448;
constexpr uint16_t VWEGOLF_BMS_DID_ENERGY = 0x1E32;
constexpr uint16_t VWEGOLF_BMS_DID_CONTACTORS = 0x74CE;
constexpr uint16_t VWEGOLF_BMS_DID_SHARES = 0x74CF;
constexpr uint16_t VWEGOLF_BMS_DID_HOURS = 0x74D0;
constexpr uint16_t VWEGOLF_BMS_DID_HISTORY = 0x74CC;
constexpr uint16_t VWEGOLF_BMS_DID_PARKED = 0x74BE;
constexpr uint16_t VWEGOLF_BMS_DID_INSULATION = 0x1E17;  // 1E17-1E1A
constexpr uint16_t VWEGOLF_BMS_DID_LIMITS = 0x1E1B;      // 1E1B-1E1E
constexpr int VWEGOLF_BMS_PARKED_LEVELS = 6, VWEGOLF_BMS_PARKED_TEMPS = 8;
constexpr int VWEGOLF_BMS_PARKED_COUNTERS = VWEGOLF_BMS_PARKED_LEVELS * VWEGOLF_BMS_PARKED_TEMPS;
constexpr int VWEGOLF_BMS_CELL_GROUPS = 88;
constexpr int VWEGOLF_BMS_MODULES = 27;
// One read of all cell groups and modules: 11 requests for the cells, 4 for the modules.
constexpr int VWEGOLF_BMS_BATCH_SIZE = 8;
constexpr int VWEGOLF_BMS_CELL_BATCHES = 11;
constexpr int VWEGOLF_BMS_BATCHES = 15;

// Plausible values (also the limits for the framework's cell functions).
constexpr float VWEGOLF_BMS_MIN_CELL_V = 2.0f, VWEGOLF_BMS_MAX_CELL_V = 5.0f;
constexpr float VWEGOLF_BMS_MIN_MODULE_C = -40.0f, VWEGOLF_BMS_MAX_MODULE_C = 100.0f;

// Counter steps of 1E32.
constexpr double VWEGOLF_BMS_STEPS_PER_AH = 549.31642;
constexpr double VWEGOLF_BMS_STEPS_PER_KWH = 8583.072122;

// Highest and lowest of the cell groups (V) or modules (°C), with their numbers (1-based).
struct VWeGolfBmsExtremes {
    float max = 0, min = 0;
    int max_num = 0, min_num = 0;
};

// All cell groups and modules.
struct VWeGolfBmsCells {
    float volt[VWEGOLF_BMS_CELL_GROUPS] = {};
    float temp[VWEGOLF_BMS_MODULES] = {};
};

// 1E32. All values positive; < 0 = no value (fill pattern or implausible).
struct VWeGolfBmsEnergy {
    float ah_in = -1, ah_out = -1;
    float kwh_in = -1, kwh_out = -1;
    uint32_t kwh_in_steps = 0;  // kwh_in as counted: a float is too coarse for the energy of one charge
};

// 74BE, in days.
struct VWeGolfBmsParked {
    bool has = false;                                // 74BE was in the reply
    bool valid = false;                              // and usable; else `why`
    char why[64] = "";
    float days[VWEGOLF_BMS_PARKED_COUNTERS] = {};    // as read (not rounded)
    float total = 0, full = 0, empty = 0, cold = 0, hot = 0;  // 2 decimals
    float full_share = 0;                            // full in % of the total, one decimal
};

struct VWeGolfBmsHealth {
    float capacity_ah = 0;                         // pack capacity
    float cell_ah[VWEGOLF_BMS_CELL_GROUPS] = {};   // per cell group, 0.1 Ah resolution
    int weakest = 0, strongest = 0;                // cell group numbers (1-based; first one on a tie)
    bool has_precise = false;                      // 51E0 was in the reply
    uint16_t precise_raw = 0;
    bool precise_valid = false;                    // raw in range: precise_soh is set
    float precise_soh = 0;                         // %
    bool has_mode = false;                         // 7448 was in the reply
    uint8_t mode = 0;                              // BMS mode
    // Lifetime counters; < 0 = not in the reply, fill pattern or implausible.
    VWeGolfBmsEnergy energy;
    int contactor_hv = -1, contactor_ccs = -1;                  // switching counts
    float share_regen = -1, share_ac = -1, share_ccs = -1;      // % of the energy into the battery, one decimal
    float hours_ac = -1, hours_dc = -1;                         // charging time
    VWeGolfBmsParked parked;
};

// The battery health request: its first DID (74CB); `more` gets the request bytes of the others, 74BE last (its
// value is taken as the rest of the reply).
uint16_t VWeGolfBmsHealthRequest(std::string& more);

// Parses the data after `62 74 CB` (the poller strips the response id and the first DID): 74CB, then the other
// DIDs as they come (a control unit leaves out DIDs it does not support). False if 74CB is too short or its
// cell-group count is not 88 (nothing usable then).
bool VWeGolfBmsParseHealth(const uint8_t* data, size_t len, VWeGolfBmsHealth& out);

// Parses the value of 74BE (from the byte after the DID). False with the reason in `out.why` if the structure does
// not fit (6 x 8 bands, 195 bytes), a counter holds a fill pattern, a counter or the total is above 30 years, or all
// counters are 0 (not a real reading: the car has always stood somewhere).
bool VWeGolfBmsParseParked(const uint8_t* data, size_t len, VWeGolfBmsParked& out);

// Parses the 16 value bytes of 1E32. False if they are too short.
bool VWeGolfBmsParseEnergy(const uint8_t* data, size_t len, VWeGolfBmsEnergy& out);

// Highest plausible capacity of the pack and of one cell group (the 300 has 111 Ah when new). A control unit that
// has no value may send a fill pattern (e.g. FF FF = 655.35 Ah).
constexpr float VWEGOLF_BMS_MAX_AH = 120.0f;

// False if the pack or any cell group is 0 or above VWEGOLF_BMS_MAX_AH: the read is then not used at all.
bool VWeGolfBmsPlausible(const VWeGolfBmsHealth& h);

// Precise state of health from the raw 51E0 value; false outside 14162..14949.
bool VWeGolfBmsPreciseSoh(uint16_t raw, float& soh);

// capacity / nominal x 100, one decimal; 0 if the nominal capacity is unknown (0).
float VWeGolfBmsSoh(float capacity_ah, float nominal_ah);

// Full charge cycles: energy out of the battery / nominal capacity, one decimal; 0 if the capacity is unknown (0).
float VWeGolfBmsCycles(float kwh_out, float nominal_kwh);

// Average consumption since new in kWh/100 km, one decimal: the energy out of the battery without the part that
// recuperation put back, per distance. It covers everything the battery supplied (driving, heating, standing), but no
// charging losses. False if a value is missing (< 0) or the odometer has no value.
bool VWeGolfBmsConsumption(float kwh_out, float share_regen, float odometer_km, float& kwh_per_100km);

// Request `batch` (0 .. VWEGOLF_BMS_BATCHES - 1) of a read of all cells and modules: its first DID; `more` gets the
// request bytes of the others.
uint16_t VWeGolfBmsBatchRequest(int batch, std::string& more);
// Its reply (data after the first DID) into `out`. False if a value is missing or implausible.
bool VWeGolfBmsParseBatch(int batch, const uint8_t* data, size_t len, VWeGolfBmsCells& out);
// "cells 9-16", "modules 1-8"
std::string VWeGolfBmsBatchName(int batch);

// Highest and lowest of `n` > 0 values (the first one on a tie).
VWeGolfBmsExtremes VWeGolfBmsFindExtremes(const float* values, int n);

// 1E17-1E1E. A value is < 0 if its DID was not in the reply or it holds FF FF / FF FE (no value).
struct VWeGolfBmsExtras {
    float insulation[4] = {-1, -1, -1, -1};   // kOhm: system +, battery +, system -, battery - (1E17-1E1A)
    uint8_t insulation_byte3[4] = {};         // the unknown last byte of each
    float insulation_min = -1;                // lowest of the values in this reply
    float limit[4] = {-1, -1, -1, -1};        // A: charge, discharge, charge predictive, discharge predictive
};

// The request for 1E17-1E1E: its first DID; `more` gets the request bytes of the others.
uint16_t VWeGolfBmsExtrasRequest(std::string& more);
// Its reply (data after the first DID). False if not even the first value is complete.
bool VWeGolfBmsParseExtras(const uint8_t* data, size_t len, VWeGolfBmsExtras& out);

// 74CC, all values as read (a 0 stays 0). Steps are counted from 0.
struct VWeGolfBmsHistory {
    int size = 0;                                  // steps per module the BMS has room for
    std::vector<float> cap[VWEGOLF_BMS_MODULES];   // per module: Ah per step, up to the first step not filled yet
    int steps = 0;                                 // filled steps (the longest list)
    std::vector<float> min, max;                   // per step: lowest and highest module (Ah)
    int first = -1;                                // first step where the modules differ; -1 = none
    VWeGolfBmsExtremes last;                       // last step: highest and lowest module (Ah, module numbers)
};

// Parses the data after `62 74 CC`. Checks the structure only (27 modules, total = modules x steps, reply long
// enough): false with the reason in `why` if it does not fit.
bool VWeGolfBmsParseHistory(const uint8_t* data, size_t len, VWeGolfBmsHistory& out, std::string& why);

#endif  // __VWEGOLF_BMS_H__
