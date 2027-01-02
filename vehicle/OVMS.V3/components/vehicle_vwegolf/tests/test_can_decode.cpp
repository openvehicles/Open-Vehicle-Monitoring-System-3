// test_can_decode.cpp — Native laptop tests for vehicle_vwegolf CAN frame decoding.
//
// Each test builds a CAN_frame_t with real byte values (taken from car captures
// or the decode comments in vehicle_vwegolf.cpp), calls IncomingFrameCan3,
// then checks that the expected metric was set to the expected value.
//
// Run:  make test   (from the tests/ directory)

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"

#include <cassert>
#include <cmath>
#include <cstdio>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static OvmsVehicleVWeGolf* make_vehicle() {
    g_metrics = MetricStore{};  // reset all metrics before each test
    return new OvmsVehicleVWeGolf();
}

static CAN_frame_t make_frame(uint32_t id, std::initializer_list<uint8_t> bytes) {
    CAN_frame_t f{};
    f.MsgID = id;
    f.FIR.B.DLC = static_cast<uint8_t>(bytes.size());
    int i = 0;
    for (uint8_t b : bytes) f.data.u8[i++] = b;
    return f;
}

static void feed_kcan(OvmsVehicleVWeGolf* v, uint32_t id, std::initializer_list<uint8_t> bytes) {
    auto f = make_frame(id, bytes);
    v->IncomingFrameCan3(&f);
}

static bool near(float a, float b, float tol = 0.01f) {
    return std::fabs(a - b) < tol;
}

int tests_run = 0;
int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s\n", msg); } \
} while(0)

// ---------------------------------------------------------------------------
// KCAN (CAN3) tests
// ---------------------------------------------------------------------------

void test_soc_0x131() {
    printf("\ntest_soc_0x131\n");
    auto* v = make_vehicle();

    // SoC: byte 3 * 0.5. byte3 = 0xC8 (200 dec) → 200 * 0.5 = 100%
    auto f = make_frame(0x131, {0x00, 0x00, 0x00, 0xC8, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(near(StandardMetrics.ms_v_bat_soc->AsFloat(), 100.0f), "SoC 100% from 0xC8");

    g_metrics = MetricStore{};
    // byte3 = 0x64 (100 dec) → 100 * 0.5 = 50%
    f = make_frame(0x131, {0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(near(StandardMetrics.ms_v_bat_soc->AsFloat(), 50.0f), "SoC 50% from 0x64");

    delete v;
}

// v.e.locked from 0x583 d[7] (0x80 locked / 0x40 unlocked). Frames are recorded on the
// car; d[2] is the lock-state value that the old decode read bit 1 of.
// v.e.locked also needs every door locked: the front doors report theirs in 0x3D0 / 0x3D1 (fed
// first, locked), the rear doors in 0x583 d[6] (0x57 = both locked).
void test_lock_0x583() {
    printf("\ntest_lock_0x583\n");
    auto* v = make_vehicle();

    auto f = make_frame(0x3D0, {0x02, 0x00, 0x00, 0xc1, 0x80, 0x00, 0x10, 0x00});  // driver's door locked
    v->IncomingFrameCan3(&f);
    f = make_frame(0x3D1, {0x02, 0x00, 0x01, 0xc1, 0x80, 0x00, 0x00, 0x30});       // passenger's door locked
    v->IncomingFrameCan3(&f);

    f = make_frame(0x583, {0x00, 0x00, 0x0A, 0x00, 0x00, 0x08, 0x57, 0x80});  // fob lock
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == true, "fob lock (d[2]=0x0A) -> locked");

    f = make_frame(0x583, {0x00, 0x00, 0x40, 0x00, 0x00, 0x08, 0x53, 0x40});  // fob unlock, single press
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == false, "partly unlocked (d[2]=0x40) -> unlocked");

    // Regression: locked from inside (central-lock button) has d[2] bit 1 clear.
    f = make_frame(0x583, {0x00, 0x00, 0x05, 0x00, 0x00, 0x08, 0x57, 0x80});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == true, "locked from inside (d[2]=0x05) -> locked");

    f = make_frame(0x583, {0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x43, 0x40});  // all unlocked
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == false, "all unlocked (d[2]=0x80) -> unlocked");

    // Locked from inside with a valid key and ignition on (alarm disarmed, d[1]=0x10).
    f = make_frame(0x583, {0x00, 0x10, 0x05, 0x00, 0x00, 0x08, 0x57, 0x80});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == true, "locked, ignition on (d[1]=0x10) -> locked");

    // A d[7] value never seen on-car leaves the locking mode unchanged.
    f = make_frame(0x583, {0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x57, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_locked->AsBool() == true, "unknown d[7]=0x00 -> unchanged");

    // Door bits are unaffected: driver door open while all unlocked.
    f = make_frame(0x583, {0x00, 0x00, 0x80, 0x01, 0x00, 0x08, 0x43, 0x40});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_door_fl->AsBool() == true &&
          StandardMetrics.ms_v_env_locked->AsBool() == false, "FL open + unlocked");

    delete v;
}

// Car locked from inside, then one door unlocked by pulling its inside handle: only that door's lock
// bit clears, 0x583 d[7] stays 0x80 (locked) and d[2] goes 0x05 -> 0x04. Real KCAN frames, LHD car.
void test_lock_inside_handle() {
    printf("\ntest_lock_inside_handle\n");
    auto* v = make_vehicle();
    auto feed = [&](uint32_t id, std::initializer_list<uint8_t> bytes) {
        auto f = make_frame(id, bytes);
        v->IncomingFrameCan3(&f);
    };
    auto locked = [] { return StandardMetrics.ms_v_env_locked->AsBool(); };
    auto lock = [](const char* name) { return g_metrics.numbers[name] != 0; };

    // Module just started: the locking mode arrives before the front doors' own frames.
    feed(0x583, {0x00, 0x00, 0x05, 0x00, 0x00, 0x88, 0x57, 0x80});
    CHECK(!locked(), "locked mode, front doors not seen yet -> not locked");
    feed(0x3D1, {0x02, 0x00, 0x01, 0xc1, 0x80, 0x00, 0x00, 0x30});
    feed(0x3D0, {0x02, 0x00, 0x00, 0xc1, 0x80, 0x00, 0x10, 0x00});
    CHECK(locked() && lock("xvg.v.d.lock.fl") && lock("xvg.v.d.lock.fr") && lock("xvg.v.d.lock.rl") &&
          lock("xvg.v.d.lock.rr"), "locked from inside, all four doors locked -> locked");

    // Rear left (driver side) inside handle: unlocked, then opened.
    feed(0x583, {0x00, 0x00, 0x04, 0x00, 0x00, 0x88, 0x53, 0x80});
    CHECK(!lock("xvg.v.d.lock.rl") && lock("xvg.v.d.lock.rr") && !locked(),
          "rear left inside handle: rl unlocked, mode still locked -> not locked");
    feed(0x583, {0x00, 0x00, 0x04, 0x04, 0x00, 0x88, 0x53, 0x80});
    CHECK(StandardMetrics.ms_v_door_rl->AsBool() && !locked(), "rear left open -> not locked");
    feed(0x583, {0x00, 0x00, 0x05, 0x00, 0x00, 0x88, 0x57, 0x80});
    CHECK(locked(), "locked again with the button -> locked");

    // Rear right (passenger side) inside handle.
    feed(0x583, {0x00, 0x00, 0x04, 0x00, 0x00, 0x88, 0x47, 0x80});
    CHECK(!lock("xvg.v.d.lock.rr") && lock("xvg.v.d.lock.rl") && !locked(),
          "rear right inside handle: rr unlocked -> not locked");
    feed(0x583, {0x00, 0x00, 0x05, 0x00, 0x00, 0x88, 0x57, 0x80});
    CHECK(locked(), "locked again -> locked");

    // Passenger's inside handle: the door unit reports it before 0x583 changes.
    feed(0x3D1, {0x01, 0x00, 0x02, 0xc1, 0x80, 0x00, 0x00, 0x30});
    CHECK(!lock("xvg.v.d.lock.fr") && lock("xvg.v.d.lock.fl") && !locked(),
          "passenger inside handle: fr unlocked -> not locked");
    feed(0x583, {0x00, 0x00, 0x04, 0x02, 0x00, 0x88, 0x57, 0x80});
    CHECK(StandardMetrics.ms_v_door_fr->AsBool() && !locked(), "passenger door open, rear doors locked -> not locked");

    delete v;
}

// Body signals: windows, per-door locks, bonnet, side lights, steering side. Frames are recorded on
// an LHD car, except the RHD 0x32A value, which comes from the OEM OCU firmware (RHD was confirmed on
// a car from its metrics; the frame itself was not recorded).
static double num(const char* name) { return g_metrics.numbers[name]; }

