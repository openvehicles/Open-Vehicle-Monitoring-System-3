// test_variant.cpp — battery variant 190 / 300 (egolf/variant.*, OvmsVehicleVWeGolf::VariantUpdate): VIN codes,
// model years, config precedence, the stored automatic result. Synthetic VINs only (never a real one).

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "../src/egolf/variant.h"

#include <cmath>
#include <cstdio>
#include <string>

extern int tests_run;
extern int tests_passed;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s\n", msg); } \
} while(0)

namespace {

bool is(const VWeGolfVariantResult& r, int variant, VWeGolfVariantSource source) {
    return r.variant == variant && r.source == source;
}

void tick(OvmsVehicleVWeGolf* v) { static_cast<OvmsVehicle*>(v)->Ticker1(1); }

// Feeds a 17-character VIN as the three 0x6B4 frames (chars 0-2, 3-9, 10-16), then (by default) one Ticker1,
// where the variant is evaluated.
void feed_vin(OvmsVehicleVWeGolf* v, const char* vin, bool then_tick = true) {
    CAN_frame_t f{};
    f.MsgID = 0x6B4;
    f.FIR.B.DLC = 8;
    f.data.u8[0] = 0;
    for (int i = 0; i < 3; i++) f.data.u8[5 + i] = (uint8_t)vin[i];
    v->IncomingFrameCan3(&f);
    f.data.u8[0] = 1;
    for (int i = 0; i < 7; i++) f.data.u8[1 + i] = (uint8_t)vin[3 + i];
    v->IncomingFrameCan3(&f);
    f.data.u8[0] = 2;
    for (int i = 0; i < 7; i++) f.data.u8[1 + i] = (uint8_t)vin[10 + i];
    v->IncomingFrameCan3(&f);
    if (then_tick) tick(v);
}

OvmsVehicleVWeGolf* fresh_vehicle(bool clear_config = true) {
    g_metrics = MetricStore{};
    if (clear_config) MyConfig = OvmsConfig{};
    return new OvmsVehicleVWeGolf();
}

int metric_variant() { return (int)g_metrics.numbers["xvg.b.variant"]; }
std::string metric_source() { return g_metrics.strings["xvg.b.variant.source"]; }

void config_changed(OvmsVehicleVWeGolf* v) {
    OvmsConfigParam p{"xvg"};
    v->ConfigChanged(&p);
}

}  // namespace

static void test_variant_from_vin() {
    printf("\ntest_variant_from_vin\n");
    CHECK(is(VWeGolfVariantFromVin("WVWPP7AU0FW900001"), 190, VWeGolfVariantSource::Vin), "PP7AU -> 190 (VIN)");
    CHECK(is(VWeGolfVariantFromVin("WVWKP7AU0GW900001"), 190, VWeGolfVariantSource::Vin), "KP7AU -> 190 (VIN)");
    CHECK(is(VWeGolfVariantFromVin("WVWPR7AU0LW900001"), 300, VWeGolfVariantSource::Vin), "PR7AU -> 300 (VIN)");
    CHECK(is(VWeGolfVariantFromVin("WVWKR7AU0JW900001"), 300, VWeGolfVariantSource::Vin), "KR7AU -> 300 (VIN)");
    // The code wins over the model year: a PR7AU VIN with an early model year is still a 300.
    CHECK(is(VWeGolfVariantFromVin("WVWPR7AU0EW900001"), 300, VWeGolfVariantSource::Vin),
          "VIN code wins over the model year");

    const char years190[] = {'E', 'F', 'G'};
    for (char y : years190) {
        char vin[] = "WVWZZZAUZ?W900001";
        vin[9] = y;
        CHECK(is(VWeGolfVariantFromVin(vin), 190, VWeGolfVariantSource::VinModelYear), "ZZZ, model year E/F/G -> 190");
    }
    const char years300[] = {'J', 'K', 'L', 'M'};
    for (char y : years300) {
        char vin[] = "WVWZZZAUZ?W900001";
        vin[9] = y;
        CHECK(is(VWeGolfVariantFromVin(vin), 300, VWeGolfVariantSource::VinModelYear), "ZZZ, model year J-M -> 300");
    }
    CHECK(is(VWeGolfVariantFromVin("WVWZZZAUZHW900001"), 0, VWeGolfVariantSource::Unknown),
          "ZZZ, model year H (2017) -> unknown (both packs)");
    CHECK(is(VWeGolfVariantFromVin("WVWZZZAUZDW900001"), 0, VWeGolfVariantSource::Unknown),
          "ZZZ, model year D (no e-Golf) -> unknown");
    CHECK(is(VWeGolfVariantFromVin("WVWZZZ5GZLW900001"), 0, VWeGolfVariantSource::Unknown),
          "not a Golf (characters 7-8 not AU) -> unknown");
    CHECK(is(VWeGolfVariantFromVin("WVWAA7AU0LW900001"), 0, VWeGolfVariantSource::Unknown),
          "other code (not PP7/KP7/PR7/KR7/ZZZ) -> unknown");
    CHECK(is(VWeGolfVariantFromVin("WVWPR7AU0LW90000"), 0, VWeGolfVariantSource::Unknown), "16 characters -> unknown");
    CHECK(is(VWeGolfVariantFromVin(""), 0, VWeGolfVariantSource::Unknown), "empty -> unknown");
    CHECK(is(VWeGolfVariantFromVin(nullptr), 0, VWeGolfVariantSource::Unknown), "no VIN -> unknown");
}

