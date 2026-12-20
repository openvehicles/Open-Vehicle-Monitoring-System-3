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

#include "egolf/variant.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

VWeGolfVariantResult VWeGolfVariantFromVin(const char* vin) {
    VWeGolfVariantResult r;
    if (vin == nullptr || strlen(vin) != 17) return r;
    const char* code = vin + 3;  // characters 4-8
    if (strncmp(code + 3, "AU", 2) != 0) return r;  // characters 7-8: Golf platform

    if (strncmp(code, "PP7", 3) == 0 || strncmp(code, "KP7", 3) == 0) {
        r.variant = VWEGOLF_VARIANT_190;
        r.source = VWeGolfVariantSource::Vin;
    } else if (strncmp(code, "PR7", 3) == 0 || strncmp(code, "KR7", 3) == 0) {
        r.variant = VWEGOLF_VARIANT_300;
        r.source = VWeGolfVariantSource::Vin;
    } else if (strncmp(code, "ZZZ", 3) == 0) {
        switch (vin[9]) {  // character 10: model year
            case 'E': case 'F': case 'G':
                r.variant = VWEGOLF_VARIANT_190;
                break;
            case 'J': case 'K': case 'L': case 'M':
                r.variant = VWEGOLF_VARIANT_300;
                break;
            default:  // H (2017) covers both packs; others are no e-Golf model year
                return r;
        }
        r.source = VWeGolfVariantSource::VinModelYear;
    }
    return r;
}

VWeGolfVariantResult VWeGolfVariantResolve(const std::string& config, const VWeGolfVariantResult& from_vin,
                                           int stored_variant, bool stored_by_capacity) {
    VWeGolfVariantResult r;
    if (config == "190" || config == "300") {
        r.variant = (config == "190") ? VWEGOLF_VARIANT_190 : VWEGOLF_VARIANT_300;
        r.source = VWeGolfVariantSource::Config;
    } else if (stored_by_capacity && stored_variant == VWEGOLF_VARIANT_300) {
        r.variant = VWEGOLF_VARIANT_300;
        r.source = VWeGolfVariantSource::Capacity;
    } else if (from_vin.variant != VWEGOLF_VARIANT_UNKNOWN) {
        r = from_vin;
    } else if (stored_variant == VWEGOLF_VARIANT_190 || stored_variant == VWEGOLF_VARIANT_300) {
        r.variant = stored_variant;
        r.source = VWeGolfVariantSource::Stored;
    }
    return r;
}

const char* VWeGolfVariantSourceName(VWeGolfVariantSource source) {
    switch (source) {
        case VWeGolfVariantSource::Config:       return "config";
        case VWeGolfVariantSource::Vin:          return "VIN";
        case VWeGolfVariantSource::VinModelYear: return "VIN model year";
        case VWeGolfVariantSource::Stored:       return "stored";
        case VWeGolfVariantSource::Capacity:     return "capacity";
        default:                                 return "unknown";
    }
}

std::string VWeGolfVariantStoredText(int variant, VWeGolfVariantSource source) {
    char text[32];
    snprintf(text, sizeof(text), "%d %s", variant, VWeGolfVariantSourceName(source));
    return text;
}

int VWeGolfVariantStoredParse(const std::string& text, std::string& source_name) {
    const size_t space = text.find(' ');
    source_name = space == std::string::npos ? "" : text.substr(space + 1);
    return atoi(text.c_str());
}

float VWeGolfVariantNominalAh(int variant) {
    if (variant == VWEGOLF_VARIANT_190) return 75.0f;
    if (variant == VWEGOLF_VARIANT_300) return 111.0f;
    return 0.0f;
}

float VWeGolfVariantNominalKwh(int variant) {
    if (variant == VWEGOLF_VARIANT_190) return 24.2f;
    if (variant == VWEGOLF_VARIANT_300) return 35.8f;
    return 0.0f;
}