void test_body_signals() {
    printf("\ntest_body_signals\n");
    auto* v = make_vehicle();
    auto feed = [&](uint32_t id, std::initializer_list<uint8_t> bytes) {
        auto f = make_frame(id, bytes);
        v->IncomingFrameCan3(&f);
    };

    // Windows (LHD until 0x32A says otherwise): closed, moving, half, fully open, invalid.
    CHECK(num("xvg.v.d.window.fl") == -1, "window not seen yet -> -1");
    feed(0x3D0, {0x02, 0x00, 0x00, 0x00, 0x8c, 0x00, 0x03, 0x00});  // driver: closed, locked
    CHECK(num("xvg.v.d.window.fl") == 0 && num("xvg.v.d.lock.fl") == 1, "driver closed + locked -> fl 0 %, fl locked");
    feed(0x3D0, {0x02, 0x00, 0x80, 0x06, 0x82, 0x00, 0x03, 0x00});  // moving down, raw 6
    CHECK(num("xvg.v.d.window.fl") == 3, "driver moving down, raw 6 -> 3 %");
    feed(0x3D0, {0x02, 0x00, 0x00, 0x73, 0x80, 0x00, 0x03, 0x00});  // raw 115 ("about half")
    CHECK(num("xvg.v.d.window.fl") == 58, "driver raw 115 -> 58 %");
    feed(0x3D0, {0x02, 0x00, 0x00, 0xc1, 0x80, 0x00, 0x03, 0x00});  // raw 193, fully down
    CHECK(num("xvg.v.d.window.fl") == 97, "driver raw 193 -> 97 %");
    feed(0x3CF, {0x00, 0x00, 0x00, 0xc8, 0x88, 0x10, 0x80, 0x00});  // rear passenger side, raw 200, end stop
    CHECK(num("xvg.v.d.window.rr") == 100, "rear passenger side raw 200 -> rr 100 %");
    feed(0x3CE, {0x00, 0x00, 0x00, 0x02, 0x84, 0x10, 0x80, 0x00});  // rear driver side closed, reads 2
    CHECK(num("xvg.v.d.window.rl") == 0, "rear driver side at closed stop (raw 2) -> rl 0 %");
    feed(0x3CF, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x01});  // first frame after a wake: invalid
    CHECK(num("xvg.v.d.window.rr") == 100, "invalid position (d[4] bit 7 clear) -> rr unchanged");
    feed(0x3D1, {0x00, 0x00, 0x01, 0x00, 0x8c, 0x00, 0x00, 0x30});  // passenger: closed, unlocked
    CHECK(num("xvg.v.d.window.fr") == 0 && num("xvg.v.d.lock.fr") == 0, "passenger closed + unlocked");

    // Rear door locks from 0x583 d[6] (the rear window frames carry no lock state).
    feed(0x583, {0x00, 0x00, 0x0a, 0x00, 0x00, 0x08, 0x57, 0x80});  // locked with the fob
    CHECK(num("xvg.v.d.lock.rl") == 1 && num("xvg.v.d.lock.rr") == 1, "fob lock -> rl / rr locked");
    feed(0x583, {0x00, 0x00, 0x40, 0x00, 0x00, 0x08, 0x53, 0x40});  // single-press unlock
    CHECK(num("xvg.v.d.lock.rl") == 0 && num("xvg.v.d.lock.rr") == 1, "single-press unlock -> rl unlocked, rr locked");
    feed(0x583, {0x00, 0x00, 0x80, 0x04, 0x00, 0x08, 0x43, 0x40});  // all unlocked, rear left open
    CHECK(num("xvg.v.d.lock.rr") == 0 && num("ms_v_door_rl") == 1 && num("ms_v_door_fl") == 0,
          "all unlocked, rear driver side door open -> rr unlocked, v.d.rl open");

    // Bonnet: d[3] bit 7 is the switch; d[4] bit 0 follows 10 s later and stayed set after closing with
    // the ignition off (seen on the car).
    feed(0x65A, {0x00, 0x00, 0x00, 0x88, 0x00, 0x00, 0x3c, 0x00});  // release pulled: popped open
    CHECK(num("ms_v_door_hood") == 1, "bonnet released -> v.d.hood open at once");
    feed(0x65A, {0x00, 0x00, 0x00, 0x88, 0x01, 0x00, 0x3c, 0x00});  // 10 s later: d[4] bit 0 too
    CHECK(num("ms_v_door_hood") == 1, "d[4] bit 0 set as well -> still open");
    feed(0x65A, {0x00, 0x00, 0x00, 0x08, 0x01, 0x00, 0x3c, 0x00});  // closed, d[4] bit 0 still set
    CHECK(num("ms_v_door_hood") == 0, "bonnet closed, d[4] bit 0 still set -> v.d.hood closed");
    feed(0x65A, {0x00, 0x00, 0x00, 0x08, 0x00, 0x80, 0x3d, 0x00});
    CHECK(num("ms_v_door_hood") == 0, "both bits clear -> closed");

    // Side lights.
    feed(0x3D5, {0x00, 0x00, 0x40, 0x02, 0x04, 0x00, 0x00, 0x00});
    CHECK(num("xvg.v.e.sidelights") == 1, "light switch on side lights -> sidelights on");
    feed(0x3D5, {0x00, 0x00, 0x00, 0x02, 0x04, 0x00, 0x00, 0x00});
    CHECK(num("xvg.v.e.sidelights") == 0, "light switch off -> sidelights off");

    // Steering side: LHD as read on the test car, then RHD swaps every left / right pair.
    feed(0x32A, {0x1c, 0x01, 0x00, 0x40, 0x80, 0x02, 0x00, 0x00});  // d[5] bits 1-2 = 01
    CHECK(num("xvg.v.rhd") == 0, "0x32A d[5]=0x02 -> LHD");
    feed(0x32A, {0x1c, 0x01, 0x00, 0x40, 0x80, 0x04, 0x00, 0x00});  // d[5] bits 1-2 = 10
    CHECK(num("xvg.v.rhd") == 1, "0x32A d[5]=0x04 -> RHD");
    feed(0x3D0, {0x02, 0x00, 0x00, 0x73, 0x80, 0x00, 0x03, 0x00});  // driver's door: right on RHD
    CHECK(num("xvg.v.d.window.fr") == 58 && num("xvg.v.d.lock.fr") == 1, "RHD: driver's window / lock -> fr");
    feed(0x3CE, {0x00, 0x00, 0x00, 0xc8, 0x88, 0x10, 0x80, 0x00});  // rear driver side: right on RHD
    CHECK(num("xvg.v.d.window.rr") == 100, "RHD: rear driver side window -> rr");
    feed(0x583, {0x00, 0x00, 0x40, 0x01, 0x00, 0x08, 0x53, 0x40});  // driver's door open, rear driver side unlocked
    CHECK(num("ms_v_door_fr") == 1 && num("ms_v_door_fl") == 0, "RHD: driver's door open -> v.d.fr");
    CHECK(num("xvg.v.d.lock.rr") == 0 && num("xvg.v.d.lock.rl") == 1, "RHD: rear driver side unlocked -> rr");
    feed(0x32A, {0x1c, 0x01, 0x00, 0x40, 0x80, 0x00, 0x00, 0x00});  // d[5] bits 1-2 = 00: not a side
    CHECK(num("xvg.v.rhd") == 1, "0x32A side value 0 -> last side kept");

    delete v;
}