static void test_variant_resolve() {
    printf("\ntest_variant_resolve\n");
    const VWeGolfVariantResult vin300{300, VWeGolfVariantSource::Vin};
    const VWeGolfVariantResult none{};
    CHECK(is(VWeGolfVariantResolve("190", vin300, 300), 190, VWeGolfVariantSource::Config),
          "explicit config wins over the VIN and the stored result");
    CHECK(is(VWeGolfVariantResolve("300", none, 0), 300, VWeGolfVariantSource::Config), "config 300 without a VIN");
    CHECK(is(VWeGolfVariantResolve("auto", vin300, 190), 300, VWeGolfVariantSource::Vin),
          "auto: the VIN wins over the stored result");
    CHECK(is(VWeGolfVariantResolve("", vin300, 0), 300, VWeGolfVariantSource::Vin), "empty config = auto");
    CHECK(is(VWeGolfVariantResolve("xyz", none, 300), 300, VWeGolfVariantSource::Stored),
          "unknown config value = auto; no VIN -> stored result");
    CHECK(is(VWeGolfVariantResolve("auto", none, 0), 0, VWeGolfVariantSource::Unknown), "nothing known -> unknown");
    CHECK(is(VWeGolfVariantResolve("auto", none, 250), 0, VWeGolfVariantSource::Unknown),
          "a stored value other than 190 / 300 is ignored");
    const VWeGolfVariantResult vin190{190, VWeGolfVariantSource::Vin};
    CHECK(is(VWeGolfVariantResolve("auto", vin190, 300, true), 300, VWeGolfVariantSource::Capacity),
          "a 300 proven by capacity wins over a VIN that says 190");
    CHECK(is(VWeGolfVariantResolve("190", vin300, 300, true), 190, VWeGolfVariantSource::Config),
          "an explicit setting wins over the capacity proof");
    CHECK(is(VWeGolfVariantResolve("auto", vin190, 190, true), 190, VWeGolfVariantSource::Vin),
          "a capacity flag on a stored 190 means nothing (capacity only proves a 300)");

    CHECK(VWeGolfVariantNominalAh(190) == 75.0f && VWeGolfVariantNominalAh(300) == 111.0f &&
          VWeGolfVariantNominalAh(0) == 0.0f, "nominal Ah 75 / 111 / 0");
    CHECK(fabsf(VWeGolfVariantNominalKwh(190) - 24.2f) < 0.01f && fabsf(VWeGolfVariantNominalKwh(300) - 35.8f) < 0.01f &&
          VWeGolfVariantNominalKwh(0) == 0.0f, "nominal kWh 24.2 / 35.8 / 0");
}

static void test_variant_stored_text() {
    printf("\ntest_variant_stored_text\n");
    std::string source;
    CHECK(VWeGolfVariantStoredText(300, VWeGolfVariantSource::Vin) == "300 VIN" &&
          VWeGolfVariantStoredText(190, VWeGolfVariantSource::VinModelYear) == "190 VIN model year" &&
          VWeGolfVariantStoredText(300, VWeGolfVariantSource::Capacity) == "300 capacity", "stored text: variant + source");
    CHECK(VWeGolfVariantStoredParse("190 VIN model year", source) == 190 && source == "VIN model year",
          "parse: variant and the source with spaces");
    CHECK(VWeGolfVariantStoredParse("300 capacity", source) == 300 && source == "capacity", "parse: capacity proof");
    source = "x";
    CHECK(VWeGolfVariantStoredParse("", source) == 0 && source.empty(), "parse: nothing stored");
    CHECK(VWeGolfVariantStoredParse("300", source) == 300 && source.empty(), "parse: no source");
}

