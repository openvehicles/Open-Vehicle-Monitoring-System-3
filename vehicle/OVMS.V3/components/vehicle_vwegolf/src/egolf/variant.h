/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — battery variant (190 / 300)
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

// The e-Golf was built with two battery packs, both 88 cell groups of 3 cells in series:
//  - "190" (model years 2014-2016): 24.2 kWh, 75 Ah nominal;
//  - "300" (model years 2017-2021): 35.8 kWh, 111 Ah nominal.
// The diagnostic values that depend on it (state of health = capacity / nominal Ah, charge cycles = energy /
// nominal kWh) need to know which one is fitted. Pure functions, no OVMS dependencies.

#ifndef __VWEGOLF_VARIANT_H__
#define __VWEGOLF_VARIANT_H__

#include <cstdint>
#include <string>

constexpr int VWEGOLF_VARIANT_UNKNOWN = 0;
constexpr int VWEGOLF_VARIANT_190 = 190;
constexpr int VWEGOLF_VARIANT_300 = 300;

// Where a variant came from (order of trust: see VWeGolfVariantResolve).
enum class VWeGolfVariantSource : uint8_t {
    Unknown,
    Config,        // xvg variant = 190 / 300
    Vin,           // VIN characters 4-8 name the variant
    VinModelYear,  // VIN does not name it: model year (character 10)
    Stored,        // last automatic result, kept in the config until the VIN is seen again
    Capacity,      // measured pack capacity above 80 Ah: only a 300 has that much (stored, beats the VIN)
};

struct VWeGolfVariantResult {
    int variant = VWEGOLF_VARIANT_UNKNOWN;
    VWeGolfVariantSource source = VWeGolfVariantSource::Unknown;
};

// From the VIN alone. Characters 4-8: PP7AU / KP7AU = 190, PR7AU / KR7AU = 300 (North American VINs).
// ZZZAU (VINs without that code): model year E / F / G (2014-16) = 190, J / K / L / M (2018-21) = 300. Model
// year H (2017) stays unknown: it started in mid-2016, before the 300 arrived in spring 2017, so it covers both
// packs. Anything else (no VIN, wrong length, not an e-Golf) is unknown.
VWeGolfVariantResult VWeGolfVariantFromVin(const char* vin);

// Final variant: an explicit setting (config "190" / "300") wins, then a 300 proven by the measured capacity,
// then a VIN that names the variant or its model year, then the stored automatic result, else unknown. Any
// other config value means automatic. stored_by_capacity: the stored result came from the capacity.
VWeGolfVariantResult VWeGolfVariantResolve(const std::string& config, const VWeGolfVariantResult& from_vin,
                                           int stored_variant, bool stored_by_capacity = false);

// A measured pack capacity above this proves a 300 (a 190 has 75 Ah when new). A low capacity proves nothing
// (a worn 300 can read 75 Ah or less).
constexpr float VWEGOLF_VARIANT_300_MIN_AH = 80.0f;

const char* VWeGolfVariantSourceName(VWeGolfVariantSource source);

// The stored automatic result (config xvg variant.detected) is "<variant> <source name>", e.g. "300 VIN".
std::string VWeGolfVariantStoredText(int variant, VWeGolfVariantSource source);
// Splits a stored result: returns the variant (0 if none), source_name gets the source name ("" if none).
int VWeGolfVariantStoredParse(const std::string& text, std::string& source_name);

// Nominal pack values; 0 for an unknown variant.
float VWeGolfVariantNominalAh(int variant);
float VWeGolfVariantNominalKwh(int variant);

#endif  // __VWEGOLF_VARIANT_H__