void test_speed_0xFD() {
    printf("\ntest_speed_0xFD\n");
    auto* v = make_vehicle();

    // Speed: bytes 4-5 little-endian * 0.01. 0xE803 = 1000 → 10.00 km/h
    auto f = make_frame(0xFD, {0x00, 0x00, 0x00, 0x00, 0xE8, 0x03, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(near(StandardMetrics.ms_v_pos_speed->AsFloat(), 10.0f), "Speed 10 km/h");

    delete v;
}

void test_gear_0x187_park() {
    printf("\ntest_gear_0x187 (PRNDL)\n");
    auto* v = make_vehicle();

    // Gear nibble is byte2 & 0x0F. 2 = Park
    auto f = make_frame(0x187, {0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_gear->AsValue() == 0, "Park → gear 0");

    // 3 = Reverse
    f = make_frame(0x187, {0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_gear->AsValue() == -1, "Reverse → gear -1");

    // 5 = Drive
    f = make_frame(0x187, {0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&f);
    CHECK(StandardMetrics.ms_v_env_gear->AsValue() == 1, "Drive → gear 1");

    delete v;
}

// 12V charging (v.e.charging12v): 0x187 d[1] bit 7 = HV system active (Motor_EV_01 HV_Bordnetz_aktiv).
// Evaluated in Ticker1, OR'ed with charge-in-progress and HVAC; cleared when KCAN goes idle.
void test_charging12v() {
    printf("\ntest_charging12v\n");
    auto* v = make_vehicle();
    auto tick = [v]() { static_cast<OvmsVehicle*>(v)->Ticker1(1); };

    auto f = make_frame(0x187, {0x00, 0x80, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00});  // HV active, Park
    v->IncomingFrameCan3(&f);
    tick();
    CHECK(StandardMetrics.ms_v_env_charging12v->AsBool(), "0x187 HV-active bit -> charging12v true");
    CHECK(StandardMetrics.ms_v_env_gear->AsValue() == 0, "gear decode unaffected (Park)");

    f = make_frame(0x187, {0x00, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00});      // HV inactive
    v->IncomingFrameCan3(&f);
    tick();
    CHECK(!StandardMetrics.ms_v_env_charging12v->AsBool(), "HV-active bit clear -> charging12v false");

    StandardMetrics.ms_v_charge_inprogress->SetValue(true);
    tick();
    CHECK(StandardMetrics.ms_v_env_charging12v->AsBool(), "HV charging -> charging12v true");
    StandardMetrics.ms_v_charge_inprogress->SetValue(false);

    StandardMetrics.ms_v_env_hvac->SetValue(true);
    tick();
    CHECK(StandardMetrics.ms_v_env_charging12v->AsBool(), "remote climate running -> charging12v true");
    StandardMetrics.ms_v_env_hvac->SetValue(false);

    f = make_frame(0x187, {0x00, 0x80, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00});      // HV active again
    v->IncomingFrameCan3(&f);
    tick();
    CHECK(StandardMetrics.ms_v_env_charging12v->AsBool(), "HV active again -> true");
    for (int i = 0; i < VWEGOLF_BUS_TIMEOUT_SECS + 1; i++) tick();                // KCAN goes silent
    CHECK(!StandardMetrics.ms_v_env_charging12v->AsBool(), "KCAN idle -> charging12v false");

    delete v;
}

// Car-state model (xvg.v.state, v.e.aux12v, poll state): passive evidence only. CHARGING / ON need their
// evidence for VWEGOLF_STATE_ENTRY_SECS; leaving them and every other change is immediate; a charging
// flag left set after both buses went quiet must not keep CHARGING.
void test_car_state() {
    printf("\ntest_car_state\n");
    auto* v = make_vehicle();
    const CAN_frame_t kl15_on  = make_frame(0x3C0, {0x00, 0x00, 0x03, 0x00});  // KL_S + KL_15
    const CAN_frame_t kl15_off = make_frame(0x3C0, {0x00, 0x00, 0x00, 0x00});
    const CAN_frame_t chg_on   = make_frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
    const CAN_frame_t chg_off  = make_frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
    // n seconds: optionally one frame on KCAN and / or FCAN, then Ticker1.
    auto sec = [v](const CAN_frame_t* kcan, const CAN_frame_t* fcan, int n = 1) {
        for (int i = 0; i < n; i++) {
            if (kcan) { CAN_frame_t f = *kcan; v->IncomingFrameCan3(&f); }
            if (fcan) { CAN_frame_t f = *fcan; v->IncomingFrameCan2(&f); }
            static_cast<OvmsVehicle*>(v)->Ticker1(1);
        }
    };
    auto state  = []() { return g_metrics.strings["xvg.v.state"]; };
    auto reason = []() { return g_metrics.strings["xvg.v.state.reason"]; };
    auto aux    = []() { return StandardMetrics.ms_v_env_aux12v->AsBool(); };
    auto poll   = [v]() { return static_cast<OvmsVehicle*>(v)->m_poll_state; };

    sec(nullptr, nullptr);
    CHECK(state() == "off" && !aux() && poll() == VWEGOLF_OFF, "boot, both buses silent -> off, aux12v off");
    CHECK(reason() == "KCAN and FCAN silent", "off reason");

    sec(&kl15_off, nullptr);
    CHECK(state() == "awake" && aux() && poll() == VWEGOLF_AWAKE, "KCAN frame -> awake at once, aux12v on");
    CHECK(reason() == "KCAN active", "awake reason: KCAN");

    sec(&kl15_on, nullptr, VWEGOLF_STATE_ENTRY_SECS - 1);
    CHECK(state() == "awake" && poll() == VWEGOLF_AWAKE, "ignition on: still awake before the entry delay");
    CHECK(reason() == "ignition on, pending", "pending reason while waiting");
    sec(&kl15_on, nullptr);
    CHECK(state() == "on" && poll() == VWEGOLF_ON && reason() == "ignition on", "ignition on for 30 s -> on");

    sec(&kl15_off, nullptr);
    CHECK(state() == "awake" && poll() == VWEGOLF_AWAKE, "ignition off -> awake at once");

    sec(&kl15_on, nullptr, 20);
    sec(&kl15_off, nullptr);
    sec(&kl15_on, nullptr, VWEGOLF_STATE_ENTRY_SECS - 1);
    CHECK(state() == "awake", "ignition off in between restarts the entry delay");
    sec(&kl15_on, nullptr);
    CHECK(state() == "on", "... then on after a full entry delay");

    // The tick after the last frame already counts as the first idle second (m_bus_idle_ticks).
    sec(&kl15_off, nullptr);
    sec(nullptr, nullptr, VWEGOLF_BUS_TIMEOUT_SECS - 2);
    CHECK(state() == "awake", "KCAN silent for less than the bus timeout -> still awake");
    sec(nullptr, nullptr);
    CHECK(state() == "off" && !aux() && poll() == VWEGOLF_OFF, "KCAN silent for the bus timeout -> off");

    // AC charging with KCAN asleep: FCAN carries 0x594.
    sec(nullptr, &chg_on);
    CHECK(state() == "awake" && reason() == "charging, FCAN (KCAN asleep), pending",
          "FCAN charging frame -> awake, charging pending");
    sec(nullptr, &chg_on, VWEGOLF_STATE_ENTRY_SECS - 1);
    CHECK(state() == "charging" && poll() == VWEGOLF_CHARGING && reason() == "charging, FCAN (KCAN asleep)",
          "charging for 30 s -> charging (from FCAN)");
    sec(nullptr, &chg_off);
    CHECK(state() == "awake" && reason() == "FCAN active (KCAN asleep)", "charge end -> awake at once");
    sec(nullptr, nullptr, VWEGOLF_BUS_TIMEOUT_SECS);
    CHECK(state() == "off", "FCAN silent -> off");

    // A charge that stops with both buses going quiet leaves the charging flag set (CCS design).
    sec(nullptr, &chg_on, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(state() == "charging", "charging again");
    sec(nullptr, nullptr, VWEGOLF_BUS_TIMEOUT_SECS);
    CHECK(StandardMetrics.ms_v_charge_inprogress->AsBool(), "charging flag still set after the buses went quiet");
    CHECK(state() == "off" && poll() == VWEGOLF_OFF, "... but no bus activity -> off");

    // FCAN frames count while KCAN is awake too (not decoded then), so KCAN falling asleep during an AC
    // charge leaves no gap.
    sec(&chg_off, &chg_off, 3);
    CHECK(state() == "awake" && reason() == "KCAN active", "both buses active -> awake (KCAN)");
    sec(nullptr, &chg_off, VWEGOLF_BUS_TIMEOUT_SECS);
    CHECK(state() == "awake" && reason() == "FCAN active (KCAN asleep)", "KCAN asleep, FCAN active -> still awake");

    // Ignition on while charging: CHARGING wins. Charging ends with the ignition still on: awake at once
    // (never straight from one polling state to the other), on after the entry delay.
    { CAN_frame_t f = kl15_on; v->IncomingFrameCan3(&f); }
    sec(&chg_on, nullptr, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(state() == "charging" && reason() == "charging, KCAN", "ignition on + charging -> charging");
    sec(&chg_off, nullptr);
    CHECK(state() == "awake" && reason() == "ignition on, pending", "charging ends, ignition on -> awake at once");
    sec(&chg_off, nullptr, VWEGOLF_STATE_ENTRY_SECS - 1);
    CHECK(state() == "on" && poll() == VWEGOLF_ON, "... then on after the entry delay");

    delete v;
}

// Outside temperature (v.e.temp), as the OEM telematics unit uses it: unfiltered 0x5E1 byte 0 while terminal 15
// is off, the cluster's filtered 0x6B7 byte 7 while it is on. 0x6B7 byte 6 bit 7 = invalid; raw 0xFD-0xFF rejected.
// Frames recorded on the car (0x5E1 / 0x6B7 at 14.0 and 16.5 °C; 0x3C0 byte 2 = 0x03 with the ignition on).
void test_outside_temperature() {
    printf("\ntest_outside_temperature\n");
    auto* v = make_vehicle();
    auto rx = [v](uint32_t id, std::initializer_list<uint8_t> b) {
        auto f = make_frame(id, b);
        v->IncomingFrameCan3(&f);
    };
    auto temp = []() { return StandardMetrics.ms_v_env_temp->AsFloat(); };

    // Terminal 15 off (as after a remote wake): the unfiltered sensor value counts, 0x6B7 does not.
    rx(0x5E1, {0x80, 0x2a, 0x00, 0x60, 0xfe, 0x00, 0x00, 0x00});
    CHECK(near(temp(), 14.0f), "KL15 off: 0x5E1 raw 0x80 -> 14.0 C");
    rx(0x6B7, {0x5c, 0x35, 0xf1, 0x07, 0x00, 0x7e, 0x00, 0x84});
    CHECK(near(temp(), 14.0f), "KL15 off: filtered 0x6B7 (16.0 C) ignored");
    rx(0x5E1, {0xfe, 0x2a, 0x00, 0x60, 0xfe, 0x00, 0x00, 0x00});
    CHECK(near(temp(), 14.0f), "KL15 off: 0x5E1 raw 0xFE (invalid) ignored");
    rx(0x5E1, {0xff, 0x2a, 0x00, 0x60, 0xfe, 0x00, 0x00, 0x00});
    CHECK(near(temp(), 14.0f), "KL15 off: 0x5E1 raw 0xFF (error) ignored");

    // Terminal 15 on: the filtered cluster value counts, 0x5E1 does not.
    rx(0x3C0, {0x00, 0x00, 0x03, 0x00});
    rx(0x6B7, {0x5c, 0x35, 0xe1, 0x07, 0x00, 0x7e, 0x80, 0x85});
    CHECK(near(temp(), 14.0f), "KL15 on: 0x6B7 with byte 6 bit 7 (invalid, first frame after wake) ignored");
    rx(0x6B7, {0x5c, 0x35, 0xf1, 0x07, 0x00, 0x7e, 0x00, 0x85});
    CHECK(near(temp(), 16.5f), "KL15 on: valid 0x6B7 raw 0x85 -> 16.5 C");
    rx(0x5E1, {0x80, 0x2a, 0x00, 0x60, 0xfe, 0x00, 0x00, 0x00});
    CHECK(near(temp(), 16.5f), "KL15 on: unfiltered 0x5E1 (14.0 C) ignored");
    rx(0x6B7, {0x5c, 0x35, 0xf1, 0x07, 0x00, 0x7e, 0x00, 0xfd});
    CHECK(near(temp(), 16.5f), "KL15 on: 0x6B7 raw 0xFD (unsupported) ignored");

    // Back to terminal 15 off: the sensor value takes over again.
    rx(0x3C0, {0x00, 0x00, 0x00, 0x00});
    rx(0x5E1, {0x80, 0x2a, 0x00, 0x60, 0xfe, 0x00, 0x00, 0x00});
    CHECK(near(temp(), 14.0f), "KL15 off again: 0x5E1 -> 14.0 C");

    // The odometer in 0x6B7 is still decoded whatever the temperature source.
    rx(0x6B7, {0x5c, 0x35, 0xf1, 0x07, 0x00, 0x7e, 0x00, 0x85});
    CHECK(StandardMetrics.ms_v_pos_odometer->AsFloat() > 0.0f, "0x6B7 odometer still decoded with KL15 off");

    delete v;
}

void test_vin_0x6B4() {
    printf("\ntest_vin_0x6B4\n");
    auto* v = make_vehicle();

    // VIN is split across 3 frames identified by byte0 (0, 1, 2).
    // Frame 0: bytes 5-7 = chars 0-2
    auto f0 = make_frame(0x6B4, {0x00, 0x00, 0x00, 0x00, 0x00, 'W', 'V', 'W'});
    v->IncomingFrameCan3(&f0);

    // Frame 1: bytes 1-7 = chars 3-9
    auto f1 = make_frame(0x6B4, {0x01, 'Z', 'Z', 'Z', '1', '2', '3', '4'});
    v->IncomingFrameCan3(&f1);

    // Frame 2: bytes 1-7 = chars 10-16
    auto f2 = make_frame(0x6B4, {0x02, '5', '6', '7', '8', '9', 'A', 'B'});
    v->IncomingFrameCan3(&f2);

    CHECK(StandardMetrics.ms_v_vin->AsValue() == "WVWZZZ123456789AB",
          "VIN assembled from 3 frames");

    delete v;
}

static void gps_send(OvmsVehicleVWeGolf* v, uint32_t id, uint64_t bits) {
    auto f = make_frame(id, {0, 0, 0, 0, 0, 0, 0, 0});
    f.data.u64 = bits;
    v->IncomingFrameCan3(&f);
}
// 0x484: DOP values in steps of 0.025 (10 bits, wrap like in the car), heading in steps of 0.1 degrees.
static void gps_precision(OvmsVehicleVWeGolf* v, uint64_t hdop, uint64_t vdop, uint64_t pdop, uint64_t heading = 0) {
    gps_send(v, 0x484, (vdop & 1023) | (hdop & 1023) << 20 | (pdop & 1023) << 40 | heading << 50 | 1ULL << 62);
}
static void gps_precision_good(OvmsVehicleVWeGolf* v, uint64_t heading = 0) {
    gps_precision(v, 36, 48, 60, heading);  // HDOP 0.9, VDOP 1.2, PDOP 1.5
}
// 0x485 with the altitude in steps of 2 m from -500 m.
static void gps_time(OvmsVehicleVWeGolf* v, uint64_t utc, uint64_t altitude = 267) {
    gps_send(v, 0x485, altitude << 20 | utc << 32);
}
// 0x486; the position is 60.148845 / 15.185286, negative for south / west.
static void gps_position(OvmsVehicleVWeGolf* v, uint64_t fix, uint64_t sats, bool south = false, bool west = false) {
    gps_send(v, 0x486, 60148845ULL | 15185286ULL << 27 | (uint64_t)south << 55 | (uint64_t)west << 56 | sats << 57 |
                           fix << 62);
}
static void gps_precision_placeholder(OvmsVehicleVWeGolf* v) {
    auto f = make_frame(0x484, {0xfe, 0xfb, 0xef, 0xbf, 0xff, 0xfe, 0xfb, 0x3f});
    v->IncomingFrameCan3(&f);
}
static void gps_placeholders(OvmsVehicleVWeGolf* v, bool second = false) {
    gps_precision_placeholder(v);
    auto f = second ? make_frame(0x485, {0x1e, 0x1e, 0xe0, 0xff, 0x00, 0x00, 0x00, 0x00})
                    : make_frame(0x485, {0x1e, 0x1e, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x0f});
    v->IncomingFrameCan3(&f);
    f = make_frame(0x486, {0xfe, 0xff, 0xff, 0xf7, 0xff, 0xff, 0xff, 0x3d});
    v->IncomingFrameCan3(&f);
}
// One second later: the ticker publishes the last values.
static void gps_tick(OvmsVehicleVWeGolf* v, int secs = 1) {
    for (int i = 0; i < secs; i++) {
        g_tick_count += 1000;
        static_cast<OvmsVehicle*>(v)->Ticker1(1);
    }
}
// One second in which the car sends the time, the position and publishes them.
static void gps_second(OvmsVehicleVWeGolf* v, uint64_t utc, uint64_t fix = 3, uint64_t sats = 8) {
    gps_time(v, utc);
    gps_position(v, fix, sats);
    gps_tick(v);
}
// The car repeats its last time.
static void gps_repeat(OvmsVehicleVWeGolf* v, int secs) {
    for (int i = 0; i < secs; i++) {
        gps_position(v, 3, 8);
        gps_tick(v);
    }
}
static bool gps_at(float lat, float lon) {
    return near(StandardMetrics.ms_v_pos_latitude->AsFloat(), lat, 0.000001f) &&
           near(StandardMetrics.ms_v_pos_longitude->AsFloat(), lon, 0.000001f);
}
static bool gps_lock() { return StandardMetrics.ms_v_pos_gpslock->AsBool(); }
static int gps_quality() { return StandardMetrics.ms_v_pos_gpssq->AsInt(); }
static bool gps_no_lock() { return !gps_lock() && gps_quality() == 0; }

static const uint32_t GPS_UTC = 1750000000;

// Car with a good fix: the time has advanced once, the last one is GPS_UTC.
static OvmsVehicleVWeGolf* gps_make_fixed() {
    auto* v = make_vehicle();
    gps_precision_good(v);
    gps_second(v, GPS_UTC - 1);
    gps_second(v, GPS_UTC);
    return v;
}

void test_gps_position() {
    printf("\ntest_gps_position\n");
    auto* v = make_vehicle();
    StandardMetrics.ms_v_pos_speed->SetValue(50);
    // Real frame, checked against a separate GPS receiver: 3D fix, 8 satellites.
    auto f = make_frame(0x486, {0x6d, 0xcc, 0x95, 0x33, 0xac, 0x3d, 0x07, 0xd0});
    gps_precision_good(v, 2705);
    gps_time(v, GPS_UTC - 1);
    v->IncomingFrameCan3(&f);
    CHECK(g_metrics.write_count("ms_v_pos_latitude") == 0 && g_metrics.write_count("ms_v_pos_gpsmode") == 0,
          "the CAN task publishes nothing itself");
    gps_tick(v);
    gps_time(v, GPS_UTC);
    v->IncomingFrameCan3(&f);
    gps_tick(v);
    CHECK(gps_at(60.148845f, 15.185286f), "position");
    CHECK(gps_lock(), "lock with a 3D fix");
    CHECK(StandardMetrics.ms_v_pos_satcount->AsInt() == 8, "8 satellites");
    CHECK(near(StandardMetrics.ms_v_pos_gpshdop->AsFloat(), 0.9f), "HDOP 0.9");
    CHECK(gps_quality() == 77, "quality (8 - 1) / 0.9 * 10 = 77 %");
    CHECK(near(StandardMetrics.ms_v_pos_altitude->AsFloat(), 34), "altitude 34 m");
    CHECK(near(StandardMetrics.ms_v_pos_direction->AsFloat(), 270.5f), "heading 270.5 degrees");
    CHECK(StandardMetrics.ms_v_pos_gpstime->AsValue() == GPS_UTC, "GPS time = UTC time of the car");
    CHECK(StandardMetrics.ms_v_pos_gpsmode->AsString() == "CAR", "source label");
    auto& o = g_metrics.order;
    CHECK(o["ms_v_pos_latitude"] < o["ms_v_pos_gpstime"] && o["ms_v_pos_longitude"] < o["ms_v_pos_gpstime"] &&
              o["ms_v_pos_gpstime"] < o["ms_v_pos_gpssq"] && o["ms_v_pos_gpssq"] < o["ms_v_pos_gpslock"],
          "order: position, time, quality, lock");

    gps_position(v, 3, 8, true, false);
    gps_tick(v);
    CHECK(gps_at(-60.148845f, 15.185286f), "south");
    gps_position(v, 3, 8, false, true);
    gps_tick(v);
    CHECK(gps_at(60.148845f, -15.185286f), "west");

    gps_time(v, GPS_UTC + 1, 300);
    gps_position(v, 2, 3);
    gps_tick(v);
    CHECK(gps_lock(), "lock with a 2D fix");
    CHECK(near(StandardMetrics.ms_v_pos_altitude->AsFloat(), 34), "no altitude from a 2D fix");

    StandardMetrics.ms_v_pos_speed->SetValue(4);
    gps_precision_good(v, 900);
    gps_position(v, 3, 8);
    gps_tick(v);
    CHECK(near(StandardMetrics.ms_v_pos_direction->AsFloat(), 270.5f), "heading kept below 5 km/h");
    delete v;
}

void test_gps_no_fix() {
    printf("\ntest_gps_no_fix\n");
    auto* v = make_vehicle();
    StandardMetrics.ms_v_pos_latitude->SetValue(52);
    StandardMetrics.ms_v_pos_longitude->SetValue(13);
    auto kept = [] { return gps_at(52, 13) && g_metrics.write_count("ms_v_pos_gpstime") == 0; };
    gps_placeholders(v);
    gps_tick(v);
    CHECK(gps_no_lock() && kept(), "first placeholders: no lock, position kept");
    gps_placeholders(v, true);
    gps_tick(v);
    CHECK(gps_no_lock() && kept(), "second placeholders: no lock, position kept");
    CHECK(StandardMetrics.ms_v_pos_satcount->AsInt() == 0, "placeholders: the 30 satellites are not real");
    CHECK(g_metrics.write_count("ms_v_pos_gpshdop") == 0 && g_metrics.write_count("ms_v_pos_direction") == 0,
          "placeholders: no HDOP, no heading");

    // First real values after a wake: valid coordinates, but fix type 1 and no satellites.
    auto f = make_frame(0x484, {0x9f, 0x7f, 0xfe, 0xf9, 0xe7, 0x9f, 0x03, 0x40});
    v->IncomingFrameCan3(&f);
    uint32_t utc = GPS_UTC;
    auto second = [&](int fix, int sats) { gps_second(v, ++utc, fix, sats); };
    second(1, 0);
    second(1, 0);
    CHECK(gps_no_lock() && kept(), "fix type 1 without satellites: no lock, position kept");
    second(1, 5);
    CHECK(gps_no_lock() && kept(), "fix type 1 with 5 satellites: no lock, position kept");
    CHECK(StandardMetrics.ms_v_pos_satcount->AsInt() == 5, "satellites shown without a fix");
    second(2, 0);
    CHECK(gps_no_lock() && kept(), "fix type 2 without satellites: no lock, position kept");

    gps_precision_good(v);
    second(3, 8);
    CHECK(gps_lock() && gps_quality() == 77, "fix: lock, quality good");
    second(1, 2);
    CHECK(gps_no_lock(), "fix lost: no lock, quality 0");
    CHECK(gps_at(60.148845f, 15.185286f), "fix lost: last position kept");
    delete v;
}

void test_gps_quality() {
    printf("\ntest_gps_quality\n");
    auto* v = gps_make_fixed();
    CHECK(gps_quality() == 77, "HDOP 0.9 with 8 satellites: 77 %");
    uint32_t utc = GPS_UTC;
    auto quality = [&](uint64_t hdop, uint64_t vdop, uint64_t pdop) {
        g_metrics.writes.clear();
        gps_precision(v, hdop, vdop, pdop);
        gps_second(v, ++utc);
        return gps_quality();
    };
    CHECK(quality(36, 48, 64) == 77, "HDOP 0.9, VDOP 1.2, PDOP 1.6 (rounded to 0.1): 77 %");
    CHECK(quality(80, 120, 144) == 35, "HDOP 2.0, VDOP 3.0, PDOP 3.6: 35 %");
    // In the frame: HDOP 1.0 (from 26.6), VDOP 14.3 (39.9), PDOP 22.35 (47.95).
    CHECK(quality(1064, 1596, 1918) == 0 && gps_lock(), "HDOP 26.6 wrapped to 1.0: quality 0");
    CHECK(g_metrics.write_count("ms_v_pos_gpshdop") == 0, "wrapped HDOP not published");
    CHECK(quality(3999, 3999, 3999) == 0, "99.99 of a receiver without a solution: quality 0");
    CHECK(quality(0, 0, 0) == 0, "all DOP values 0: quality 0");
    CHECK(quality(36, 48, 60) == 77, "good values again: 77 %");
    gps_precision_placeholder(v);
    gps_tick(v);
    CHECK(gps_lock() && gps_quality() == 0, "0x484 with placeholders: lock, quality 0");

    // ovms_location checks the position when the time is written: the quality must fit at that moment.
    auto& o = g_metrics.order;
    quality(80, 120, 144);
    CHECK(gps_quality() == 35 && o["ms_v_pos_gpstime"] < o["ms_v_pos_gpssq"], "quality rises: time first");
    quality(36, 48, 60);
    CHECK(gps_quality() == 77 && o["ms_v_pos_gpstime"] < o["ms_v_pos_gpssq"], "quality rises to good: time first");
    quality(1064, 1596, 1918);
    CHECK(gps_quality() == 0 && o["ms_v_pos_gpssq"] < o["ms_v_pos_gpstime"], "quality falls: quality first");
    // The modem GPS has stopped sending with a good quality, the car takes over with a poor one.
    StandardMetrics.ms_v_pos_gpssq->SetValue(80);
    StandardMetrics.ms_v_pos_gpsmode->SetValue("AA");
    g_tick_count += VWEGOLF_GPS_MODEM_SECS * 1000;
    quality(80, 120, 144);
    CHECK(gps_quality() == 35 && o["ms_v_pos_gpssq"] < o["ms_v_pos_gpstime"],
          "car takes over with a lower quality: quality first");
    delete v;
}

void test_gps_time() {
    printf("\ntest_gps_time\n");
    auto* v = make_vehicle();
    gps_precision_good(v);
    // Repeated old frames after a module start: the time never advances.
    for (int i = 0; i < 8; i++) gps_second(v, GPS_UTC);
    CHECK(g_metrics.write_count("ms_v_pos_gpstime") == 0 && gps_no_lock(),
          "repeated frames after a start: never a lock");
    CHECK(g_metrics.write_count("ms_v_pos_latitude") == 0, "repeated frames after a start: no position");
    gps_second(v, GPS_UTC + 1);
    CHECK(gps_lock(), "time advances: lock");
    gps_repeat(v, 5);
    CHECK(gps_lock(), "same time for 5 s: still a lock");
    gps_repeat(v, 1);
    CHECK(gps_no_lock(), "same time for more than 5 s: no lock");
    // A newer position from the modem GPS, which then stops.
    StandardMetrics.ms_v_pos_latitude->SetValue(52);
    StandardMetrics.ms_v_pos_longitude->SetValue(13);
    StandardMetrics.ms_v_pos_gpsmode->SetValue("");
    gps_repeat(v, 5);
    CHECK(gps_at(52, 13), "repeated frames do not overwrite a newer position");
    gps_second(v, GPS_UTC + 8);
    CHECK(gps_lock() && gps_at(60.148845f, 15.185286f), "time advances again: lock and position");
    delete v;

    // A car without 0x485, or with the time always 0: position without a lock.
    v = make_vehicle();
    gps_repeat(v, 3);
    CHECK(gps_at(60.148845f, 15.185286f) && gps_no_lock(), "no GPS time from the car: position, no lock");
    delete v;
}

void test_gps_frames_stop() {
    printf("\ntest_gps_frames_stop\n");
    auto* v = gps_make_fixed();
    auto other = make_frame(0x3C0, {0, 0, 0, 0});  // the rest of KCAN keeps running
    for (int i = 0; i < 4; i++) {
        v->IncomingFrameCan3(&other);
        gps_tick(v);
    }
    CHECK(gps_lock(), "no GPS frames for 5 s: still a lock");
    v->IncomingFrameCan3(&other);
    gps_tick(v);
    CHECK(gps_no_lock(), "GPS frames stop while KCAN is awake: no lock, quality 0");
    CHECK(gps_at(60.148845f, 15.185286f), "position kept");
    g_metrics.writes.clear();
    gps_tick(v, 20);
    CHECK(g_metrics.write_count("ms_v_pos_gpslock") == 0, "car asleep: written only once, so it can go stale");

    // Modem GPS while the car sleeps, then the vehicle module is stopped: its values are left alone.
    StandardMetrics.ms_v_pos_gpsmode->SetValue("AA");
    StandardMetrics.ms_v_pos_gpssq->SetValue(80);
    StandardMetrics.ms_v_pos_gpslock->SetValue(true);
    gps_tick(v, 20);
    CHECK(gps_lock() && gps_quality() == 80, "car asleep: modem values kept");
    delete v;
    CHECK(gps_lock() && gps_quality() == 80, "module stopped: modem values kept");

    v = gps_make_fixed();
    CHECK(gps_lock(), "lock before the module is stopped");
    delete v;
    CHECK(gps_no_lock(), "module stopped with the car's GPS: no lock");
}

void test_gps_modem() {
    printf("\ntest_gps_modem\n");
    auto* v = gps_make_fixed();
    uint32_t utc = GPS_UTC;
    // The modem writes its values with this mode, then the car sends a good fix.
    auto second = [&](const char* mode, bool lock) {
        StandardMetrics.ms_v_pos_gpssq->SetValue(lock ? 80 : 0);
        StandardMetrics.ms_v_pos_gpslock->SetValue(lock);
        StandardMetrics.ms_v_pos_gpsmode->SetValue(mode);
        g_metrics.writes.clear();
        gps_second(v, ++utc);
    };
    auto written = [](const char* name) { return g_metrics.write_count(std::string("ms_v_pos_") + name) != 0; };
    second("AA", true);
    CHECK(!written("latitude") && !written("gpslock") && !written("gpsmode") && gps_quality() == 80,
          "modem has a fix: the car writes nothing");
    for (int i = 1; i < VWEGOLF_GPS_MODEM_SECS; i++) gps_second(v, ++utc);
    CHECK(!written("latitude"), "modem fix 20 s old: still the modem");
    gps_second(v, ++utc);
    CHECK(written("latitude") && gps_quality() == 77 && StandardMetrics.ms_v_pos_gpsmode->AsString() == "CAR",
          "modem fix older than 20 s: the car takes over");
    second("AN", true);
    CHECK(!written("latitude"), "modem has a fix again: the modem wins");

    // The modem had its last fix one second ago, then reports "no fix" all the time.
    bool quiet = true;
    for (int i = 1; i < VWEGOLF_GPS_MODEM_SECS; i++) {
        second("NN", false);
        quiet = quiet && !written("latitude") && !written("gpslock") && !written("gpsmode") && !written("gpstime");
    }
    CHECK(quiet && gps_no_lock(), "modem without a fix for up to 20 s: the car writes nothing");
    bool car = true;
    for (int i = 0; i < 30; i++) {
        second("NN", false);
        car = car && written("latitude") && written("gpstime") && gps_lock() && gps_quality() == 77;
    }
    CHECK(car, "modem keeps reporting no fix: the car takes over after 20 s and stays the source");
    gps_second(v, ++utc);
    second("NN", false);
    CHECK(gps_lock() && gps_quality() == 77 && StandardMetrics.ms_v_pos_gpsmode->AsString() == "CAR",
          "a single no fix report while the car is the source: lock back in the same second");
    second("AA", true);
    CHECK(!written("latitude") && gps_quality() == 80, "modem has a fix again after no fix: the modem wins");
    second("", false);
    CHECK(gps_lock() && gps_quality() == 77, "modem GPS stopped: the car takes over");
    gps_placeholders(v);
    StandardMetrics.ms_v_pos_gpsmode->SetValue("AA");
    StandardMetrics.ms_v_pos_gpslock->SetValue(true);
    gps_tick(v);
    CHECK(gps_lock(), "placeholders from the car do not clear the lock of the modem");
    delete v;
}

// ---------------------------------------------------------------------------
// Sentinel filter tests
// ---------------------------------------------------------------------------
// Each frame below carries the "not ready" sentinel value from real startup
// captures (logs-capture2.md). The decoder must discard it; the pre-seeded
// good value must survive unchanged.

void test_sentinel_filters() {
    printf("\ntest_sentinel_filters\n");

    // 0x131 SoC — d[3]=0xFE sentinel (decodes to 127%)
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_bat_soc->SetValue(55.0f);
        auto f = make_frame(0x131, {0x00, 0x00, 0x00, 0xFE, 0x00, 0x00, 0x00, 0x00});
        v->IncomingFrameCan3(&f);
        CHECK(near(StandardMetrics.ms_v_bat_soc->AsFloat(), 55.0f),
              "0x131 SoC not overwritten by 0xFE sentinel");
        delete v;
    }

    // 0x191 BMS — d[2]=0xFF sentinel (decodes to I=2047A, V=1023.5V)
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_bat_current->SetValue(10.0f);
        StandardMetrics.ms_v_bat_voltage->SetValue(350.0f);
        auto f = make_frame(0x191, {0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00});
        v->IncomingFrameCan2(&f);
        CHECK(near(StandardMetrics.ms_v_bat_current->AsFloat(), 10.0f),
              "0x191 bat_current not overwritten by 0xFF sentinel");
        CHECK(near(StandardMetrics.ms_v_bat_voltage->AsFloat(), 350.0f),
              "0x191 bat_voltage not overwritten by 0xFF sentinel");
        delete v;
    }

    // 0x59E bat_temp — d[2]=0xFE sentinel (decodes to 87°C)
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_bat_temp->SetValue(25.0f);
        auto f = make_frame(0x59E, {0x00, 0x00, 0xFE, 0x00, 0x00, 0x00, 0x00, 0x00});
        v->IncomingFrameCan3(&f);
        CHECK(near(StandardMetrics.ms_v_bat_temp->AsFloat(), 25.0f),
              "0x59E bat_temp not overwritten by 0xFE sentinel");
        delete v;
    }

    // 0x5CA bat_capacity — (d[2]&0x7F)==0x7F sentinel (decodes to ~102 kWh)
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_bat_capacity->SetValue(35.0f);
        auto f = make_frame(0x5CA, {0x00, 0x00, 0x7F, 0x00, 0x00, 0x00, 0x00, 0x00});
        v->IncomingFrameCan3(&f);
        CHECK(near(StandardMetrics.ms_v_bat_capacity->AsFloat(), 35.0f),
              "0x5CA bat_capacity not overwritten by 0x7F sentinel");
        delete v;
    }

    // 0x5EA cabin temp — 10-bit raw >=0x3FE sentinel (decodes to ~62°C)
    // raw = ((d[6]&0xfc)>>2) | ((d[7]&0xf)<<6). Set d[6]=0xFC, d[7]=0x0F → raw=0x3FF.
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_env_cabintemp->SetValue(20.0f);
        auto f = make_frame(0x5EA, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFC, 0x0F});
        v->IncomingFrameCan3(&f);
        CHECK(near(StandardMetrics.ms_v_env_cabintemp->AsFloat(), 20.0f),
              "0x5EA cabin_temp not overwritten by 0x3FF sentinel");
        delete v;
    }

    // 0x5F5 ranges — first frame after a wake (recorded): 0x7FE in both ranges (decodes to 2046 km)
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_bat_range_est->SetValue(134.0f);
        StandardMetrics.ms_v_bat_range_full->SetValue(188.0f);
        auto f = make_frame(0x5F5, {0xFE, 0x07, 0xF8, 0xDF, 0xFF, 0xFF, 0xC7, 0xFF});
        v->IncomingFrameCan3(&f);
        CHECK(near(StandardMetrics.ms_v_bat_range_est->AsFloat(), 134.0f),
              "0x5F5 range_est not overwritten by 0x7FE placeholder");
        CHECK(near(StandardMetrics.ms_v_bat_range_full->AsFloat(), 188.0f),
              "0x5F5 range_full not overwritten by 0x7FE placeholder");
        delete v;
    }
}