static void test_variant_vehicle() {
    printf("\ntest_variant_vehicle\n");
    {
        auto* v = fresh_vehicle();
        CHECK(metric_variant() == 0 && metric_source() == "unknown" && v->Variant() == 0,
              "start without config, stored result or VIN: unknown");
        feed_vin(v, "WVWPR7AU0LW900001", false);
        CHECK(metric_variant() == 0 && MyConfig.GetParamValue("xvg", "variant.detected").empty(),
              "VIN complete: nothing evaluated or written on the CAN RX path");
        tick(v);
        CHECK(metric_variant() == 300 && metric_source() == "VIN" && v->Variant() == 300,
              "next Ticker1 -> 300 (VIN)");
        tick(v);
        CHECK(metric_variant() == 300 && metric_source() == "VIN", "later ticks leave it as it is");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected") == "300 VIN", "automatic result stored in the config");

        MyConfig.SetParamValue("xvg", "variant", "190");
        config_changed(v);
        CHECK(metric_variant() == 190 && metric_source() == "config", "config 190 overrides the VIN");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected") == "300 VIN",
              "an explicit setting does not change the stored automatic result");
        MyConfig.SetParamValue("xvg", "variant", "auto");
        config_changed(v);
        CHECK(metric_variant() == 300 && metric_source() == "VIN", "back to auto -> 300 (VIN)");
        delete v;
    }
    {
        // Module restart while KCAN sleeps: no VIN yet, the stored result is used.
        auto* v = fresh_vehicle(false);
        CHECK(metric_variant() == 300 && metric_source() == "stored", "after a restart, before the VIN: 300 (stored)");
        feed_vin(v, "WVWPR7AU0LW900001");
        CHECK(metric_variant() == 300 && metric_source() == "VIN", "VIN seen again -> 300 (VIN)");
        delete v;
    }
    {
        // Model-year car: source VIN model year, stored as such.
        auto* v = fresh_vehicle();
        feed_vin(v, "WVWZZZAUZFW900001");
        CHECK(metric_variant() == 190 && metric_source() == "VIN model year", "ZZZ model year F -> 190 (VIN model year)");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected") == "190 VIN model year",
              "model-year result stored with its source");
        delete v;
    }
    {
        // Model year 2017 (H): the VIN can't tell; a stored result (later: proven by capacity) is kept, not
        // overwritten.
        g_metrics = MetricStore{};
        MyConfig = OvmsConfig{};
        MyConfig.SetParamValue("xvg", "variant.detected", "300 capacity");
        auto* v = new OvmsVehicleVWeGolf();
        feed_vin(v, "WVWZZZAUZHW900001");
        CHECK(metric_variant() == 300 && metric_source() == "capacity", "H VIN keeps the 300 proven by capacity");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected") == "300 capacity", "stored result left untouched");
        delete v;
    }
    {
        // A VIN that names a 190 does not overwrite a 300 proven by capacity.
        g_metrics = MetricStore{};
        MyConfig = OvmsConfig{};
        MyConfig.SetParamValue("xvg", "variant.detected", "300 capacity");
        auto* v = new OvmsVehicleVWeGolf();
        feed_vin(v, "WVWPP7AU0FW900001");
        CHECK(metric_variant() == 300 && metric_source() == "capacity", "PP7AU VIN: the capacity proof wins");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected") == "300 capacity", "capacity proof not overwritten");
        delete v;
    }
    {
        auto* v = fresh_vehicle();
        feed_vin(v, "WVWZZZAUZHW900001");
        CHECK(metric_variant() == 0 && metric_source() == "unknown", "H VIN, nothing stored -> unknown");
        CHECK(MyConfig.GetParamValue("xvg", "variant.detected").empty(), "unknown is not stored");
        delete v;
    }
    MyConfig = OvmsConfig{};
}

void test_variant_all() {
    test_variant_from_vin();
    test_variant_resolve();
    test_variant_stored_text();
    test_variant_vehicle();
}
