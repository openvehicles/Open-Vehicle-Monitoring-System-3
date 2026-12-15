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

#include "egolf/ident.h"

#include <cstdio>
#include <initializer_list>

uint16_t VWeGolfIdentRequest(std::string& more) {
    more.clear();
    for (uint16_t did : {VWEGOLF_DID_SW_VERSION, VWEGOLF_DID_HW_PART}) {
        more.push_back((char)(did >> 8));
        more.push_back((char)(did & 0xFF));
    }
    return VWEGOLF_DID_SW_PART;
}

// One value as text: spaces and zero bytes at either end removed; hex if it holds other than printable text.
static std::string Text(const uint8_t* p, size_t n) {
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == 0)) n--;
    while (n > 0 && (p[0] == ' ' || p[0] == 0)) {
        p++;
        n--;
    }
    bool text = true;
    for (size_t i = 0; i < n; i++) text &= p[i] >= 0x20 && p[i] < 0x7F;
    if (text) return std::string((const char*)p, n);
    std::string hex = "[";
    char b[4];
    for (size_t i = 0; i < n; i++) {
        snprintf(b, sizeof(b), "%s%02x", i ? " " : "", p[i]);
        hex += b;
    }
    return hex + "]";
}

bool VWeGolfIdentParse(const uint8_t* data, size_t len, std::string& out) {
    out.clear();
    if (data == nullptr || len == 0) return false;
    // The values have no fixed length (the version in particular): each one ends where the next DID starts. Text
    // bytes are never 0xF1, so the DID numbers can't be mistaken for part of a value.
    std::string value[3];  // F187, F189, F191
    int index = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        int next = -1;
        if (i + 1 < len && data[i] == (VWEGOLF_DID_SW_VERSION >> 8)) {
            if (data[i + 1] == (VWEGOLF_DID_SW_VERSION & 0xFF)) next = 1;
            if (data[i + 1] == (VWEGOLF_DID_HW_PART & 0xFF)) next = 2;
        }
        if (i < len && next < 0) continue;
        value[index] = Text(data + start, i - start);
        if (next < 0) break;
        index = next;
        start = i + 2;
        i++;
    }
    out = value[0];
    if (!value[1].empty()) out += (out.empty() ? "" : " ") + value[1];
    if (!value[2].empty()) out += (out.empty() ? "HW " : ", HW ") + value[2];
    return true;
}