// Ranges: 0x5F5 (range now, range with a full battery), 0x5F7 (display unit) and the SOC. Recorded frames.
void test_range() {
    printf("\ntest_range\n");
    auto* v = make_vehicle();
    auto feed = [v](uint32_t id, std::initializer_list<uint8_t> bytes) { feed_kcan(v, id, bytes); };
    auto est   = [] { return StandardMetrics.ms_v_bat_range_est->AsFloat(); };
    auto full  = [] { return StandardMetrics.ms_v_bat_range_full->AsFloat(); };
    auto ideal = [] { return StandardMetrics.ms_v_bat_range_ideal->AsFloat(); };

    feed(0x5F7, {0x80, 0x42, 0x14, 0xa2, 0xff, 0xfd, 0xe7, 0xff});
    CHECK(!StandardMetrics.ms_v_bat_range_full->IsDefined(), "0x5F7 before the first 0x5F5 -> no full range");
    feed(0x5F5, {0xbc, 0x00, 0x90, 0xc0, 0x10, 0x97, 0xc8, 0x10});
    CHECK(near(est(), 134) && near(full(), 188), "0x5F5 -> 134 km now, 188 km with a full battery");
    CHECK(!StandardMetrics.ms_v_bat_range_ideal->IsDefined(), "SOC not known yet -> no ideal range");
    feed(0x131, {0x00, 0x00, 0x00, 0x8f, 0x00, 0x00, 0xd0, 0xff});
    CHECK(near(ideal(), 134.42f), "SOC 71.5 % -> ideal range 134.4 km");

    // Display changed to miles: only the full range changes the unit, 0x5F7 follows 0.1 s after 0x5F5.
    feed(0x5F5, {0xbe, 0x00, 0x90, 0x60, 0x11, 0x96, 0x68, 0x11});
    CHECK(near(est(), 139) && near(full(), 190), "0x5F5 in km -> 139 km now, 190 km full");
    feed(0x5F5, {0x76, 0x00, 0x90, 0x60, 0x11, 0x96, 0x68, 0x11});
    feed(0x5F7, {0x40, 0x2b, 0x58, 0xa1, 0xff, 0xfd, 0xe7, 0xff});
    CHECK(near(est(), 139) && near(full(), 189.9f, 0.1f), "display in miles -> still 139 km now, 118 mi = 189.9 km full");
    CHECK(near(ideal(), 135.78f, 0.1f), "display in miles -> ideal range from the converted value");

    // First frame after a wake: placeholder, its unit bit (0) says nothing.
    feed(0x5F7, {0x00, 0xff, 0xfb, 0xdf, 0xff, 0xfe, 0xe7, 0xff});
    feed(0x5F5, {0x76, 0x00, 0x90, 0x60, 0x11, 0x96, 0x68, 0x11});
    CHECK(near(full(), 189.9f, 0.1f), "0x5F7 placeholder -> unit kept");
    feed(0x5F5, {0xbe, 0x00, 0x90, 0x60, 0x11, 0x96, 0x68, 0x11});
    feed(0x5F7, {0x80, 0x45, 0x2c, 0xa2, 0xff, 0xfd, 0xe7, 0xff});
    CHECK(near(full(), 190), "display back to km -> 190 km");

    delete v;
}

