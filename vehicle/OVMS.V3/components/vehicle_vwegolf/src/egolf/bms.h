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

// Battery health values from the battery management system (UDS ReadDataByIdentifier), one request
// `22 74 CB 51 E0 74 48`. Pure functions, no OVMS dependencies.
//  - 74CB: pack capacity (U16, 0.01 Ah), cell-group count (U16, 88), then one byte per cell group (x 0.6 Ah).
//    State of health estimate = capacity / nominal capacity (75 or 111 Ah, from the battery variant).
//  - 51E0: precise state of health, only after the measurement procedure (discharge below 10 %, rest, charge in
//    one go to 90 % or more, rest). Raw 14162..14949 = 0..100 % in 0.127 % steps; anything else (0xFFFE seen)
//    = no value.
//  - 7448: BMS mode (1 byte), so a read outside the regular poll list also has it.

#ifndef __VWEGOLF_BMS_H__
#define __VWEGOLF_BMS_H__

#include <cstddef>
#include <cstdint>

constexpr uint16_t VWEGOLF_BMS_DID_HEALTH = 0x74CB;
constexpr uint16_t VWEGOLF_BMS_DID_SOH_PRECISE = 0x51E0;
constexpr uint16_t VWEGOLF_BMS_DID_MODE = 0x7448;
constexpr int VWEGOLF_BMS_CELL_GROUPS = 88;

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
};

// Parses the data after `62 74 CB` (the poller strips the response id and the first DID): 74CB, then the other
// DIDs as they come (51E0: 2 bytes, 7448: 1 byte; a control unit leaves out DIDs it does not support). False if
// 74CB is too short or its cell-group count is not 88 (nothing usable then).
bool VWeGolfBmsParseHealth(const uint8_t* data, size_t len, VWeGolfBmsHealth& out);

// Highest plausible capacity of the pack and of one cell group (the 300 has 111 Ah when new). A control unit that
// has no value may send a fill pattern (e.g. FF FF = 655.35 Ah).
constexpr float VWEGOLF_BMS_MAX_AH = 120.0f;

// False if the pack or any cell group is 0 or above VWEGOLF_BMS_MAX_AH: the read is then not used at all.
bool VWeGolfBmsPlausible(const VWeGolfBmsHealth& h);

// Precise state of health from the raw 51E0 value; false outside 14162..14949.
bool VWeGolfBmsPreciseSoh(uint16_t raw, float& soh);

// capacity / nominal x 100, one decimal; 0 if the nominal capacity is unknown (0).
float VWeGolfBmsSoh(float capacity_ah, float nominal_ah);

#endif  // __VWEGOLF_BMS_H__
