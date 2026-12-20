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

// AC charging values from three control units (UDS ReadDataByIdentifier). Pure functions, no OVMS dependencies.
// Each request fits one frame; the parsers take the data after the response id and the first DID, as the poller
// hands it over. A control unit leaves out DIDs it does not support.
//  - Charger (J1050) `22 41 FB 41 FC 15 E2`: mains current per charger stage (3 x U8, 0.1 A, 0xFE = not present),
//    mains voltage per phase (3 x U16, V, 0x1FE / 0x1FF = not present), coolant temperature (U8, -40 °C).
//  - HV charge manager (J966) `22 1D D6 1D DA`: charge mode + type; plug status (2 bytes), AC and DC socket
//    temperature (U16 each, 0.1 °C, -55 °C).
//  - Battery management (J840) `22 1E 3B 1E 3D 74 48`: pack voltage (U16, 0.25 V), pack current (U16, 0.25 A, offset
//    2044, charging positive), BMS mode. The current on the CAN bus (0x191) only has 1 A steps, too coarse for an
//    efficiency at low charge currents.

#ifndef __VWEGOLF_CHARGER_H__
#define __VWEGOLF_CHARGER_H__

#include <cstddef>
#include <cstdint>

constexpr uint16_t VWEGOLF_CHARGER_DID_AC_CURRENT = 0x41FB;
constexpr uint16_t VWEGOLF_CHARGER_DID_AC_VOLTAGE = 0x41FC;
constexpr uint16_t VWEGOLF_CHARGER_DID_COOLANT = 0x15E2;
constexpr uint16_t VWEGOLF_CHGMGR_DID_MODE = 0x1DD6;
constexpr uint16_t VWEGOLF_CHGMGR_DID_SOCKET = 0x1DDA;
constexpr uint16_t VWEGOLF_BMS_DID_VOLTAGE = 0x1E3B;
constexpr uint16_t VWEGOLF_BMS_DID_CURRENT = 0x1E3D;

// Charge mode in 1DD6.
constexpr uint8_t VWEGOLF_CHGMGR_MODE_DC = 4;  // 0 none, 1 AC

struct VWeGolfChargerReading {
    bool ac_valid = false;             // the mains values below are plausible
    float u1 = 0, u2 = 0;              // V per phase, 0 = phase not connected
    float i1 = 0, i2 = 0;              // A per charger stage
    float voltage = 0;                 // V, mean of the connected phases
    float current = 0;                 // A, both stages
    float power_kw = 0;
    bool has_coolant = false;
    float coolant = 0;                 // °C
};

struct VWeGolfChgMgrReading {
    uint8_t mode = 0;                  // 0 none, 1 AC, 4 DC
    bool has_temp_ac = false, has_temp_dc = false;
    float temp_ac = 0, temp_dc = 0;    // °C, charge socket
};

struct VWeGolfPackReading {
    bool valid = false;                // voltage and current are plausible
    float voltage = 0;                 // V
    float current = 0;                 // A, positive = charging
    float power_kw = 0;                // positive = charging
    bool has_mode = false;
    uint8_t mode = 0;                  // BMS mode (7448)
};

// False if the reply is too short or lacks a value the reading needs (mains current and voltage; charge mode; pack
// voltage and current). Implausible values are no error: ac_valid / valid is then false.
//
// Mains power: each charger stage is fed by "its" phase, P = U1 x I1 + U2 x I2. On a single-phase supply both stages
// draw from the one connected phase while the other phase reads 0 V, so a stage without a voltage of its own uses
// the other phase's.
bool VWeGolfParseCharger(const uint8_t* data, size_t len, VWeGolfChargerReading& out);
bool VWeGolfParseChgMgr(const uint8_t* data, size_t len, VWeGolfChgMgrReading& out);
bool VWeGolfParsePack(const uint8_t* data, size_t len, VWeGolfPackReading& out);

// Charge efficiency in % (one decimal): power into the battery / mains power. False (no value) below 0.5 kW mains
// power, where the resolution of the readings dominates, and for results outside 0..100 %.
bool VWeGolfChargeEfficiency(float pack_kw, float mains_kw, float& percent);

#endif  // __VWEGOLF_CHARGER_H__