// DC-DC converter, 0x3B1. Recorded frames.
void test_dcdc_0x3B1() {
    printf("\ntest_dcdc_0x3B1\n");
    auto* v = make_vehicle();
    auto feed = [v](std::initializer_list<uint8_t> bytes) { feed_kcan(v, 0x3B1, bytes); };
    auto tick = [v]() { static_cast<OvmsVehicle*>(v)->Ticker1(1); };
    auto volts = [] { return StandardMetrics.ms_v_charge_12v_voltage->AsFloat(); };
    auto amps  = [] { return StandardMetrics.ms_v_charge_12v_current->AsFloat(); };
    auto watts = [] { return StandardMetrics.ms_v_charge_12v_power->AsFloat(); };

    // After a wake: placeholder voltage in three frames, placeholder current only in the first.
    feed({0x00, 0xe0, 0xbf, 0xff, 0xfe, 0x84, 0xff, 0xfe});
    feed({0x00, 0xf0, 0xdf, 0x7f, 0xfe, 0x84, 0xff, 0x00});
    feed({0x00, 0xf0, 0xdf, 0x7f, 0xfe, 0x84, 0x7f, 0x00});
    CHECK(!StandardMetrics.ms_v_charge_12v_voltage->IsDefined() &&
          !StandardMetrics.ms_v_charge_12v_current->IsDefined(), "placeholders after a wake -> no values");
    feed({0x00, 0xf0, 0xdf, 0x7f, 0x7b, 0x84, 0x7f, 0x00});
    CHECK(near(volts(), 12.3f) && near(amps(), 0) && near(watts(), 0), "converter off -> 12.3 V, 0 A");
    feed({0x41, 0xf5, 0xa0, 0xb6, 0x84, 0x20, 0x80, 0x10});
    CHECK(near(volts(), 13.2f) && near(amps(), 16) && near(watts(), 211.2f, 0.1f), "ignition on -> 13.2 V, 16 A, 211 W");

    // KCAN goes to sleep during a charge: last values kept. Charge over, KCAN still asleep: no current.
    StandardMetrics.ms_v_charge_inprogress->SetValue(true);
    for (int i = 0; i < 30; i++) tick();
    CHECK(near(amps(), 16) && near(watts(), 211.2f, 0.1f), "KCAN asleep during a charge -> last values kept");
    StandardMetrics.ms_v_charge_inprogress->SetValue(false);
    tick();
    CHECK(near(amps(), 0) && near(watts(), 0) && near(volts(), 13.2f), "charge over, KCAN asleep -> 0 A, 0 W");
    const int writes = g_metrics.write_count("ms_v_charge_12v_current");
    tick();
    CHECK(g_metrics.write_count("ms_v_charge_12v_current") == writes, "KCAN asleep, already 0 A -> not set again");

    // KCAN awake without a charge: the value of the car counts.
    feed({0x41, 0xf5, 0xa0, 0xb6, 0x84, 0x20, 0x80, 0x10});
    tick();
    CHECK(near(amps(), 16), "KCAN awake -> value of the car kept");

    delete v;
}

