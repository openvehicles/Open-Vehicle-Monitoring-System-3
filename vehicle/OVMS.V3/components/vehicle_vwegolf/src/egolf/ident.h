/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — control unit identification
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

// Identification of a control unit, one UDS request `22 F187 F189 F191`: software part number, software version and
// hardware part number, as text. Pure functions, no OVMS dependencies.

#ifndef __VWEGOLF_IDENT_H__
#define __VWEGOLF_IDENT_H__

#include <cstddef>
#include <cstdint>
#include <string>

constexpr uint16_t VWEGOLF_DID_SW_PART = 0xF187;
constexpr uint16_t VWEGOLF_DID_SW_VERSION = 0xF189;
constexpr uint16_t VWEGOLF_DID_HW_PART = 0xF191;

// The request: its first DID; `more` gets the request bytes of the others.
uint16_t VWeGolfIdentRequest(std::string& more);

// The reply (data after the first DID) as "5QE915022BP 1100, HW 12E915022H": a value left out is not shown, a value
// with other than text bytes is shown as hex ("[0a 3f]"). False if the reply is empty.
bool VWeGolfIdentParse(const uint8_t* data, size_t len, std::string& out);

#endif  // __VWEGOLF_IDENT_H__