// Blower, air recirculation and air direction, BAP device 0x01 on 0x17330110. Recorded frames.
void test_clima_bap() {
    printf("\ntest_clima_bap\n");
    auto* v = make_vehicle();
    auto feed = [v](std::initializer_list<uint8_t> bytes) { feed_kcan(v, 0x17330110, bytes); };
    auto fan    = [] { return StandardMetrics.ms_v_env_cabinfan->AsInt(); };
    auto intake = [] { return StandardMetrics.ms_v_env_cabinintake->AsString(); };
    auto vent   = [] { return StandardMetrics.ms_v_env_cabinvent->AsString(); };

    static const int percent[8] = {0, 14, 29, 43, 57, 71, 86, 100};
    bool steps = true;
    for (uint8_t step = 0; step <= 7; step++) {
        feed({0x40, 0x5c, step});
        steps = steps && fan() == percent[step];
    }
    CHECK(steps, "blower step 0-7 -> 0, 14, 29, 43, 57, 71, 86, 100 %");
    feed({0x40, 0x5c, 0x08});
    feed({0x10, 0x5c});
    CHECK(fan() == 100, "step out of range / not a status -> value kept");
    feed({0x30, 0x5c, 0x00});
    CHECK(fan() == 0, "heartbeat, blower off -> 0 %");

    feed({0x40, 0x50, 0x01});
    CHECK(intake() == "recirc", "recirculation on -> recirc");
    feed({0x30, 0x50, 0x00});
    CHECK(intake() == "fresh", "recirculation off -> fresh");

    auto dir = [&](uint8_t screen, uint8_t face, uint8_t feet, uint8_t flags) {
        feed({0x40, 0x5e, screen, face, feet, flags, 0x00});
        return vent();
    };
    CHECK(dir(0x0c, 0, 0, 0) == "screen" && dir(0, 0x0c, 0, 0) == "face" && dir(0, 0, 0x0c, 0) == "feet",
          "one direction");
    CHECK(dir(0, 0x0c, 0x0c, 0) == "face,feet" && dir(0x0c, 0, 0x0c, 0) == "screen,feet" &&
          dir(0x0c, 0x0c, 0x0c, 0) == "screen,face,feet", "more than one direction");
    CHECK(dir(0, 0, 0, 0x03) == "auto" && dir(0, 0, 0, 0x01) == "auto", "controlled by the car -> auto");
    CHECK(dir(0, 0x0c, 0x0c, 0x01) == "face,feet", "automatic flag along with a direction -> the direction");

    delete v;
}

// Low beam and side lights, 0x3D5. Recorded frames.
void test_headlights_0x3D5() {
    printf("\ntest_headlights_0x3D5\n");
    auto* v = make_vehicle();
    auto low  = [] { return StandardMetrics.ms_v_env_headlights->AsBool(); };
    auto side = [] { return num("xvg.v.e.sidelights") != 0; };
    auto feed = [v](std::initializer_list<uint8_t> bytes) { feed_kcan(v, 0x3D5, bytes); };
    feed({0x12, 0x08, 0x00, 0x04, 0x04, 0x00, 0x00, 0x00});
    CHECK(!low() && !side(), "daytime lights -> low beam off, side lights off");
    feed({0x92, 0x40, 0x40, 0x00, 0x04, 0x00, 0x00, 0x00});
    CHECK(!low() && side(), "side lights -> low beam off");
    feed({0x21, 0xc8, 0x40, 0x00, 0x04, 0x00, 0x00, 0x00});
    CHECK(low() && side(), "low beam -> on, side lights on too");
    feed({0xd5, 0xc5, 0x40, 0x00, 0x06, 0x00, 0x00, 0x00});
    CHECK(low(), "high beam -> low beam on");
    delete v;
}

// Next inspection, BAP device 0x12 on 0x17331210. Recorded frames, except the overdue and the "no data" ones.
void test_service_bap() {
    printf("\ntest_service_bap\n");
    auto* v = make_vehicle();
    auto feed = [v](std::initializer_list<uint8_t> bytes) { feed_kcan(v, 0x17331210, bytes); };
    auto km = [] { return StandardMetrics.ms_v_env_service_range->AsInt(); };
    auto due = [](const char* date) {
        const time_t t = (time_t)StandardMetrics.ms_v_env_service_time->AsValue();
        struct tm tm;
        localtime_r(&t, &tm);
        char buf[20];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
        return std::string(buf) == std::string(date) + " 12:00";
    };
    auto new_year = [](int hour) {  // 2027-01-01, local time
        struct tm tm = {};
        tm.tm_year = 2027 - 1900; tm.tm_mday = 1; tm.tm_hour = hour; tm.tm_isdst = -1;
        return mktime(&tm);
    };

    feed({0x34, 0x92, 0x00, 0xbd, 0x00});
    feed({0x34, 0x92, 0x10, 0xbd, 0x00});
    feed({0x34, 0x92, 0x20, 0xff, 0xff});
    feed({0x34, 0x92, 0x20});
    feed({0x14, 0x92, 0x20, 0xbd, 0x00});
    CHECK(!StandardMetrics.ms_v_env_service_range->IsDefined(),
          "distance undefined / not calculated / out of range / too short / not a status -> no value");
    feed({0x34, 0x92, 0x20, 0xbd, 0x00});
    CHECK(km() == 18900, "inspection in 18900 km");
    feed({0x44, 0x92, 0x21, 0x75, 0x00});
    CHECK(km() >= 18828 && km() <= 18830, "display in miles: 11700 mi = 18829 km");
    feed({0x34, 0x92, 0x30, 0x0c, 0x00});
    CHECK(km() == -1200, "overdue by 1200 km -> negative");

    const time_t before = vwegolf_test_wall_time;
    vwegolf_test_wall_time = 1000;
    feed({0x34, 0x93, 0x02, 0xad, 0x02});
    CHECK(!StandardMetrics.ms_v_env_service_time->IsDefined(), "clock not set -> no date");
    vwegolf_test_wall_time = new_year(0);
    feed({0x34, 0x93, 0x02, 0xad, 0x02});
    CHECK(due("2028-11-16"), "685 days from 2027-01-01 -> 2028-11-16 12:00");
    vwegolf_test_wall_time = new_year(23);
    feed({0x34, 0x93, 0x02, 0xad, 0x02});
    CHECK(due("2028-11-16"), "same date at the end of the day");
    feed({0x34, 0x93, 0x01, 0x00, 0x00});
    CHECK(due("2028-11-16"), "not calculated -> date kept");
    feed({0x34, 0x93, 0x03, 0x05, 0x00});
    CHECK(due("2026-12-27"), "overdue by 5 days -> date in the past");
    vwegolf_test_wall_time = before;

    delete v;
}

// ---------------------------------------------------------------------------
// Charge current / power mirroring (0x191 from FCAN while charging, gated by 0x594)
// ---------------------------------------------------------------------------
void test_charge_current_0x191() {
    printf("\ntest_charge_current_0x191\n");

    // Real on-car capture bytes (mid-charge): 0x191 d1=0x30 d2=0x81 d3=0x00 d4=0x05
    // decode -> I = 2047 - ((0x30&0xf0)>>4 | (0x81<<4)) = 2047 - 2067 = -20 A (charge),
    //           V = (0x00 | (0x05&0xf)<<8) * 0.25 = 1280 * 0.25 = 320.0 V,
    //           P = 320 * -20 / 1000 = -6.4 kW. Charge side flips the sign: +20 A / +6.4 kW.
    auto charge_frame = make_frame(0x191, {0x00, 0x30, 0x81, 0x00, 0x05, 0x00, 0x00, 0x00});

    // Not charging yet: 0x191 must NOT touch the charge metrics.
    {
        auto* v = make_vehicle();
        v->IncomingFrameCan2(&charge_frame);
        CHECK(near(StandardMetrics.ms_v_bat_current->AsFloat(), -20.0f), "0x191 bat_current -20 A");
        CHECK(near(StandardMetrics.ms_v_charge_current->AsFloat(), 0.0f),
              "charge_current stays 0 A when not charging");
        CHECK(near(StandardMetrics.ms_v_charge_power->AsFloat(), 0.0f),
              "charge_power stays 0 kW when not charging");
        delete v;
    }

    // Charging (0x594 d[3] bit5 set) then 0x191: charge current/power mirror the pack, sign flipped.
    {
        auto* v = make_vehicle();
        // Real steady-charge 0x594 capture: d[3]=0xA3, bit5 set = charging.
        auto on = make_frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
        v->IncomingFrameCan3(&on);
        CHECK(StandardMetrics.ms_v_charge_inprogress->AsBool(), "0x594 sets charge in progress");
        v->IncomingFrameCan2(&charge_frame);
        CHECK(near(StandardMetrics.ms_v_charge_current->AsFloat(), 20.0f),
              "charge_current +20 A while charging");
        CHECK(near(StandardMetrics.ms_v_charge_power->AsFloat(), 6.4f),
              "charge_power +6.4 kW while charging");

        // Charge ends: 0x594 with bit5 clear (d[3]=0x03) zeroes the charge metrics.
        auto off = make_frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
        v->IncomingFrameCan3(&off);
        CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(), "0x594 clears charge in progress");
        CHECK(near(StandardMetrics.ms_v_charge_current->AsFloat(), 0.0f),
              "charge_current zeroed on charge stop");
        CHECK(near(StandardMetrics.ms_v_charge_power->AsFloat(), 0.0f),
              "charge_power zeroed on charge stop");
        delete v;
    }
}

// ---------------------------------------------------------------------------
// 0x191 always comes from FCAN (can2), also while KCAN (can3) is awake: some e-Golfs send it only
// there. A 0x191 on KCAN is ignored. Every other FCAN frame stays ignored while KCAN is awake.
// ---------------------------------------------------------------------------
void test_fcan_191_kcan_awake() {
    printf("\ntest_fcan_191_kcan_awake\n");

    // Real on-car capture bytes (mid-charge), as in test_charge_current_0x191:
    // 0x191 d1=0x30 d2=0x81 d3=0x00 d4=0x05 -> I = 2047-2067 = -20 A, V = 1280*0.25 = 320.0 V,
    // P = -6.4 kW; charge side (sign flipped): +20 A / +6.4 kW.
    const CAN_frame_t f191 = make_frame(0x191, {0x00, 0x30, 0x81, 0x00, 0x05, 0x00, 0x00, 0x00});
    // Real steady-charge 0x594 capture: d[3]=0xA3, bit5 set = charging.
    const CAN_frame_t chg_on = make_frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
    // Any other KCAN frame keeps KCAN awake (0x3C0, terminal 15 off, as in test_car_state).
    const CAN_frame_t kcan_other = make_frame(0x3C0, {0x00, 0x00, 0x00, 0x00});
    auto kcan = [](OvmsVehicleVWeGolf* v, const CAN_frame_t& f) {
        CAN_frame_t x = f; v->IncomingFrameCan3(&x);
    };
    auto fcan = [](OvmsVehicleVWeGolf* v, const CAN_frame_t& f) {
        CAN_frame_t x = f; v->IncomingFrameCan2(&x);
    };

    // KCAN awake (other frames arriving): an FCAN 0x191 updates the battery metrics.
    {
        auto* v = make_vehicle();
        kcan(v, kcan_other);  // KCAN awake
        fcan(v, f191);
        CHECK(near(StandardMetrics.ms_v_bat_current->AsFloat(), -20.0f),
              "KCAN awake: FCAN 0x191 -> bat_current -20 A");
        CHECK(near(StandardMetrics.ms_v_bat_voltage->AsFloat(), 320.0f),
              "FCAN 0x191 -> bat_voltage 320 V");
        CHECK(near(StandardMetrics.ms_v_bat_power->AsFloat(), -6.4f),
              "FCAN 0x191 -> bat_power -6.4 kW");
        // Every other FCAN frame is still ignored while KCAN is awake.
        fcan(v, chg_on);
        CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(),
              "KCAN awake: FCAN 0x594 ignored");
        delete v;
    }

    // Same as above, and 0x594 on KCAN says charging — the FCAN 0x191 also updates the charge
    // metrics (values and signs as in test_charge_current_0x191: +20 A / +6.4 kW).
    {
        auto* v = make_vehicle();
        kcan(v, chg_on);  // charging flag from KCAN, KCAN awake
        CHECK(StandardMetrics.ms_v_charge_inprogress->AsBool(), "KCAN 0x594 -> charging");
        fcan(v, f191);
        CHECK(near(StandardMetrics.ms_v_charge_current->AsFloat(), 20.0f),
              "FCAN 0x191 while charging -> charge_current +20 A");
        CHECK(near(StandardMetrics.ms_v_charge_power->AsFloat(), 6.4f),
              "FCAN 0x191 while charging -> charge_power +6.4 kW");
        delete v;
    }

    // On a car that has 0x191 on both buses, only the FCAN one counts: a KCAN 0x191 writes nothing,
    // before or after an FCAN one, and does not hold the FCAN one back.
    {
        auto* v = make_vehicle();
        auto writes = [] { return g_metrics.write_count("ms_v_bat_current"); };
        int w = writes();
        kcan(v, f191);
        CHECK(writes() == w, "KCAN 0x191 changes no metric");
        fcan(v, f191);
        CHECK(writes() == w + 1, "FCAN 0x191 right after a KCAN one is used");
        kcan(v, f191);
        CHECK(writes() == w + 1, "KCAN 0x191 after an FCAN one changes no metric");
        delete v;
    }

    // An ignored KCAN 0x191 is still KCAN activity: it ends the FCAN fallback for the other frames.
    {
        auto* v = make_vehicle();  // KCAN silent since boot
        kcan(v, f191);
        fcan(v, chg_on);
        CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(),
              "KCAN 0x191 counts as KCAN awake: FCAN 0x594 ignored");
        delete v;
    }

    // KCAN silent: FCAN 0x191 is used too.
    {
        auto* v = make_vehicle();
        fcan(v, f191);
        CHECK(near(StandardMetrics.ms_v_bat_current->AsFloat(), -20.0f),
              "KCAN silent: FCAN 0x191 -> bat_current -20 A");
        delete v;
    }
}

// ---------------------------------------------------------------------------
// Spurious "Not charging" alert on power-off (charge_state must not flip ""->"stopped")
// ---------------------------------------------------------------------------
void test_charge_state_no_spurious_stop() {
    printf("\ntest_charge_state_no_spurious_stop\n");

    // Fresh boot: charge_state is "" and charging was never in progress. An idle 0x594
    // (not charging, d[3]=0x03) must NOT write charge_state -> "stopped": that ""->"stopped"
    // change makes the vehicle framework fire a spurious "Not charging" alert every power cycle.
    {
        auto* v = make_vehicle();
        auto idle = make_frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
        v->IncomingFrameCan3(&idle);
        CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(), "idle 0x594 -> not charging");
        CHECK(StandardMetrics.ms_v_charge_state->AsString().empty(),
              "charge_state stays empty when never charging (no spurious 'stopped')");
        CHECK(g_metrics.writes["ms_v_charge_state"] == 0,
              "charge_state not written on an idle-from-boot frame");
        delete v;
    }

    // A real charge session still transitions charge_state charging -> stopped.
    {
        auto* v = make_vehicle();
        auto on = make_frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
        v->IncomingFrameCan3(&on);
        CHECK(StandardMetrics.ms_v_charge_state->AsString() == "charging",
              "charging -> charge_state 'charging'");
        auto off = make_frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
        v->IncomingFrameCan3(&off);
        CHECK(StandardMetrics.ms_v_charge_state->AsString() == "stopped",
              "charging->stop -> charge_state 'stopped' (genuine transition)");
        delete v;
    }
}

// ---------------------------------------------------------------------------
// 0x594 d[7] window heating REQUEST bits — front bit 7, rear bit 5 — do not drive any metric
// ---------------------------------------------------------------------------
void test_window_heat_0x594() {
    printf("\ntest_window_heat_0x594\n");
    auto* v = make_vehicle();
    const char* fw = "xvg.v.env.heated_front_window";
    // Idle 0x594 with d[7] = setpoint 0x0D (22.0 C) | front 0x80 | rear 0x20. The bits are only the
    // BCU's request (it drops the windscreen request when the car declines), so they no longer drive
    // the heater metric — that comes from ClimateState 0x12 (see test_bat_ctrl).
    auto frame = [](uint8_t d7) {
        return make_frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, d7});
    };
    auto off = frame(0x0D), front = frame(0x8D), both = frame(0xAD), rear = frame(0x2D);
    v->IncomingFrameCan3(&off);
    v->IncomingFrameCan3(&front);
    v->IncomingFrameCan3(&front);
    CHECK(g_metrics.numbers[fw] == 0, "d[7] 0x8D: front request bit does NOT set heated_front_window");
    v->IncomingFrameCan3(&both);
    CHECK(near(StandardMetrics.ms_v_env_cabinsetpoint->AsFloat(), 22.0f),
          "cabin setpoint (d[7] bits 0-4) unaffected by the heater bits");
    v->IncomingFrameCan3(&rear);
    CHECK(g_metrics.numbers[fw] == 0, "d[7] 0x2D: heated_front_window still off");
    delete v;
}

// ---------------------------------------------------------------------------
// 0x594 charge port: plug status d[6] bits 4-5 (0 init, 1 no plug, 2 plugged not locked, 3 plugged
// and locked); the HV mode d[5] bits 2-3 (0 idle, 1 AC, 2 DC, 3 parking climate) sets only the type
// ---------------------------------------------------------------------------
void test_charge_port_0x594() {
    printf("\ntest_charge_port_0x594\n");
    auto* v = make_vehicle();
    auto feed = [&](std::initializer_list<uint8_t> d) {
        auto f = make_frame(0x594, d);
        v->IncomingFrameCan3(&f);
    };
    auto cp = [] { return StandardMetrics.ms_v_door_chargeport->AsBool(); };
    StandardMetrics.ms_v_door_chargeport->SetValue(true);
    StandardMetrics.ms_v_charge_type->SetValue("");

    // Frames from the car.
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x11});  // idle, no cable
    CHECK(!cp(), "idle, no plug detected -> charge port off");
    const int writes = g_metrics.write_count("ms_v_door_chargeport");
    feed({0x00, 0x00, 0x20, 0x03, 0x19, 0xEC, 0x14, 0x11});  // remote climate (mode 3), no cable
    CHECK(!cp(), "parking climate without a cable -> charge port stays off");
    CHECK(g_metrics.write_count("ms_v_door_chargeport") == writes + 1,
          "one charge port write per frame (no on / off flicker from the mode)");
    CHECK(StandardMetrics.ms_v_charge_type->AsString() == "", "parking climate sets no charge type");
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x20, 0x11});  // plug-in: plugged, lock moving
    CHECK(cp(), "plug detected, not locked -> charge port on");
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x10, 0x30, 0x11});  // plugged and locked, not charging yet
    CHECK(cp(), "plug detected and locked -> charge port on");
    feed({0x00, 0x50, 0x23, 0x43, 0x01, 0x34, 0x30, 0x11});  // AC charging (mode 1)
    CHECK(cp(), "AC charging -> charge port on");
    CHECK(StandardMetrics.ms_v_charge_type->AsString() == "type2", "AC charging mode -> type2");
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x30, 0x11});  // charge finished, cable still in
    CHECK(cp(), "idle mode with the cable still locked in -> charge port stays on");
    CHECK(StandardMetrics.ms_v_charge_type->AsString() == "type2", "idle mode keeps the last type");
    feed({0x00, 0xE0, 0x1F, 0x83, 0x7F, 0x00, 0x00, 0x1E});  // first frame after a wake (plug init)
    CHECK(cp(), "plug status init (wake placeholder) keeps the last state");
    // Parking climate with the cable in: mode 3 with the plugged status (no capture of this one).
    feed({0x00, 0x00, 0x20, 0x03, 0x19, 0xEC, 0x34, 0x11});
    CHECK(cp(), "parking climate with the cable in -> charge port stays on");
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x10, 0x20, 0x11});  // unlocked before unplugging
    CHECK(cp(), "unlocked, cable still in -> charge port on");
    feed({0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x11});  // unplugged
    CHECK(!cp(), "no plug detected -> charge port off");
    feed({0x00, 0xE0, 0x1F, 0x83, 0x7F, 0x00, 0x00, 0x1E});
    CHECK(!cp(), "plug status init keeps off too");
    delete v;
}

// ---------------------------------------------------------------------------
// Park time (0x6B7) and its ~36.4 h clamp
// ---------------------------------------------------------------------------

// 17-bit park time P at bit offset 20: d[2] high nibble = P[3:0], d[3] = P[11:4], d[4] low 5 = P[16:12].
static CAN_frame_t make_parktime_frame(uint32_t p) {
    return make_frame(0x6B7, {0x00, 0x00, (uint8_t)((p & 0xf) << 4), (uint8_t)(p >> 4),
                              (uint8_t)((p >> 12) & 0x1f), 0x00, 0x00, 0x00});
}

void test_parktime_0x6B7() {
    printf("\ntest_parktime_0x6B7\n");

    // Below the clamp the car's value is taken as-is.
    {
        auto* v = make_vehicle();
        auto f = make_parktime_frame(3600);
        v->IncomingFrameCan3(&f);
        CHECK(StandardMetrics.ms_v_env_parktime->AsInt() == 3600, "parktime 3600 s decoded");
        delete v;
    }

    // Parked past the clamp: OVMS's native counter is at 108 h. A departure-timer wake re-sends the
    // pinned value (on-car: 0x1FFFC) -- it must not knock the metric back to ~36.4 h.
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_env_parktime->SetValue(390216);  // 108.39 h
        auto f = make_parktime_frame(0x1FFFC);
        v->IncomingFrameCan3(&f);
        CHECK(StandardMetrics.ms_v_env_parktime->AsInt() == 390216,
              "pinned 0x1FFFC does not lower the native counter");
        f = make_parktime_frame(0x1FFFF);
        v->IncomingFrameCan3(&f);
        CHECK(StandardMetrics.ms_v_env_parktime->AsInt() == 390216,
              "saturated 0x1FFFF does not lower the native counter");
        delete v;
    }

    // OVMS rebooted mid-park (metric restarted low): the pinned value is still taken.
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_env_parktime->SetValue(120);
        auto f = make_parktime_frame(0x1FFFC);
        v->IncomingFrameCan3(&f);
        CHECK(StandardMetrics.ms_v_env_parktime->AsInt() == 0x1FFFC,
              "pinned value raises a low metric (OVMS reboot mid-park)");
        delete v;
    }

    // A real reset of the car's counter (restarts near 0) still lowers the metric.
    {
        auto* v = make_vehicle();
        StandardMetrics.ms_v_env_parktime->SetValue(390216);
        auto f = make_parktime_frame(81);
        v->IncomingFrameCan3(&f);
        CHECK(StandardMetrics.ms_v_env_parktime->AsInt() == 81, "car counter reset is taken");
        delete v;
    }
}

// ---------------------------------------------------------------------------
// FCAN hardware filter: set at start and again after every can2 restart ("power.can2.on")
// ---------------------------------------------------------------------------
void test_fcan_filter_reapplied() {
    printf("\ntest_fcan_filter_reapplied\n");
    MyEvents = OvmsEvents{};
    auto* v = make_vehicle();
    CHECK(v->test_fcan_filter_sets() == 1, "filter set once when the vehicle starts");
    MyEvents.SignalEvent("power.can2.on");
    MyEvents.SignalEvent("power.can2.on");
    CHECK(v->test_fcan_filter_sets() == 3, "each power.can2.on (can2 restarted) sets it again");
    MyEvents.SignalEvent("power.can2.off");
    MyEvents.SignalEvent("power.can3.on");
    CHECK(v->test_fcan_filter_sets() == 3, "can2 off or another bus on: not set");
    delete v;
    CHECK(MyEvents.SignalEvent("power.can2.on") == 0, "vehicle stopped: no longer subscribed");
}

// v.e.alarm: 0x366 d[1] bit 7 (alarm flashing) and 0x583 d[3] bit 7 (alarm armed or gone off), both for
// VWEGOLF_ALARM_ON_MS. The simulation runs in 10 ms steps, sends the frames as the car does (at once on a change, then
// 0x366 every 50 ms while flashing or every second, 0x583 every 200 ms) and Ticker1 every second, `phase` ms after the
// start: the result must not depend on where the ticks fall.
struct AlarmSim {
    OvmsVehicleVWeGolf* v = make_vehicle();
    uint32_t start_ms = g_tick_count, now = 0, phase;
    uint8_t why = 0, why2 = 0;  // 0x366 d[1], d[2]
    bool set = false;           // 0x583 d[3] bit 7
    bool awake = true;
    bool ticks = true;          // false: Ticker1 is held up
    int changes = 0;            // v.e.alarm changes = alerts
    uint32_t changed_at = 0;

    explicit AlarmSim(uint32_t tick_phase = 0) : phase(tick_phase) {}
    ~AlarmSim() {
        delete v;
        g_tick_count = start_ms;
    }
    bool on() const { return StandardMetrics.ms_v_env_alarm->AsBool(); }
    void tick() {
        const bool was = on();
        static_cast<OvmsVehicle*>(v)->Ticker1(1);
        if (on() != was) {
            changes++;
            changed_at = now;
        }
    }
    void send366() {
        const bool flashing = why || why2;
        auto f = make_frame(0x366, {0x00, why, why2, (uint8_t)(flashing ? 0x3E : 0x20), 0x80, 0x03, 0x00, 0x00});
        v->IncomingFrameCan3(&f);
    }
    void send583() {
        auto f = make_frame(0x583, {0x00, 0x00, 0x0A, (uint8_t)(set ? 0x80 : 0x00), 0x00, 0x08, 0x57, 0x80});
        v->IncomingFrameCan3(&f);
    }
    // Change the signals, then run for ms.
    void run(uint32_t ms) {
        if (awake) {
            send583();
            send366();
        }
        for (uint32_t end = now + ms; now < end;) {
            now += 10;
            g_tick_count = start_ms + now;  // mock: 1 tick = 1 ms
            if (awake && now % 200 == 0) send583();
            if (awake && now % ((why || why2) ? 50 : 1000) == 0) send366();
            if (ticks && now % 1000 == phase) tick();
        }
    }
    void signals(uint8_t w, bool s, uint32_t ms) {
        why = w;
        set = s;
        run(ms);
    }
};

void test_alarm() {
    printf("\ntest_alarm\n");

    // Alarm: on 1 to 2 s after both signals, one alert, steady over the flashing, off at the first tick after a disarm.
    bool on_ok = true, steady_ok = true, off_ok = true;
    // Ignition switched on with the alarm set: 0x366 for 800 ms, 0x583 clears after 31 ms (here 40, one step more).
    bool ignition_ok = true;
    for (uint32_t phase = 0; phase < 1000; phase += 10) {
        {
            AlarmSim s(phase);
            s.signals(0x00, true, 3000);  // armed only
            on_ok = on_ok && !s.on() && s.changes == 0;
            const uint32_t t0 = s.now;
            s.signals(0x80, true, 2000);
            on_ok = on_ok && s.on() && s.changed_at - t0 >= 1000 && s.changed_at - t0 <= 2000;
            s.run(40000);
            steady_ok = steady_ok && s.on() && s.changes == 1;
            const uint32_t t1 = s.now;
            s.signals(0x80, false, 500);  // disarmed: the flashing goes on for a moment
            s.signals(0x00, false, 3000);
            off_ok = off_ok && !s.on() && s.changes == 2 && s.changed_at - t1 <= 1000;
        }
        {
            AlarmSim s(phase);
            s.signals(0x00, true, 3000);
            s.signals(0x80, true, 40);
            s.signals(0x80, false, 760);
            s.signals(0x00, false, 3000);
            ignition_ok = ignition_ok && !s.on() && s.changes == 0;
        }
    }
    CHECK(on_ok, "Alarm: on 1-2 s after both signals, not while only armed");
    CHECK(steady_ok, "Alarm: stays on, one alert only");
    CHECK(off_ok, "Alarm: off at the next tick after the disarm");
    CHECK(ignition_ok, "Ignition on with the alarm set: no alert");

    {
        AlarmSim s;
        s.signals(0x80, false, 5000);
        CHECK(s.changes == 0, "0x366 without the alarm set: no alert");
    }
    {
        // Ticks held up, then two right after each other while both signals are on for a moment.
        AlarmSim s;
        s.signals(0x00, true, 3000);
        s.ticks = false;
        s.signals(0x80, true, 20);
        s.tick();
        s.tick();
        s.tick();
        CHECK(!s.on(), "Late ticks right after each other: no alert");
    }
    {
        // Locking, unlocking, hazard lights, panic button: other bits of 0x366.
        AlarmSim s;
        s.signals(0x20, false, 1000);
        s.signals(0x00, false, 30000);
        s.signals(0x00, true, 5000);
        s.signals(0x20, true, 5000);  // locked again while armed
        s.signals(0x10, true, 5000);
        s.why2 = 0x10;
        s.signals(0x00, true, 5000);
        s.why2 = 0x02;
        s.signals(0x00, true, 5000);
        CHECK(!s.on() && s.changes == 0, "Lock, unlock, hazard lights, panic button: no alert");
    }
    {
        // Module start during an alarm. A short gap in the flashing does not end the alarm; a longer one does (alarm
        // over, armed again).
        AlarmSim s;
        s.signals(0x80, true, 2000);
        CHECK(s.on() && s.changes == 1, "Module start during an alarm: on");
        s.run(28000);
        s.signals(0x00, true, 1900);
        s.signals(0x80, true, 30000);
        CHECK(s.on() && s.changes == 1, "Gap of 1.9 s in the flashing: still one alarm");
        const uint32_t t0 = s.now;
        s.signals(0x00, true, 10000);
        CHECK(!s.on() && s.changes == 2, "Alarm over, armed again: off");
        CHECK(s.changed_at - t0 >= 2000 && s.changed_at - t0 <= 3000, "Off 2-3 s after the last flash");
        s.signals(0x80, true, 3000);
        CHECK(s.on() && s.changes == 3, "Next alarm: on again");
    }
    {
        // KCAN silent during an alarm: off after the bus timeout. The old signals must not count at the next wake,
        // whatever frame comes first.
        AlarmSim s;
        s.signals(0x80, true, 5000);
        s.awake = false;
        s.run(8000);
        CHECK(s.on(), "KCAN silent for 8 s: still on");
        s.run(4000);
        CHECK(!s.on() && s.changes == 2, "KCAN asleep: off");
        s.awake = true;
        s.why = 0x00;
        s.send583();
        s.tick();
        CHECK(!s.on(), "Wake with the alarm set: the old flashing does not count");
        s.run(5000);
        CHECK(!s.on() && s.changes == 2, "Awake, armed only: off");
    }
    {
        // The alarm wakes KCAN: 0x583 comes first, 0x366 half a second later.
        AlarmSim s;
        s.awake = false;
        s.run(20000);
        CHECK(g_metrics.numbers.count("ms_v_env_alarm") == 1 && !s.on(), "Module start, KCAN asleep: v.e.alarm = no");
        s.awake = true;
        s.signals(0x00, true, 500);
        s.signals(0x80, true, 2000);
        CHECK(s.on() && s.changes == 1, "Alarm that wakes KCAN: on");
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

extern void test_crtd_replay();
extern void test_bat_ctrl_all();
extern void test_bap_all();
extern void test_wake_all();
extern void test_obd_all();
extern void test_variant_all();
extern void test_health_all();
extern void test_read_all();
extern void test_charge_all();
extern void test_cells_all();
extern void test_history_all();
extern void test_ident_all();

int main() {
    printf("=== vehicle_vwegolf CAN decode tests ===\n");

    test_soc_0x131();
    test_lock_0x583();
    test_lock_inside_handle();
    test_body_signals();
    test_speed_0xFD();
    test_gear_0x187_park();
    test_charging12v();
    test_car_state();
    test_outside_temperature();
    test_vin_0x6B4();
    test_gps_position();
    test_gps_no_fix();
    test_gps_quality();
    test_gps_time();
    test_gps_frames_stop();
    test_gps_modem();
    test_sentinel_filters();
    test_range();
    test_dcdc_0x3B1();
    test_clima_bap();
    test_headlights_0x3D5();
    test_service_bap();
    test_charge_current_0x191();
    test_fcan_191_kcan_awake();
    test_charge_state_no_spurious_stop();
    test_window_heat_0x594();
    test_charge_port_0x594();
    test_parktime_0x6B7();
    test_fcan_filter_reapplied();
    test_alarm();
    test_crtd_replay();
    test_bat_ctrl_all();
    test_bap_all();
    test_wake_all();
    test_obd_all();
    test_variant_all();
    test_health_all();
    test_read_all();
    test_charge_all();
    test_cells_all();
    test_history_all();
    test_ident_all();

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
