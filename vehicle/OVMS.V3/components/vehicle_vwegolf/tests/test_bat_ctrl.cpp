/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — BatteryControl tests (native harness)
;
;    (C) 2026  Jona Wagner <jona@jonawagner.me>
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

// test_bat_ctrl.cpp — Tests for the BatteryControl controller (vehicle_vwegolf_bat_ctrl):
// remote climate AND charge, which share one BAP command path.
//
// The path is self-contained: the OVMS command (climate/charge/set-current) arms a spare-node
// NM-wake bridge and returns; Ticker1 drives the wake + retry-until-confirmed state machine;
// the BCU's BAP status echo on 0x17332510 confirms. These tests drive the whole thing through
// the vehicle so the RX/tick forwarding is exercised too.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

extern int tests_run;
extern int tests_passed;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s\n", msg); } \
} while(0)

// Helper: get the KCAN (can3) stub from a vehicle instance.
static canbus* kcan(OvmsVehicleVWeGolf* v) { return v->m_can3; }

// Ticker1 is protected in OvmsVehicleVWeGolf. Call via base-class pointer (public virtual
// in the mock OvmsVehicle) to dispatch to the override.
static void call_ticker1(OvmsVehicleVWeGolf* v, uint32_t tick) {
    static_cast<OvmsVehicle*>(v)->Ticker1(tick);
}

// Helper: make a KCAN frame with origin set to m_can3.
static CAN_frame_t make_kcan_frame(OvmsVehicleVWeGolf* v, uint32_t id,
                                   std::initializer_list<uint8_t> bytes) {
    CAN_frame_t f{};
    f.MsgID = id;
    f.origin = v->m_can3;
    f.FIR.B.DLC = static_cast<uint8_t>(bytes.size());
    int i = 0;
    for (uint8_t b : bytes) f.data.u8[i++] = b;
    return f;
}

// Collect the extended TX frames on a given CAN id, in order.
static std::vector<TxRecord> ext_frames(canbus* bus, uint32_t id) {
    std::vector<TxRecord> out;
    for (auto& r : bus->tx_log)
        if (r.extended && r.id == id) out.push_back(r);
    return out;
}

static bool hvac_on() { return StandardMetrics.ms_v_env_hvac->AsBool(); }

static const uint32_t NM_WAKE_ID = 0x1B000000u | VWEGOLF_NM_WAKE_NODE;  // 0x1B00007D
static const uint32_t BAP_CMD_ID = 0x17332501;                          // ASG / command
static const uint32_t BAP_STS_ID = 0x17332510;                          // FSG / status

// Frame `body` as a BAP telegram (LSG 0x25, `func`; a STATUS by default) exactly as the BCU
// would, and feed each resulting CAN frame to the vehicle on the status id — so the climate
// reassembler sees the real segmented stream, not a hand-built shortcut.
static void inject_bap_status(OvmsVehicleVWeGolf* v, uint8_t func,
                              const std::vector<uint8_t>& body, bap::Opcode op = bap::OP_STATUS) {
    auto sink = [&](const uint8_t* frame, uint8_t dlc) -> bool {
        CAN_frame_t f{};
        f.MsgID = BAP_STS_ID;
        f.origin = v->m_can3;
        f.FIR.B.DLC = dlc;
        for (uint8_t i = 0; i < dlc; i++) f.data.u8[i] = frame[i];
        v->IncomingFrameCan3(&f);
        return true;
    };
    bap::sendElement(sink, op, bap::egolf::kLsg, func, body.data(), static_cast<uint16_t>(body.size()));
}

// Inject the BCU's arm-write echo (49 59 bx, bit7 set, OVMS asgId 3): the controller waits for this
// before firing the trigger (CP_ARM_WAIT), so a climate/charge start that WROTE the profile needs it.
static void inject_arm_echo(OvmsVehicleVWeGolf* v) {
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {0xb1, 0x00, 0x00, 0x01});
}

// The BCU's answer to the PlugState GET of a charge start. Default: plugged in, locked, supply on.
static void inject_plug(OvmsVehicleVWeGolf* v, uint8_t lock = 0x1f, uint8_t supply_plug = 0x11) {
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {lock, supply_plug});
}

// Terminal 15 (0x3C0), not READY.
static void set_ignition(OvmsVehicleVWeGolf* v, bool on) {
    auto f = make_kcan_frame(v, 0x3C0, {0x00, 0x00, (uint8_t)(on ? 0x03 : 0x00), 0x00});
    v->IncomingFrameCan3(&f);
}

// Build a profile-array STATUS body (arrayId 0x29 full list) carrying ONE global profile at
// pos 0, with the given operation byte and a recognizable field set so a test can verify the
// arm sets the op deterministically while preserving every other stored byte.
// lead = the [asgId:4|txn:4] byte the BCU echoes. It is accepted only if the asgId nibble == the
// OVMS client id kAsgIdOvms (0x3), masking the 0x80 SET-echo flag — so 0x31 (GET reply) and 0xb1
// (SET echo) match, while the MIB (0x1x) and OCU (0x2x/0xax) are ignored. Default 0x31 = id 3 + txn 1.
static std::vector<uint8_t> make_profile0_array(uint8_t op, uint8_t lead = 0x31,
                                                uint8_t maxCurrent = 0x20) {
    return {
        lead,        // [asgId:4|txn:4] — accepted only if asgId nibble == kAsgIdOvms (0x3)
        0x01,        // totalElementsInList
        0x40,        // flags: PosTransmit=1, recordAddr=0 (RA0)
        0x00,        // startIndex
        0x01,        // elementCount
        0x00,        // element 0: position = 0 (global "Optionen")
        // --- RA0 record (20 fixed bytes + length-prefixed name) ---
        op,          // [0]  operation
        0x00,        // [1]  operation2
        maxCurrent,  // [2]  maxCurrent (default 0x20 = 32 A)
        0x50,        // [3]  minChargeLevel = 80 %
        0xff, 0xff,  // [4:5] minRange
        0x00,        // [6]  targetChargeLevel
        0xff,        // [7]  targetChargeDuration
        0xff, 0xff,  // [8:9] targetChargeRange
        0xff,        // [10] unitRange
        0x01,        // [11] rangeCalculationSetup
        0x78,        // [12] temperature = 22.0 C
        0x00,        // [13] temperatureUnit
        0x1e,        // [14] leadTime
        0x1e,        // [15] holdingTimePlug
        0x0f,        // [16] holdingTimeBattery
        0x00, 0x00,  // [17:18] providerDataId
        0x08,        // [19] nameLength
        'O', 'p', 't', 'i', 'o', 'n', 'e', 'n',
    };
}

// Reassemble the ARM telegram (SET_GET, LSG 0x25, func 0x19) from the command-id TX frames and
// return its body: [asgTxn][recordAddr][startIndex][count][RA0 record...]. Empty if none.
static std::vector<uint8_t> arm_write_body(canbus* bus) {
    bap::AssemblerT<256, 4> asmb;
    for (auto& r : bus->tx_log) {
        if (!r.extended || r.id != BAP_CMD_ID) continue;
        bap::Element el;
        if (asmb.feed(r.data, r.len, el, 0) && el.opcode == bap::OP_SET_GET &&
            el.lsg == bap::egolf::kLsg && el.func == bap::egolf::FUNC_PROFILES_ARRAY) {
            return std::vector<uint8_t>(el.body, el.body + el.bodyLen);
        }
    }
    return {};
}

// True if any command-id frame is the OperationMode trigger "29 58 00 xx".
static bool sent_trigger(canbus* bus) {
    for (auto& f : ext_frames(bus, BAP_CMD_ID))
        if (f.len == 4 && f.data[0] == 0x29 && f.data[1] == 0x58) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Command arms the wake, but does NOT send the BAP command until the BCU is heard
// ---------------------------------------------------------------------------

void test_climate_command_kicks_nm_wake() {
    printf("\ntest_climate_command_kicks_nm_wake\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    auto result = v->CommandClimateControl(true);
    CHECK(result == Success, "CommandClimateControl(true) returns Success immediately");

    auto wake = ext_frames(kcan(v), NM_WAKE_ID);
    CHECK(wake.size() == 2, "Command emits the spare-node NM wake twice (the first is lost on a sleeping bus)");
    if (wake.size() == 2) {
        CHECK(memcmp(wake[0].data, wake[1].data, 8) == 0, "Both wake frames are identical");
        CHECK(wake[0].len == 8, "NM wake DLC = 8");
        CHECK(wake[0].data[0] == VWEGOLF_NM_WAKE_NODE, "NM wake byte0 = spare node 0x7D");
        static const uint8_t want[8] = {0x7D, 0x00, 0x41, 0x85, 0x24, 0x00, 0x00, 0x00};
        CHECK(memcmp(wake[0].data, want, 8) == 0,
              "NM wake = OCU layout, climate start: 7D 00 41 85 24 00 00 00");
    }
    // No BAP command yet — the BCU has not been heard.
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "No BAP command before the BCU is heard");
    // Climate never touches the OCU 0x5A7 heartbeat.
    bool any_5a7 = false;
    for (auto& r : kcan(v)->tx_log) if (!r.extended && r.id == 0x5A7) any_5a7 = true;
    CHECK(!any_5a7, "Climate does not send the OCU 0x5A7 heartbeat");

    delete v;
}

void test_climate_ticks_wait_for_bcu() {
    printf("\ntest_climate_ticks_wait_for_bcu\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    // Keep the bus alive but never deliver a BCU status frame.
    auto keep = make_kcan_frame(v, 0x131, {0, 0, 0, 0x64, 0, 0, 0, 0});
    v->IncomingFrameCan3(&keep);
    kcan(v)->tx_log.clear();

    call_ticker1(v, 1);
    CHECK(!ext_frames(kcan(v), NM_WAKE_ID).empty(), "Tick keeps sending the NM wake");
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(),
          "No BAP command while the BCU is still unheard");

    delete v;
}

// ---------------------------------------------------------------------------
// Handshake + trigger once the BCU is heard
// ---------------------------------------------------------------------------

void test_climate_start_sequence() {
    printf("\ntest_climate_start_sequence\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    kcan(v)->tx_log.clear();

    // Event 1: the first BCU frame heard opens the channel with the handshake ONLY (19 42, 19 41).
    // The profile GET must NOT go out yet — the BCU drops a GET issued before it acks registration.
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);
    auto k = ext_frames(kcan(v), BAP_CMD_ID);
    CHECK(k.size() == 2, "First BCU frame sends the handshake only (19 42, 19 41) — no GET yet");
    if (k.size() == 2) {
        CHECK(k[0].data[0] == 0x19 && k[0].data[1] == 0x42, "Frame 1 = GET BapConfig  '19 42'");
        CHECK(k[1].data[0] == 0x19 && k[1].data[1] == 0x41, "Frame 2 = GetAll  '19 41'");
    }
    bool got_get = false;
    for (auto& f : k) if (f.len >= 2 && f.data[1] == 0x59) got_get = true;
    CHECK(!got_get, "No profile GET (19 59) before the handshake is acked");
    CHECK(!sent_trigger(kcan(v)), "No trigger before the handshake is acked");

    // Event 2: the BCU acks the handshake ("49 42" BapConfig) — NOW the segmented get-all profile
    // GET goes out, byte-for-byte like the OCU's answered request except the OVMS asgId nibble.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});
    auto g = ext_frames(kcan(v), BAP_CMD_ID);
    CHECK(g.size() == 1 && g[0].len == 8 && g[0].data[0] == 0x80 && g[0].data[1] == 0x04 &&
          g[0].data[2] == 0x19 && g[0].data[3] == 0x59 &&
          (g[0].data[4] >> 4) == bap::egolf::kAsgIdOvms &&   // the OVMS asgId nibble (0x3 = kAsgIdOvms)
          g[0].data[5] == 0x00,                              // get-all param
          "Handshake ack releases the segmented get-all GET  '80 04 19 59 <3x-txn> 00 ..'");

    // Event 3: the OVMS profile-array reply (asgId nibble 0x3) drives the arm. Profile 0 reads op 0x01
    // (not climate), so the arm WRITES it back as climate + on-battery (0x06). The trigger is GATED on
    // the arm echo (so it can't race the multi-frame write) — so no trigger yet.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));
    CHECK(!arm_write_body(kcan(v)).empty(), "profile reply drives the RA0 arm write");
    CHECK(!sent_trigger(kcan(v)), "no trigger yet — waiting for the arm-write echo");

    // Event 4: the BCU echoes the arm write (49 59 bx) -> NOW the trigger fires.
    inject_arm_echo(v);
    CHECK(sent_trigger(kcan(v)), "arm echo releases the trigger '29 58 00 01'");

    // Event 5: the BCU's OperationMode echo confirms -> HVAC ON.
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);
    CHECK(hvac_on(), "OperationMode echo '49 58 01' confirms -> HVAC ON");

    delete v;
}

void test_climate_stop_sequence() {
    printf("\ntest_climate_stop_sequence\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(false);
    kcan(v)->tx_log.clear();

    // OFF is OP-SPECIFIC, not global: the stop trigger "29 58 00 00" acts on whatever op profile 0
    // holds, so OFF reads + arms the matching op FIRST (just like ON), then triggers the stop. Same
    // handshake -> GET -> arm gate as the start.
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});  // currently ON
    v->IncomingFrameCan3(&sts);
    CHECK(!sent_trigger(kcan(v)), "OFF: no STOP trigger before the handshake ack");

    // Handshake ack -> the profile GET goes out (OFF reads profile 0 too).
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});
    CHECK(!ext_frames(kcan(v), BAP_CMD_ID).empty(), "ack releases the profile GET (OFF reads too)");
    CHECK(!sent_trigger(kcan(v)), "OFF: no STOP trigger from the bare ack");

    // Profile 0 already holds a climate op (0x06 = climate + on-battery, as it does while climate
    // runs), so the climate arm matches -> the write is SKIPPED and the stop trigger fires at once.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(arm_write_body(kcan(v)).empty(), "op already climate -> arm write skipped");
    auto cmd = ext_frames(kcan(v), BAP_CMD_ID);
    CHECK(cmd.size() == 1 && cmd[0].len == 4 && cmd[0].data[0] == 0x29 && cmd[0].data[1] == 0x58 &&
          cmd[0].data[3] == 0x00, "matched arm -> STOP trigger '29 58 00 00'");

    // BCU confirms OFF.
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&echo);
    CHECK(!hvac_on(), "OperationMode echo '49 58 00' -> HVAC OFF");

    delete v;
}

// ---------------------------------------------------------------------------
// Profile 0 is read ONLY from the OVMS reply (asgId 0x3), never from other nodes' polls
// ---------------------------------------------------------------------------

void test_climate_ignores_foreign_asg_array() {
    printf("\ntest_climate_ignores_foreign_asg_array\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);  // kickoff -> handshake
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
    kcan(v)->tx_log.clear();

    // Arrays from the MIB (0x11) and the OCU (0x28) must BOTH be ignored — only the OVMS client id
    // (0x3) is read. The controller does not coast on the OCU's ambient id-2 polls; the BCU answers
    // the OVMS GET directly because the handshake completes first.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06, 0x11));  // MIB
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06, 0x28));  // OCU
    CHECK(arm_write_body(kcan(v)).empty() && !sent_trigger(kcan(v)),
          "MIB (0x11) and OCU (0x28) arrays ignored — no arm, no trigger");

    // A GET reply on OUR own id 0x3 (lead 0x31) IS accepted -> drives the arm. Op 0x01 (not climate)
    // so the climate arm actually writes it back (0x02), not skips. (The trigger is separately gated
    // on the arm echo; here we just verify the own-id reply is the one that's acted on.)
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01, 0x31));
    CHECK(!arm_write_body(kcan(v)).empty(),
          "our own id 0x3 (GET reply 0x31) drives the arm write");

    delete v;
}

// ---------------------------------------------------------------------------
// The arm read-modify-writes profile 0: set climate + on-battery, clear charge, preserve the rest
// ---------------------------------------------------------------------------

void test_climate_arm_sets_op_preserves_fields() {
    printf("\ntest_climate_arm_sets_op_preserves_fields\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);  // kickoff: handshake
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
    kcan(v)->tx_log.clear();

    // Profile 0 currently reads charge-only (0x01) — the state a charge command leaves behind (it
    // clears the climate bits). The climate arm must clear charge, set climate, AND force-set the
    // on-battery bit -> 0x06, leaving every other byte intact. Force-setting on-battery is what lets
    // climate still run on battery after a charge cleared it (the write is persistent).
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));

    auto arm = arm_write_body(kcan(v));
    CHECK(arm.size() >= 4 + 20, "arm carries a full RA0 record");
    if (arm.size() >= 4 + 20) {
        const uint8_t* rec = arm.data() + 4;  // past [asgTxn][recordAddr][startIndex][count]
        CHECK(rec[0] == 0x06,
              "operation 0x01->0x06: charge cleared, climate set, on-battery FORCE-SET");
        CHECK(rec[2] == 0x20, "maxCurrent preserved (0x20 = 32 A)");
        CHECK(rec[3] == 0x50, "minChargeLevel preserved (0x50 = 80 %)");
        CHECK(rec[12] == 0x78, "target temperature preserved (0x78 = 22.0 C)");
        CHECK(rec[19] == 0x08 && memcmp(rec + 20, "Optionen", 8) == 0,
              "profile name 'Optionen' preserved");
    }

    delete v;
}

// ---------------------------------------------------------------------------
// Safety: ON must NOT trigger unless it read + armed the profile first
// ---------------------------------------------------------------------------

void test_climate_no_trigger_without_profile() {
    printf("\ntest_climate_no_trigger_without_profile\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    // First BCU frame kicks off the handshake; the ack releases the profile GET — but the BCU never
    // returns the profile array, so the arm gate never opens.
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET

    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);

    CHECK(!sent_trigger(kcan(v)), "no OperationMode trigger without a read + armed profile");
    CHECK(arm_write_body(kcan(v)).empty(), "no arm write without the profile read-back");
    CHECK(MyNotify.count >= 1, "the command times out with a notification");
    CHECK(MyNotify.last_value.find("profile") != std::string::npos,
          "notification says the profile could not be read");

    delete v;
}

// ---------------------------------------------------------------------------
// Regression: the reassembler is reset per command (else the profile read jams after cmd 1)
// ---------------------------------------------------------------------------

void test_climate_multiple_commands_stale_partials() {
    printf("\ntest_climate_multiple_commands_stale_partials\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // --- Command 1: full ON cycle ---
    v->CommandClimateControl(true);
    auto s1 = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&s1);  // kickoff -> handshake
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(sent_trigger(kcan(v)), "command 1: profile read -> trigger");
    auto e1 = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&e1);  // confirm
    for (uint32_t i = 1; i <= 3; i++) call_ticker1(v, i);  // command 1 finishes (busy until then)

    // Leave half-reassembled telegrams BETWEEN commands: long-telegram START frames on every group
    // that are never continued, plus a continuation that would fit one of them (mirrors frames lost
    // in a wake flood). The old reassembler kept them and gave the 21-frame profile reply's
    // continuations to them, so the 2nd command never read the profile and timed out.
    CAN_frame_t pf{};
    pf.MsgID = BAP_STS_ID; pf.origin = v->m_can3; pf.FIR.B.DLC = 8;
    const uint8_t partial[8] = {0x80, 0x28, 0x49, 0x59, 0x29, 0x01, 0x40, 0x00};  // long start, no cont
    for (int i = 0; i < 8; i++) pf.data.u8[i] = partial[i];
    for (uint8_t g = 0; g < 4; g++) {
        pf.data.u8[0] = (uint8_t)(0x80 | (g << 4));
        for (int i = 0; i < 2; i++) v->IncomingFrameCan3(&pf);
    }
    auto stray = make_kcan_frame(v, BAP_STS_ID, {0xc0, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07});
    v->IncomingFrameCan3(&stray);

    // --- Command 2: must STILL read the profile and fire: its reply's start frame replaces the
    // leftover on its group, so the continuations reach the reply.
    kcan(v)->tx_log.clear();
    g_metrics = MetricStore{};  // clear hvac
    v->CommandClimateControl(true);
    auto s2 = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&s2);
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(sent_trigger(kcan(v)),
          "command 2: profile STILL read after leftover partial telegrams -> trigger");
    auto e2 = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&e2);
    CHECK(hvac_on(), "command 2 confirmed");

    delete v;
}

// The KCAN reassembler gets the receive time: a continuation more than 500 ms after the previous frame
// drops the message, so a stale start frame can't be completed by another telegram's continuation.
void test_bap_reassembler_timeout() {
    printf("\ntest_bap_reassembler_timeout\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // The profile-array reply as CAN frames (a long telegram: start frame + continuations).
    std::vector<std::vector<uint8_t>> frames;
    auto collect = [&](const uint8_t* frame, uint8_t dlc) -> bool {
        frames.emplace_back(frame, frame + dlc);
        return true;
    };
    const std::vector<uint8_t> body = make_profile0_array(0x06);
    bap::sendElement(collect, bap::OP_STATUS, bap::egolf::kLsg, bap::egolf::FUNC_PROFILES_ARRAY,
                     body.data(), static_cast<uint16_t>(body.size()));
    CHECK(frames.size() > 2, "profile reply spans several frames");
    auto feed_reply = [&](uint32_t startMs, uint32_t lastGapMs) {
        for (size_t i = 0; i < frames.size(); i++) {
            g_tick_count = startMs + (uint32_t)i * 10;  // mock: 1 tick = 1 ms
            if (i == frames.size() - 1) g_tick_count += lastGapMs;
            CAN_frame_t f{};
            f.MsgID = BAP_STS_ID; f.origin = v->m_can3; f.FIR.B.DLC = (uint8_t)frames[i].size();
            for (size_t b = 0; b < frames[i].size(); b++) f.data.u8[b] = frames[i][b];
            v->IncomingFrameCan3(&f);
        }
    };

    v->CommandClimateControl(true);
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);                                                                // kickoff
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
    kcan(v)->tx_log.clear();
    feed_reply(1000, 600);
    CHECK(!sent_trigger(kcan(v)), "last continuation 600 ms late -> reply dropped, no trigger");
    feed_reply(3000, 0);
    CHECK(sent_trigger(kcan(v)), "frames 10 ms apart -> reply read -> trigger");

    g_tick_count = 0;
    delete v;
}

// ---------------------------------------------------------------------------
// Confirmation + HVAC state
// ---------------------------------------------------------------------------

void test_climate_confirm_sets_hvac() {
    printf("\ntest_climate_confirm_sets_hvac\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    // BCU echoes ON (element "49 58 01") — confirms our start request.
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);
    CHECK(hvac_on(), "OperationMode echo '49 58 01' sets ms_v_env_hvac ON");

    delete v;
}

void test_climate_hvac_from_5ea() {
    printf("\ntest_climate_hvac_from_5ea\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // 0x5EA d[3] bit 3 = actively conditioning. Use a sentinel temperature so only the
    // HVAC bit is under test.
    auto on = make_kcan_frame(v, 0x5EA, {0, 0, 0, 0x08, 0, 0, 0xFC, 0x0F});
    v->IncomingFrameCan3(&on);
    CHECK(hvac_on(), "0x5EA d3 bit3 set -> HVAC ON");

    auto off = make_kcan_frame(v, 0x5EA, {0, 0, 0, 0x00, 0, 0, 0xFC, 0x0F});
    v->IncomingFrameCan3(&off);
    CHECK(!hvac_on(), "0x5EA d3 bit3 clear -> HVAC OFF");

    delete v;
}

void test_climate_hvac_clears_on_sleep() {
    printf("\ntest_climate_hvac_clears_on_sleep\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    auto on = make_kcan_frame(v, 0x5EA, {0, 0, 0, 0x08, 0, 0, 0xFC, 0x0F});
    v->IncomingFrameCan3(&on);
    CHECK(hvac_on(), "HVAC ON before sleep");

    // No further frames: after BUS_TIMEOUT ticks the bus is idle and HVAC clears.
    for (int i = 0; i <= VWEGOLF_BUS_TIMEOUT_SECS + 1; i++) call_ticker1(v, i);
    CHECK(!hvac_on(), "HVAC cleared once the bus sleeps");

    delete v;
}

// ---------------------------------------------------------------------------
// Failure paths surface a notification
// ---------------------------------------------------------------------------

void test_climate_tx_fail_notifies() {
    printf("\ntest_climate_tx_fail_notifies\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    kcan(v)->fail_tx = true;  // every WriteExtended returns ESP_FAIL
    v->CommandClimateControl(true);
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);  // BCU heard -> ticks will try (and fail) to send

    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count >= 1, "TX failure raises a notification");
    CHECK(MyNotify.last_value.find("transmit") != std::string::npos,
          "Notification names a CAN transmit error");

    delete v;
}

void test_climate_error_notifies() {
    printf("\ntest_climate_error_notifies\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    // The first BCU frame opens the handshake; a subsequent BAP ERROR (opcode 7) for LSG 0x25
    // func 0x18 — element "79 58" — is then surfaced (a rejection of our request).
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);  // kickoff -> handshake
    auto err = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x58});
    v->IncomingFrameCan3(&err);

    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count >= 1, "BAP ERROR raises a notification");
    CHECK(MyNotify.last_value.find("rejected") != std::string::npos,
          "Notification says the command was rejected");
    CHECK(!hvac_on(), "HVAC not set on a rejected command");

    delete v;
}

// ---------------------------------------------------------------------------
// offline aborts an in-flight climate wake
// ---------------------------------------------------------------------------

void test_climate_abort_releases_wake() {
    printf("\ntest_climate_abort_releases_wake\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    CHECK(v->test_batctrl().WakeActive(), "wake bridge active after command");
    v->test_batctrl().Abort();
    CHECK(!v->test_batctrl().WakeActive(), "Abort() releases the wake bridge");

    delete v;
}

// ---------------------------------------------------------------------------
// Charge control shares the climate BCU path; only the arm's op bits + confirm differ
// ---------------------------------------------------------------------------

// Drive a command through wake -> handshake -> ack, leaving the controller in CP_PROFILE with the
// GET issued. `sts` kicks the handshake; the BapConfig ack releases the GET.
static void advance_to_profile_phase(OvmsVehicleVWeGolf* v) {
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);                                                     // kickoff -> handshake
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});  // ack -> GET
}

void test_charge_start_sequence() {
    printf("\ntest_charge_start_sequence\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    auto result = v->CommandStartCharge();
    CHECK(result == Success, "CommandStartCharge() returns Success immediately");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // Profile 0 reads climate|on-battery (0x06). The CHARGE arm produces a PURE charge op -> 0x01:
    // charge bit set, BOTH climate bits (climate AND on-battery) cleared so it can never run climate,
    // while preserving every other byte, then triggers. (On-car: leaving on-battery set made a charge
    // start run climate-on-battery when unplugged.)
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(arm_write_body(kcan(v)).empty(), "nothing is written before the plug state is known");
    inject_plug(v);
    auto arm = arm_write_body(kcan(v));
    CHECK(arm.size() >= 4 + 20, "charge arm carries a full RA0 record");
    if (arm.size() >= 4 + 20) {
        const uint8_t* rec = arm.data() + 4;
        CHECK(rec[0] == 0x01, "operation 0x06->0x01: pure charge (climate + on-battery bits cleared)");
        CHECK(rec[2] == 0x20, "maxCurrent preserved (0x20 = 32 A)");
        CHECK(rec[12] == 0x78, "target temperature preserved");
    }
    CHECK(!sent_trigger(kcan(v)), "no trigger yet — gated on the arm-write echo");
    inject_arm_echo(v);  // BCU acks the arm write -> trigger fires
    CHECK(sent_trigger(kcan(v)), "charge ON triggers '29 58 00 01' after the arm echo");
    CHECK(!hvac_on(), "charge start does NOT set ms_v_env_hvac (that's climate only)");

    // BCU echoes the immediate-op ON -> command confirmed, no failure notification on release.
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);
    CHECK(!hvac_on(), "charge confirm still does not touch HVAC");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "confirmed charge start releases with no failure notification");

    delete v;
}

void test_charge_stop_sequence() {
    printf("\ntest_charge_stop_sequence\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    auto result = v->CommandStopCharge();
    CHECK(result == Success, "CommandStopCharge() accepted (climate off -> not blocked)");
    kcan(v)->tx_log.clear();

    // Charge OFF is OP-SPECIFIC, not global: the stop trigger only stops the charge if profile 0 is
    // armed to charge (0x01). So OFF reads profile 0 and arms the pure-charge op FIRST, just like the
    // start. Handshake, then the GET.
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&sts);
    CHECK(!sent_trigger(kcan(v)), "charge OFF: no trigger before the handshake ack");

    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_BAP_CONFIG, {0x03, 0x00, 0x25, 0x00, 0x04, 0x00});
    CHECK(!ext_frames(kcan(v), BAP_CMD_ID).empty(), "charge OFF: ack releases the profile GET");
    CHECK(!sent_trigger(kcan(v)), "charge OFF: no trigger from the bare ack");

    // Profile 0 already reads pure-charge (0x01, as it does while charging), so the charge arm matches
    // -> the write is SKIPPED and the stop trigger fires at once.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));
    CHECK(arm_write_body(kcan(v)).empty(), "op already charge -> arm write skipped");
    auto cmd = ext_frames(kcan(v), BAP_CMD_ID);
    CHECK(cmd.size() == 1 && cmd[0].len == 4 && cmd[0].data[0] == 0x29 && cmd[0].data[1] == 0x58 &&
          cmd[0].data[3] == 0x00, "matched charge arm -> STOP trigger '29 58 00 00'");

    delete v;
}

void test_charge_stop_blocked_when_climate_on() {
    printf("\ntest_charge_stop_blocked_when_climate_on\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Charge stop arms the PURE-charge op (0x01), which clears the climate bits — so stopping charge
    // while climate runs would disrupt climate. Block it: with HVAC on, CommandStopCharge must fail
    // and emit NOTHING on the bus (the user must stop climate first).
    StandardMetrics.ms_v_env_hvac->SetValue(true);
    kcan(v)->tx_log.clear();
    auto result = v->CommandStopCharge();
    CHECK(result == Fail, "CommandStopCharge() returns Fail while climate is on");
    CHECK(kcan(v)->tx_log.empty(), "blocked charge stop sends no frames");
    CHECK(MyNotify.count == 1, "blocked charge stop raises one alert");

    // Sanity: with climate OFF the same command is accepted again.
    StandardMetrics.ms_v_env_hvac->SetValue(false);
    CHECK(v->CommandStopCharge() == Success, "charge stop accepted once climate is off");

    delete v;
}

void test_set_charge_current() {
    printf("\ntest_set_charge_current\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    auto result = v->CommandSetChargeCurrent(10);
    CHECK(result == Success, "CommandSetChargeCurrent(10) returns Success");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // Read profile 0 (op 0x06, maxCurrent 0x20). SetChargeCurrent must change ONLY maxCurrent (to
    // 10 A = 0x0A), leave the operation UNCHANGED (0x06 — this is a settings edit, not a start),
    // and must NOT emit any trigger.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    auto arm = arm_write_body(kcan(v));
    CHECK(arm.size() >= 4 + 20, "SetChargeCurrent writes a full RA0 record");
    if (arm.size() >= 4 + 20) {
        const uint8_t* rec = arm.data() + 4;
        CHECK(rec[2] == 0x0A, "maxCurrent 0x20->0x0A (10 A)");
        CHECK(rec[0] == 0x06, "operation left UNCHANGED (settings edit, not a start)");
        CHECK(rec[3] == 0x50, "minChargeLevel preserved");
    }
    CHECK(!sent_trigger(kcan(v)), "SetChargeCurrent emits NO OperationMode trigger");
    // The read must NOT push the OLD value (0x20 = 32 A) into climit — pushing it would make the app
    // slider jump back then forward. climit stays put (unset here) until the write echo confirms.
    CHECK(StandardMetrics.ms_v_charge_climit->AsFloat() == 0.0f,
          "climit NOT set to the old read-back value on the read (no jump-back)");

    // Confirmed by the BCU's SET echo (0xb1 = 0x31 | 0x80), not a 49 58 echo.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {0xb1, 0x00, 0x00, 0x01});
    CHECK(StandardMetrics.ms_v_charge_climit->AsFloat() == 10.0f,
          "confirmed write updates ms_v_charge_climit to the applied 10 A");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "write echo confirms the edit -> releases with no failure notification");

    delete v;
}

void test_arm_skips_write_when_op_matches() {
    printf("\ntest_arm_skips_write_when_op_matches\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // Climate start when profile 0 already reads climate|on-battery (0x06): the arm would re-write
    // the SAME op, so the ~5-frame RA0 write is SKIPPED — but the trigger still fires.
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(arm_write_body(kcan(v)).empty(), "op already 0x06 -> arm write SKIPPED (no redundant write)");
    CHECK(sent_trigger(kcan(v)), "trigger still fires on the already-correct profile");

    delete v;
}

void test_error_aborts_no_retry_no_confirm() {
    printf("\ntest_error_aborts_no_retry_no_confirm\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Charge start through to the trigger, then the BCU REJECTS it (BAP ERROR on func 0x18 — e.g.
    // unplugged, can't charge). We must STOP: no trigger re-fire, and a stray later "49 58 01" must
    // NOT be reported as success. (Re-firing past a rejection would let a failed charge keep
    // hammering the BCU and could then falsely confirm on a stray later echo.)
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    inject_plug(v);                                                                    // arm
    inject_arm_echo(v);                                                                // echo -> trigger
    CHECK(sent_trigger(kcan(v)), "charge trigger fired");
    kcan(v)->tx_log.clear();

    // Rejection, then a stray OperationMode ON arrives before release.
    auto err = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x58});   // OP_ERROR, func 0x18
    v->IncomingFrameCan3(&err);
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);

    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(!sent_trigger(kcan(v)), "no trigger re-fire after the BAP ERROR (retry stopped)");
    CHECK(MyNotify.count >= 1, "rejected command raises a failure notification");
    CHECK(MyNotify.last_value == "Charge command failed: rejected by the battery control unit",
          "reason is 'rejected' (no error code sent) — the stray 49 58 01 did NOT confirm success");

    delete v;
}

// A BAP error's code goes into the failure notification and the CLI result. Only codes seen on the car
// get a name: 0x42 for a charge start with the plug not locked (79 58 42). Any other code is "unknown error".
void test_error_code_named() {
    printf("\ntest_error_code_named\n");
    char s[128];
    bap::egolf::bapErrorName(0x42, s, sizeof(s));
    CHECK(strcmp(s, "start refused, charge plug not locked") == 0, "0x42 = start refused, charge plug not locked");
    for (uint8_t code : {0x41, 0x44, 0x46, 0x55}) {
        bap::egolf::bapErrorName(code, s, sizeof(s));
        CHECK(strcmp(s, "unknown error") == 0, "codes not seen on the car = unknown error");
    }

    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    inject_plug(v);                                                                    // arm
    inject_arm_echo(v);                                                                // -> trigger
    auto err = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x58, 0x42});
    v->IncomingFrameCan3(&err);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_NONE, "refused: no console result");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.last_subtype == "xvg.charge" &&
          MyNotify.last_value == "Charge command failed: rejected by the battery control unit: "
                                 "start refused, charge plug not locked (error 0x42)",
          "charge start rejected with 0x42: notification names the reason and the code");

    // A CLI read the BCU rejects (0x41): LIST_FAILED, and RejectionText gives the CLI the same text.
    CHECK(v->test_batctrl().ListProfiles(), "profile list accepted");
    CHECK(!v->test_batctrl().RejectionText(s, sizeof(s)), "a new command clears the previous rejection");
    advance_to_profile_phase(v);
    auto err41 = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x59, 0x41});
    v->IncomingFrameCan3(&err41);
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, 100 + i);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_FAILED, "CLI read: LIST_FAILED");
    CHECK(v->test_batctrl().RejectionText(s, sizeof(s)) &&
          strcmp(s, "rejected by the battery control unit: unknown error (error 0x41)") == 0,
          "CLI read rejected with 0x41: RejectionText gives the code");
    delete v;
}


void test_profile_read_populates_metrics() {
    printf("\ntest_profile_read_populates_metrics\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // Any command that reads profile 0 surfaces the car's stored settings to the app. Drive a
    // climate ON through the read of profile 0 (maxCurrent 0x20 = 32 A, temperature 0x78 = 22.0 C).
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));

    CHECK(StandardMetrics.ms_v_charge_climit->AsFloat() == 32.0f,
          "profile read -> ms_v_charge_climit = 32 A (maxCurrent 0x20)");
    CHECK(StandardMetrics.ms_v_env_cabinsetpoint->AsFloat() == 22.0f,
          "profile read -> ms_v_env_cabinsetpoint = 22.0 C (temperature 0x78)");

    delete v;
}

void test_set_charge_current_auto_apply() {
    printf("\ntest_set_charge_current_auto_apply\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    StandardMetrics.ms_v_charge_inprogress->SetValue(true);  // a charge is running

    // SetChargeCurrent WHILE charging must re-apply: write maxCurrent + set op=charge, wait for the
    // write echo, then re-fire the START so the running charge picks up the new current.
    v->CommandSetChargeCurrent(13);
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));  // read op 0x06
    auto arm = arm_write_body(kcan(v));
    CHECK(arm.size() >= 4 + 20, "auto-apply writes a full RA0 record");
    if (arm.size() >= 4 + 20) {
        const uint8_t* rec = arm.data() + 4;
        CHECK(rec[2] == 0x0D, "maxCurrent -> 0x0D (13 A)");
        CHECK(rec[0] == 0x01, "op set to charge (0x01) so the re-fired start applies to charge");
    }
    CHECK(!sent_trigger(kcan(v)), "no re-trigger before the arm echo (same gate)");
    inject_arm_echo(v);
    CHECK(sent_trigger(kcan(v)), "arm echo -> re-fires the START '29 58 00 01' to apply the new current");

    // 49 58 01 confirms the re-applied charge -> clean release, no failure notification.
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "auto-apply confirmed on 49 58 -> no failure notification");

    delete v;
}

void test_set_charge_current_clamps() {
    printf("\ntest_set_charge_current_clamps\n");
    // maxCurrent passes through unchanged from 2 to 32 A and is clamped outside that range.
    CHECK(bap::egolf::clampMaxCurrent(13) == 13, "13 A passes through");
    CHECK(bap::egolf::clampMaxCurrent(7)  == 7,  "7 A passes through (not a car-UI step)");
    CHECK(bap::egolf::clampMaxCurrent(16) == 16, "16 A passes through");
    CHECK(bap::egolf::clampMaxCurrent(4)  == 4,  "4 A passes through");
    CHECK(bap::egolf::clampMaxCurrent(2)  == 2,  "2 A is the minimum");
    CHECK(bap::egolf::clampMaxCurrent(1)  == 2,  "1 A raised to the 2 A minimum");
    CHECK(bap::egolf::clampMaxCurrent(0)  == 2,  "0 A raised to the 2 A minimum");
    // SAFETY: never above the 0x20 hard limit (a higher value bricks the car's charging).
    CHECK(bap::egolf::clampMaxCurrent(32)  == 0x20, "32 A = 'Max' = the hard ceiling 0x20");
    CHECK(bap::egolf::clampMaxCurrent(40)  == 0x20, "40 A capped to 0x20 (hard limit)");
    CHECK(bap::egolf::clampMaxCurrent(255) == 0x20, "255 A capped to 0x20 (hard limit)");
}

void test_arm_hard_caps_max_current() {
    printf("\ntest_arm_hard_caps_max_current\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // SAFETY chokepoint: a climate arm preserves the read-back maxCurrent verbatim — but a value
    // above the 0x20 hard limit (which would brick charging until a factory reset) must be capped
    // in the write, never sent through. Feed a profile whose maxCurrent reads 0xFF and confirm the
    // arm writes 0x20.
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06, 0x31, 0xFF));
    auto arm = arm_write_body(kcan(v));
    CHECK(arm.size() >= 4 + 20, "arm written");
    if (arm.size() >= 4 + 20)
        CHECK(arm[4 + 2] == 0x20, "maxCurrent 0xFF read-back HARD-CAPPED to 0x20 in the write");

    delete v;
}

// A malformed / short "49 59" profile-array status with an EMPTY body must be dropped, not
// dereferenced. bodyLen 0 -> body == nullptr; reading body[0] would dereference null and crash the
// RX task, so one glitched comfort-bus frame could reboot the module. The command must survive and still complete
// when a well-formed array follows.
void test_empty_profile_array_no_crash() {
    printf("\ntest_empty_profile_array_no_crash\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    advance_to_profile_phase(v);  // handshake acked -> waiting for the profile array
    kcan(v)->tx_log.clear();

    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {});  // empty body -> must be ignored, no crash
    CHECK(arm_write_body(kcan(v)).empty(), "empty 49 59 dropped — no arm");
    CHECK(!sent_trigger(kcan(v)), "empty 49 59 dropped — no trigger");

    // A well-formed array afterwards still drives the command to completion.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(sent_trigger(kcan(v)), "valid array after the empty one still triggers");

    delete v;
}

// ---------------------------------------------------------------------------
// Read-only profile list (xvg charge profile list): captures ALL profiles, writes nothing
// ---------------------------------------------------------------------------

// Append one full RA0 profile record (position + 20 fixed bytes + length-prefixed name) to a
// profile-array STATUS body, mirroring make_profile0_array's layout for a single element.
static void append_profile_record(std::vector<uint8_t>& b, uint8_t pos, uint8_t op,
                                   uint8_t maxCurrent, uint8_t minSoc, uint8_t tgtSoc,
                                   uint8_t tempRaw, const char* name) {
    b.push_back(pos);                                        // element position (PosTransmit)
    b.push_back(op); b.push_back(0x00); b.push_back(maxCurrent); b.push_back(minSoc);
    b.push_back(0xff); b.push_back(0xff);                    // [4:5] minRange
    b.push_back(tgtSoc); b.push_back(0xff);                  // [6] targetChargeLevel, [7] duration
    b.push_back(0xff); b.push_back(0xff);                    // [8:9] targetChargeRange
    b.push_back(0xff); b.push_back(0x01);                    // [10] unitRange, [11] rangeCalcSetup
    b.push_back(tempRaw); b.push_back(0x00);                 // [12] temperature, [13] unit
    b.push_back(0x1e); b.push_back(0x1e); b.push_back(0x0f); // [14] lead, [15] holdPlug, [16] holdBatt
    b.push_back(0x00); b.push_back(0x00);                    // [17:18] providerDataId
    uint8_t nl = 0; while (name[nl]) nl++;
    b.push_back(nl);                                         // [19] nameLength
    for (uint8_t i = 0; i < nl; i++) b.push_back((uint8_t)name[i]);
}

// A full profile-array STATUS body with `count` profiles at positions 0..count-1: the global
// "Optionen" (pos 0) carries a MinSoC and NO target; the charge locations (1-3) carry a target SoC.
static std::vector<uint8_t> make_profiles_array(uint8_t count, uint8_t lead = 0x31) {
    std::vector<uint8_t> b = { lead, count, 0x40, 0x00, count };  // arrayId/total/flags(PosTx,RA0)/start/count
    if (count > 0) append_profile_record(b, 0, 0x06, 0x20, 0x50, 0x00, 0x78, "Optionen"); // MinSoC 80%, 22.0C
    if (count > 1) append_profile_record(b, 1, 0x01, 0x0d, 0x00, 0x50, 0xff, "Zuhause");  // TgtSoC 80%, 13A
    if (count > 2) append_profile_record(b, 2, 0x06, 0x20, 0x00, 0x64, 0x6e, "Klima");    // TgtSoC 100%, 21.0C
    if (count > 3) append_profile_record(b, 3, 0x00, 0x00, 0x00, 0x00, 0xff, "");         // empty slot
    return b;
}

void test_list_profiles_readonly() {
    printf("\ntest_list_profiles_readonly\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // No Ticker1 call anywhere in this test: the read must complete with the tick stalled, as it is
    // while an MQTT command blocks the network task (seen on the car: the wake was never repeated).
    CHECK(v->test_batctrl().ListProfiles(), "ListProfiles() accepted (no command in flight)");
    CHECK(ext_frames(kcan(v), NM_WAKE_ID).size() == 2,
          "both wake frames sent by the command itself, before any tick");
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING,
          "list state PENDING while the read is in flight");
    advance_to_profile_phase(v);   // wake -> handshake -> ack -> GET issued
    kcan(v)->tx_log.clear();

    // The BCU returns all four profiles. The read-only path must capture every one and STOP.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profiles_array(4));

    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY,
          "list state READY after the profile array arrives");
    CHECK(arm_write_body(kcan(v)).empty(), "read-only: NO profile write (arm) emitted");
    CHECK(!sent_trigger(kcan(v)), "read-only: NO OperationMode trigger emitted");

    bap::egolf::Profile got[4];
    uint8_t n = v->test_batctrl().GetProfiles(got, 4);
    CHECK(n == 4, "all 4 profiles captured");
    if (n == 4) {
        CHECK(got[0].position == 0 && strcmp(got[0].name, "Optionen") == 0, "profile 0 = 'Optionen'");
        CHECK(got[0].minChargeLevel == 0x50 && got[0].targetChargeLevel == 0x00,
              "profile 0 carries MinSoC (80%) and NO target SoC");
        CHECK(got[1].position == 1 && strcmp(got[1].name, "Zuhause") == 0, "profile 1 = 'Zuhause'");
        CHECK(got[1].targetChargeLevel == 0x50 && got[1].maxCurrent == 0x0d,
              "charge location 1 carries a target SoC (80%) at 13 A");
        CHECK(got[2].targetChargeLevel == 0x64, "charge location 2 target SoC = 100%");
        CHECK(got[3].position == 3 && got[3].nameLen == 0, "profile 3 = empty slot");
    }

    // No user notification for a read-only diagnostic (unlike a climate/charge failure).
    CHECK(MyNotify.last_value.empty(), "list read pushes no user notification");

    delete v;
}

// A second ListProfiles() is refused while one is already in flight (one command at a time).
void test_list_profiles_refused_when_busy() {
    printf("\ntest_list_profiles_refused_when_busy\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    CHECK(v->CommandClimateControl(true) == Success, "climate command starts");
    CHECK(!v->test_batctrl().ListProfiles(), "ListProfiles refused while a command is in flight");

    delete v;
}

// ---------------------------------------------------------------------------
// Profile field write (xvg charge profile set): RMW one profile, no trigger
// ---------------------------------------------------------------------------

using PE = VWeGolfBatteryControl::ProfileEdit;

// A charge location (pos 1..3) RMW: change ONLY the flagged fields (target SoC + current), keep the
// operation, the name, and every other byte, target the right array position, and emit NO trigger.
void test_set_profile_location_soc_current() {
    printf("\ntest_set_profile_location_soc_current\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    PE e;
    e.fields = PE::F_TGTSOC | PE::F_CURRENT;
    e.targetChargeLevel = 90;   // 0x5a
    e.maxCurrent = 10;          // 0x0a
    CHECK(v->test_batctrl().SetProfile(1, e), "SetProfile(1) accepted");
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "PENDING while in flight");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // BCU returns the full array; profile 1 ("Zuhause", op 0x01, maxC 0x0d, tgtSoC 0x50).
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profiles_array(4));

    auto w = arm_write_body(kcan(v));
    CHECK(w.size() >= 4 + 20, "a full RA0 record is written back");
    if (w.size() >= 4 + 20) {
        CHECK(w[2] == 1, "startIndex targets profile position 1");
        CHECK(w[3] == 1, "count = 1 (single-record write)");
        const uint8_t* rec = w.data() + 4;
        CHECK(rec[6] == 0x5a, "targetChargeLevel 0x50 -> 0x5a (90%)");
        CHECK(rec[2] == 0x0a, "maxCurrent 0x0d -> 0x0a (10 A)");
        CHECK(rec[0] == 0x01, "operation UNCHANGED (F_OP not set)");
        CHECK(rec[19] == 7 && memcmp(rec + 20, "Zuhause", 7) == 0, "name 'Zuhause' preserved verbatim");
    }
    CHECK(!sent_trigger(kcan(v)), "profile set emits NO OperationMode trigger");

    // Confirmed on the BCU's SET echo (0xb1, bit7), like the idle SetChargeCurrent write.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {0xb1, 0x00, 0x00, 0x01});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY,
          "profile set confirmed on the write echo");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "CLI op: reports via ListStatus, pushes no user notification");

    delete v;
}

// The global "Optionen" profile (pos 0) RMW: minSoC + target temp change; operation, maxCurrent, and
// the name are all preserved.
void test_set_profile_global_minsoc_temp() {
    printf("\ntest_set_profile_global_minsoc_temp\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    PE e;
    e.fields = PE::F_MINSOC | PE::F_TEMP;
    e.minChargeLevel = 20;                                   // 0x14
    e.temperatureRaw = bap::egolf::tempToRawDeci(210);       // 21.0 C -> 0x6e
    CHECK(v->test_batctrl().SetProfile(0, e), "SetProfile(0) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profiles_array(4));
    auto w = arm_write_body(kcan(v));
    CHECK(w.size() >= 4 + 20, "a full RA0 record is written back");
    if (w.size() >= 4 + 20) {
        CHECK(w[2] == 0, "startIndex targets profile position 0 (global)");
        const uint8_t* rec = w.data() + 4;
        CHECK(rec[3] == 0x14, "minChargeLevel 0x50 -> 0x14 (20%)");
        CHECK(rec[12] == 0x6e, "temperature 0x78 -> 0x6e (21.0 C)");
        CHECK(rec[0] == 0x06, "operation preserved (climate control owns profile 0's op, not 'set')");
        CHECK(rec[2] == 0x20, "maxCurrent preserved (not in the edit)");
        CHECK(rec[19] == 8 && memcmp(rec + 20, "Optionen", 8) == 0, "name 'Optionen' preserved");
    }
    CHECK(!sent_trigger(kcan(v)), "profile set emits NO trigger");

    delete v;
}

// Setting the flags (charge/climate) on a location is a bit-RMW: set only the requested charge/climate
// bits, PRESERVE every other operation bit (e.g. PO_ALLOW_BATTERY) the profile already carries.
void test_set_profile_flags_preserve_other_bits() {
    printf("\ntest_set_profile_flags_preserve_other_bits\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    PE e;
    e.fields = PE::F_OP;
    e.operation = bap::egolf::PO_CLIMATE;   // "flags climate": climate only (clears charge)
    CHECK(v->test_batctrl().SetProfile(1, e), "SetProfile(1, flags) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // Profile 1 read back as op 0x05 = charge (0x01) + climatise-on-battery (0x04).
    std::vector<uint8_t> body = {0x31, 0x01, 0x40, 0x00, 0x01};
    append_profile_record(body, 1, 0x05, 0x0d, 0x00, 0x50, 0xff, "Zuhause");
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, body);

    auto w = arm_write_body(kcan(v));
    CHECK(w.size() >= 4 + 20, "record written");
    if (w.size() >= 4 + 20)
        // (0x05 & ~0x03) | (0x02 & 0x03) = 0x04 | 0x02 = 0x06: charge cleared, climate set,
        // PO_ALLOW_BATTERY (0x04) preserved.
        CHECK(w[4 + 0] == 0x06, "op 0x05 -> 0x06: climate set, charge cleared, allow-battery preserved");

    delete v;
}

// ---------------------------------------------------------------------------
// Passive BCU status decode — PlugState 0x10 / ChargeState 0x11 / ClimateState 0x12
// ---------------------------------------------------------------------------

static std::string str_metric(const char* name) { return g_metrics.strings[name]; }
static bool bool_metric(const char* name) { return g_metrics.numbers[name] != 0.0; }

// Real bodies recorded on the car.
static const std::vector<uint8_t> kCsIdle     = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00};  // idle
static const std::vector<uint8_t> kCsIgnition = {0x00, 0x00, 0x00, 0x0a, 0x00, 0x2b, 0x00};  // ignition on
static const std::vector<uint8_t> kCsRunning  = {0x11, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00};  // climate running
static const std::vector<uint8_t> kCsWindow   = {0x11, 0x00, 0x00, 0x0a, 0x00, 0xcc, 0x10};  // climate + windscreen heating running
// The 79-byte GetAll reply at a wake.
static const std::vector<uint8_t> kGetAll = {
    0x03, 0x00, 0x25, 0x00, 0x04, 0x00,                                // 0x02 BAP_Config
    0x08, 0x00, 0x78, 0x07, 0xfe, 0xe0, 0x00, 0x00, 0x00, 0x00,        // 0x03 FunctionList (len 8)
    0x0a,                                                              // 0x04 heartbeat
    0x00,                                                              // 0x0D
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,                                // 0x0E FSG_Setup
    0x00,                                                              // 0x0F
    0x0f, 0x00,                                                        // 0x10 PlugState
    0x09, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01,  // 0x11 ChargeState (len 9)
    0x07, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00,              // 0x12 ClimateState (len 7)
    0x03, 0x00,                                                        // 0x13 TimerState
    0x08, 0x00, 0xff, 0xff, 0xff, 0x08, 0x1e, 0x3e, 0x01, 0x00,        // 0x14 timer 1
    0x08, 0x00, 0xff, 0xff, 0xff, 0x09, 0x00, 0xc0, 0x03, 0x00,        // 0x15 timer 2
    0x08, 0x00, 0x1a, 0x08, 0x08, 0x10, 0x05, 0x01, 0x02, 0x00,        // 0x16 timer 3
};
// The GetAll at a wake while AC charging carries real values: plugged,
// supply active; ChargeState AC running, SOC 79 %, 160 min remaining.
static const std::vector<uint8_t> kGetAllCharging = {
    0x03, 0x00, 0x25, 0x00, 0x04, 0x00,                                // 0x02 BAP_Config
    0x08, 0x00, 0x78, 0x07, 0xfe, 0xe0, 0x00, 0x00, 0x00, 0x00,        // 0x03 FunctionList (len 8)
    0x0a,                                                              // 0x04 heartbeat
    0x00,                                                              // 0x0D
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,                                // 0x0E FSG_Setup
    0x00,                                                              // 0x0F
    0x0f, 0x11,                                                        // 0x10 PlugState
    0x09, 0x00, 0x12, 0x4f, 0xa0, 0x00, 0xff, 0xff, 0x00, 0xff, 0x21,  // 0x11 ChargeState (len 9)
    0x07, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00,              // 0x12 ClimateState (len 7)
    0x03, 0x02,                                                        // 0x13 TimerState
    0x08, 0x00, 0xff, 0xff, 0xff, 0x08, 0x1e, 0x02, 0x01, 0x00,        // 0x14 timer 1
    0x08, 0x00, 0xff, 0xff, 0xff, 0x09, 0x00, 0xc0, 0x03, 0x00,        // 0x15 timer 2
    0x08, 0x00, 0x1a, 0x08, 0x08, 0x10, 0x05, 0x01, 0x02, 0x00,        // 0x16 timer 3
};

// Pure decoders and names: known values by name (also those not seen on a car yet), undefined
// values "unknown (N)".
void test_status_decoders_and_names() {
    printf("\ntest_status_decoders_and_names\n");
    using namespace bap::egolf;
    char s[160];

    ClimateState cs;
    CHECK(decodeClimateState(kCsWindow.data(), (uint16_t)kCsWindow.size(), cs), "ClimateState decodes");
    CHECK(cs.mode == 0x11 && cs.state == CS_RUNNING && cs.heaterState == CS_RUNNING &&
          cs.heaters == CH_WINDOW_FRONT, "ClimateState fields: mode / state / heater state / heaters");
    CHECK(!decodeClimateState(kCsWindow.data(), 6, cs), "short ClimateState refused");

    climateStateName(CS_RUNNING, s, sizeof(s));
    CHECK(strcmp(s, "running") == 0, "climate 12 = running");
    climateStateName(CS_ABORT_BATTERY_LOW, s, sizeof(s));
    CHECK(strcmp(s, "aborted: battery low") == 0, "climate 10 = battery low");
    climateStateName(5, s, sizeof(s));
    CHECK(strcmp(s, "unknown (5)") == 0, "climate 5 = unknown (5)");
    climateModeNames(0x11, s, sizeof(s));
    CHECK(strcmp(s, "climating,ventilation") == 0, "mode 0x11 = climating,ventilation");
    climateModeNames(0x0a, s, sizeof(s));
    CHECK(strcmp(s, "defrost,cooling") == 0, "mode 0x0a = defrost,cooling");
    climateModeNames(0x00, s, sizeof(s));
    CHECK(strcmp(s, "none") == 0, "mode 0x00 = none");
    climateModeNames(0x84, s, sizeof(s));
    CHECK(strcmp(s, "heating,unknown bits 0x80") == 0, "mode with an undefined bit");
    climateHeaterNames(0x13, s, sizeof(s));
    CHECK(strcmp(s, "seat front left,seat front right,front window") == 0,
          "heaters 0x13 = FL + FR + front window");
    climateHeaterNames(0x13, s, 12);
    CHECK(strlen(s) == 11, "names truncate safely to the buffer");

    ChargeState chs;
    const uint8_t cb[] = {0x31, 0x3e};
    CHECK(decodeChargeState(cb, 2, chs) && chs.mode == CHM_CONDITIONING && chs.state == CHS_IDLE &&
          chs.soc == 62 && chs.remainingMin == 0xFFFF, "ChargeState 31 3e = conditioning / idle / 62 %");
    const uint8_t charging[] = {0x12, 0x4a, 0xaf, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11};  // on-car, AC
    CHECK(decodeChargeState(charging, sizeof(charging), chs) && chs.mode == CHM_AC &&
          chs.state == CHS_RUNNING && chs.soc == 74 && chs.remainingMin == 175,
          "AC charging: AC / running / 74 % / 175 min remaining");
    const uint8_t idleFull[] = {0x01, 0x52, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01};
    CHECK(decodeChargeState(idleFull, sizeof(idleFull), chs) && chs.remainingMin == 0xFFFF,
          "not charging: remaining time ff ff = none");
    chargeModeName(CHM_CONDITIONING, s, sizeof(s));
    CHECK(strcmp(s, "conditioning") == 0, "charge mode 3 = conditioning");
    chargeStateName(CHS_ABORT_NO_SUPPLY, s, sizeof(s));
    CHECK(strcmp(s, "aborted: power supply not available") == 0, "charge state 11 name");

    PlugState ps;
    const uint8_t pb[] = {0x0f, 0x00};
    CHECK(decodePlugState(pb, 2, ps) && ps.lockSetup == 0 && ps.lockState == 15 && ps.supplyState == 0 &&
          ps.plugState == 0, "PlugState 0f 00 = unlocked / no error / inactive / unplugged");
    plugStateName(1, s, sizeof(s));
    CHECK(strcmp(s, "plugged") == 0, "plug 1 = plugged (confirmed on-car)");

    // GetAll split against the real 79-byte reply.
    const uint8_t* val = nullptr;
    uint16_t vlen = 0;
    CHECK(kGetAll.size() == 79, "GetAll fixture is 79 bytes");
    CHECK(findGetAllValue(kGetAll.data(), (uint16_t)kGetAll.size(), FUNC_CLIMATE_STATE, &val, &vlen) &&
          vlen == 7 && memcmp(val, kCsIdle.data(), 7) == 0, "GetAll: ClimateState found");
    CHECK(findGetAllValue(kGetAll.data(), (uint16_t)kGetAll.size(), FUNC_CHARGE_STATE, &val, &vlen) &&
          vlen == 9 && val[0] == 0x01 && val[1] == 0xff, "GetAll: ChargeState found");
    CHECK(findGetAllValue(kGetAll.data(), (uint16_t)kGetAll.size(), FUNC_PLUG_STATE, &val, &vlen) &&
          vlen == 2 && val[0] == 0x0f, "GetAll: PlugState found");
    CHECK(!findGetAllValue(kGetAll.data(), 78, FUNC_CLIMATE_STATE, &val, &vlen),
          "GetAll: a truncated body is refused");
    std::vector<uint8_t> longer = kGetAll;
    longer.push_back(0x00);
    CHECK(!findGetAllValue(longer.data(), (uint16_t)longer.size(), FUNC_CLIMATE_STATE, &val, &vlen),
          "GetAll: a body with a different layout is refused");
}

// ClimateState -> metrics: state / mode / heaters, the standard heating / cooling flags, the windscreen
// metric, the raw bytes. Passive: no TX.
void test_climate_state_metrics() {
    printf("\ntest_climate_state_metrics\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    CHECK(str_metric("xvg.v.env.climate.state") == "idle", "idle -> state 'idle'");
    CHECK(str_metric("xvg.v.env.climate.mode") == "none", "idle -> mode 'none'");
    CHECK(str_metric("xvg.v.env.climate.raw") == "00 00 00 0a 00 bb 00", "raw bytes published");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, {0x05, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00});
    CHECK(str_metric("xvg.v.env.climate.state") == "running", "running -> state 'running'");
    CHECK(str_metric("xvg.v.env.climate.mode") == "climating,heating", "mode 0x05 = climating,heating");
    CHECK(bool_metric("ms_v_env_heating") && !bool_metric("ms_v_env_cooling"), "v.e.heating on, cooling off");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, {0x09, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00});
    CHECK(!bool_metric("ms_v_env_heating") && bool_metric("ms_v_env_cooling"), "mode 0x09: v.e.cooling on");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsWindow);
    CHECK(bool_metric("xvg.v.env.heated_front_window"), "heater bit 0x10 -> heated_front_window on");
    CHECK(str_metric("xvg.v.env.climate.heaters") == "front window", "heaters = 'front window'");
    CHECK(str_metric("xvg.v.env.climate.heaterstate") == "running", "seat/window state = 'running'");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsRunning);
    CHECK(!bool_metric("xvg.v.env.heated_front_window"), "heater bit clear -> heated_front_window off");
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "passive decode transmits nothing");

    delete v;
}

// v.e.hvac: the fresh BCU ClimateState owns it during a BCU climate session (running / idle / aborted);
// the clima ECU bit (0x5EA) decides when the car is in use ("ignition on") or ClimateState is stale.
void test_climate_state_owns_hvac() {
    printf("\ntest_climate_state_owns_hvac\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    auto ecu_on  = make_kcan_frame(v, 0x5EA, {0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00});
    auto ecu_off = make_kcan_frame(v, 0x5EA, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsRunning);
    CHECK(hvac_on(), "ClimateState running -> v.e.hvac on");
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    CHECK(!hvac_on(), "ClimateState idle -> v.e.hvac off at once");
    v->IncomingFrameCan3(&ecu_on);
    CHECK(!hvac_on(), "fresh BCU idle: the 0x5EA bit does not override it");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIgnition);
    v->IncomingFrameCan3(&ecu_on);
    CHECK(hvac_on(), "'ignition on' (car in use): the 0x5EA bit decides");
    v->IncomingFrameCan3(&ecu_off);
    CHECK(!hvac_on(), "'ignition on': 0x5EA bit off -> v.e.hvac off");

    // Stale: no ClimateState for > 30 s while the bus stays awake -> 0x5EA decides again.
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    for (int i = 0; i < 31; i++) {
        v->IncomingFrameCan3(&ecu_off);  // keeps the bus alive
        call_ticker1(v, i);
    }
    v->IncomingFrameCan3(&ecu_on);
    CHECK(hvac_on(), "stale ClimateState (31 s): the 0x5EA bit decides");

    delete v;
}

// Run Ticker1 n times (n seconds).
static void tick_secs(OvmsVehicleVWeGolf* v, int n) {
    static uint32_t t = 1000;
    for (int i = 0; i < n; i++) call_ticker1(v, t++);
}

// The same with the clock running, for code that measures time.
static void clock_secs(OvmsVehicleVWeGolf* v, int n) {
    for (int i = 0; i < n; i++) {
        g_tick_count += 1000;  // mock: 1 tick = 1 ms
        tick_secs(v, 1);
    }
}

static const std::vector<uint8_t> kCsBattLow = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xab, 0x00};

// Notifications fire on an observed transition into an abort value, once. The normal end of a remote
// session (driver switches on / opens a door) and a stale abort state at wake stay quiet. Climate
// notifications are held for 15 s (see test_climate_abort_held); charge / plug ones are immediate.
void test_status_abort_notifications() {
    printf("\ntest_status_abort_notifications\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    const std::vector<uint8_t>& battLow = kCsBattLow;

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, battLow);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 0, "first state seen (no transition): no notification");
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsRunning);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, battLow);
    tick_secs(v, 14);
    CHECK(MyNotify.count == 0, "running -> battery low: held for 15 s");
    tick_secs(v, 1);
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.climate", "running -> battery low notifies");
    CHECK(MyNotify.last_value == "Climate stopped: aborted: battery low", "climate abort text");
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, battLow);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 1, "repeat of the same state: no second notification");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, battLow);
    tick_secs(v, 15);
    CHECK(MyNotify.count == 2 && MyNotify.last_value == "Climate not started: aborted: battery low",
          "idle -> battery low: 'not started'");
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsRunning);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIgnition);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 2, "running -> ignition on (driver got in): no notification");

    // ChargeState: running (AC) -> power supply not available.
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x3e, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01});
    CHECK(str_metric("xvg.v.c.bcu.mode") == "AC" &&
          str_metric("xvg.v.c.bcu.state") == "running", "charge mode / state metrics");
    CHECK(g_metrics.numbers["xvg.v.c.bcu.remaining"] == -1, "remaining ff ff -> -1 (none)");
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x1b, 0x3e, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01});
    CHECK(MyNotify.count == 3 && MyNotify.last_subtype == "xvg.charge" &&
          MyNotify.last_value == "Charging stopped: aborted: power supply not available",
          "charge running -> no supply notifies");

    // PlugState: locked + plugged, then an unlock error.
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x1f, 0x11});
    CHECK(str_metric("xvg.v.c.plug.state") == "plugged" &&
          str_metric("xvg.v.c.plug.lock") == "locked" &&
          str_metric("xvg.v.c.plug.lockerror") == "no error", "plug metrics");
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x13, 0x11});
    CHECK(MyNotify.count == 4 && MyNotify.last_value == "Charge port lock: unlock error",
          "plug unlock error notifies");

    delete v;
}

// v.c.pilot from the supply state (high nibble of byte 1). Sequence of the first three seen on the car: charging, the
// station switched off with the cable still plugged in and locked, and on again.
void test_charge_pilot() {
    printf("\ntest_charge_pilot\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    auto pilot = [] { return StandardMetrics.ms_v_charge_pilot->AsBool(); };

    inject_plug(v, 0x1f, 0x11);
    CHECK(pilot(), "supply active -> pilot on");
    inject_plug(v, 0x1f, 0x01);
    CHECK(!pilot(), "station switched off -> pilot off");
    inject_plug(v, 0x1f, 0x21);
    inject_plug(v, 0x1f, 0xf1);
    CHECK(!pilot() && g_metrics.write_count("ms_v_charge_pilot") == 2, "supply 2 / 15 -> last value (off) kept");
    inject_plug(v, 0x1f, 0x11);
    inject_plug(v, 0x1f, 0x21);
    inject_plug(v, 0x1f, 0xf1);
    CHECK(pilot(), "supply 2 / 15 -> last value (on) kept");
    inject_plug(v, 0x0f, 0x00);
    CHECK(!pilot(), "unplugged -> pilot off");

    delete v;
}

// A seat / window heating state that is not defined for it ("unknown (N)") is only logged. A false
// alert seen on the car ("Window/seat heating not started: unknown (14)") came from such a value,
// read from a ClimateState stitched together from two telegrams.
void test_heater_unknown_state_no_alert() {
    printf("\ntest_heater_unknown_state_no_alert\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbe, 0x00});
    CHECK(str_metric("xvg.v.env.climate.heaterstate") == "unknown (14)", "heater state 14 shown as unknown (14)");
    CHECK(MyNotify.count == 0, "heater idle -> unknown (14): no notification");
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xb7, 0x00});
    tick_secs(v, 15);
    CHECK(MyNotify.count == 1 &&
          MyNotify.last_value == "Window/seat heating not started: aborted: device error",
          "heater -> device error (a named abort) still notifies");

    delete v;
}

// A climate abort value is held 15 s: one that turns back into running within that time is only
// logged; one that stays is notified; the driver getting in drops it; a later abort value replaces the
// held one. ("Power reduction" without the climating mode bit is used as the abort here; with the bit
// it means climate still runs, see test_climate_power_reduction.)
void test_climate_abort_held() {
    printf("\ntest_climate_abort_held\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    const std::vector<uint8_t> running  = {0x05, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00};  // [WIRE]
    const std::vector<uint8_t> powerRed = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xeb, 0x00};  // not climating
    const uint8_t F = bap::egolf::FUNC_CLIMATE_STATE;

    inject_bap_status(v, F, running);
    inject_bap_status(v, F, powerRed);
    CHECK(str_metric("xvg.v.env.climate.state") == "aborted: power reduction",
          "the metric shows the abort at once");
    CHECK(!hvac_on(), "abort -> v.e.hvac off");
    tick_secs(v, 2);
    inject_bap_status(v, F, running);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 0, "running -> abort -> running 2 s later: no notification");

    inject_bap_status(v, F, powerRed);
    tick_secs(v, 15);
    CHECK(MyNotify.count == 1 && MyNotify.last_value == "Climate stopped: aborted: power reduction",
          "abort that stays 15 s: notified");

    inject_bap_status(v, F, running);
    inject_bap_status(v, F, powerRed);
    tick_secs(v, 3);
    inject_bap_status(v, F, kCsIgnition);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 1, "held abort, then ignition on (driver got in): dropped");

    inject_bap_status(v, F, running);
    inject_bap_status(v, F, powerRed);
    tick_secs(v, 3);
    inject_bap_status(v, F, kCsBattLow);
    tick_secs(v, 12);
    CHECK(MyNotify.count == 2 && MyNotify.last_value == "Climate stopped: aborted: battery low",
          "another abort while held: the latest is notified, 15 s after the first");

    // Seat / window heating: running -> device error -> running.
    inject_bap_status(v, F, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbc, 0x00});
    inject_bap_status(v, F, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xb7, 0x00});
    tick_secs(v, 2);
    inject_bap_status(v, F, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbc, 0x00});
    tick_secs(v, 20);
    CHECK(MyNotify.count == 2, "heating running -> device error -> running: no notification");

    delete v;
}

// "Power reduction" with the climating mode bit still set: climate keeps running at reduced power
// (seen on the car: flipping with "running" every few seconds for minutes, and held for 21 s and 89 s,
// mode climating + heating throughout). v.e.hvac and the state metric stay "running", no notification;
// the raw metric keeps the reported bytes.
void test_climate_power_reduction() {
    printf("\ntest_climate_power_reduction\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    const std::vector<uint8_t> running = {0x05, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00};  // [WIRE]
    const std::vector<uint8_t> reduced = {0x05, 0x00, 0x00, 0x0a, 0x00, 0xeb, 0x00};  // [WIRE]
    const uint8_t F = bap::egolf::FUNC_CLIMATE_STATE;

    inject_bap_status(v, F, running);
    CHECK(hvac_on(), "running -> v.e.hvac on");

    // Flipping: power reduction for ~1 s, running for a few seconds, many times.
    bool hvac_stayed_on = true, state_stayed_running = true;
    for (int i = 0; i < 30; i++) {
        inject_bap_status(v, F, reduced);
        if (!hvac_on()) hvac_stayed_on = false;
        if (str_metric("xvg.v.env.climate.state") != "running") state_stayed_running = false;
        tick_secs(v, 1);
        inject_bap_status(v, F, running);
        tick_secs(v, 4);
    }
    CHECK(hvac_stayed_on, "30 power reductions while climating: v.e.hvac stays on");
    CHECK(state_stayed_running, "30 power reductions while climating: state metric stays 'running'");

    // Held for 89 s: the BCU repeats it in its ~13 s heartbeat, the bus stays awake (clima ECU frames).
    auto ecu_on = make_kcan_frame(v, 0x5EA, {0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00});
    inject_bap_status(v, F, reduced);
    CHECK(str_metric("xvg.v.env.climate.raw") == "05 00 00 0a 00 eb 00", "the raw metric keeps the reported value");
    for (int s = 1; s <= 89; s++) {
        v->IncomingFrameCan3(&ecu_on);
        tick_secs(v, 1);
        if (s % 13 == 0) inject_bap_status(v, F, reduced);
    }
    CHECK(hvac_on() && str_metric("xvg.v.env.climate.state") == "running", "89 s of power reduction: still running");
    inject_bap_status(v, F, running);
    tick_secs(v, 20);
    CHECK(MyNotify.count == 0, "no notification for any power reduction while climating");

    // The real end of the session still behaves as before.
    inject_bap_status(v, F, reduced);
    inject_bap_status(v, F, {0x05, 0x00, 0x00, 0x0a, 0x00, 0xfb, 0x00});  // completed
    CHECK(!hvac_on() && str_metric("xvg.v.env.climate.state") == "completed", "completed after a reduction -> off");
    tick_secs(v, 20);
    CHECK(MyNotify.count == 0, "completed: no notification");

    delete v;
}

// The GetAll reply at a wake carries all three properties. While charging they are real; at a wake
// while not charging plug / charge are placeholders (SOC 0xFF) and must not overwrite the status, only
// ClimateState is taken. The bus going to sleep resets the climate metrics but keeps plug / charge
// (charging continues with the bus asleep), and a charge abort found at the next wake still notifies.
void test_status_from_getall_and_sleep() {
    printf("\ntest_status_from_getall_and_sleep\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Placeholder GetAll alone: climate taken, plug / charge left alone.
    inject_bap_status(v, bap::egolf::FUNC_BAP_GETALL, kGetAll);
    CHECK(str_metric("xvg.v.env.climate.state") == "idle", "placeholder GetAll -> climate state 'idle'");
    CHECK(str_metric("xvg.v.c.bcu.state") == "no data" && str_metric("xvg.v.c.bcu.raw") == "",
          "placeholder GetAll -> charge state not taken");
    CHECK(str_metric("xvg.v.c.plug.state") == "no data", "placeholder GetAll -> plug state not taken");

    // Order seen on the car: the correct PlugState status, then the placeholder GetAll, then ChargeState.
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x1f, 0x11});
    inject_bap_status(v, bap::egolf::FUNC_BAP_GETALL, kGetAll);
    CHECK(str_metric("xvg.v.c.plug.state") == "plugged" && str_metric("xvg.v.c.plug.lock") == "locked" &&
          str_metric("xvg.v.c.plug.supply") == "active", "status kept: placeholder GetAll doesn't say 'unplugged'");
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x01, 0x50, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01});
    CHECK(str_metric("xvg.v.c.bcu.state") == "idle" && str_metric("xvg.v.c.bcu.raw") == "01 50 ff ff ff ff 00 ff 01",
          "ChargeState status taken");
    inject_bap_status(v, bap::egolf::FUNC_BAP_GETALL, kGetAll);
    CHECK(str_metric("xvg.v.c.bcu.raw") == "01 50 ff ff ff ff 00 ff 01", "placeholder GetAll keeps the real SOC");

    // A GetAll with a valid SOC (wake while charging) is taken whole.
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x0f, 0x00});
    inject_bap_status(v, bap::egolf::FUNC_BAP_GETALL, kGetAllCharging);
    CHECK(str_metric("xvg.v.c.plug.state") == "plugged" && str_metric("xvg.v.c.plug.supply") == "active",
          "charging GetAll -> plug 'plugged', supply 'active'");
    CHECK(str_metric("xvg.v.c.bcu.mode") == "AC" && str_metric("xvg.v.c.bcu.state") == "running" &&
          g_metrics.numbers["xvg.v.c.bcu.remaining"] == 160, "charging GetAll -> AC running, 160 min");

    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsWindow);
    CHECK(hvac_on() && bool_metric("xvg.v.env.heated_front_window"), "running with windscreen");
    // AC charging (on-car bytes), then the bus goes to sleep while the car keeps charging.
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x4a, 0xaf, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11});
    inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x1f, 0x11});
    for (int i = 0; i <= 10; i++) call_ticker1(v, i);  // no frames: KCAN goes to sleep (10 s)
    CHECK(!hvac_on(), "KCAN asleep -> v.e.hvac off");
    CHECK(str_metric("xvg.v.env.climate.state") == "running", "status kept until the BCU is silent 30 s");
    for (int i = 11; i <= 31; i++) call_ticker1(v, i);  // no BCU status on any bus for > 30 s
    CHECK(str_metric("xvg.v.env.climate.state") == "no data", "asleep -> climate state 'no data'");
    CHECK(!hvac_on() && !bool_metric("xvg.v.env.heated_front_window") && !bool_metric("ms_v_env_heating"),
          "asleep -> hvac / windscreen / heating off");
    CHECK(str_metric("xvg.v.env.climate.raw") == "11 00 00 0a 00 cc 10", "raw keeps the last bytes seen");
    CHECK(str_metric("xvg.v.c.plug.state") == "plugged" && str_metric("xvg.v.c.plug.supply") == "active" &&
          str_metric("xvg.v.c.bcu.state") == "running", "asleep -> plug / charge metrics keep their values");
    CHECK(g_metrics.numbers["xvg.v.c.bcu.remaining"] == 175, "asleep -> remaining time keeps 175 min");

    // Next wake: the charge was aborted while the car slept -> still notifies.
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x1b, 0x4c, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x11});
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.charge",
          "charge aborted while asleep -> notified at wake");

    // A climate start still runs with ClimateState frames interleaved.
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(sent_trigger(kcan(v)), "climate start still triggers with ClimateState frames interleaved");

    delete v;
}

// One BCU status frame on KCAN, received at `ms` (mock: 1 tick = 1 ms).
struct TimedFrame { uint32_t ms; std::vector<uint8_t> d; };
static void feed_kcan_timed(OvmsVehicleVWeGolf* v, const std::vector<TimedFrame>& frames) {
    for (const TimedFrame& t : frames) {
        g_tick_count = t.ms;
        CAN_frame_t f{};
        f.MsgID = BAP_STS_ID;
        f.origin = v->m_can3;
        f.FIR.B.DLC = (uint8_t)t.d.size();
        for (size_t i = 0; i < t.d.size(); i++) f.data.u8[i] = t.d[i];
        v->IncomingFrameCan3(&f);
    }
}

// A BCU telegram's CAN frames on `group`, as the BCU sends them.
static std::vector<std::vector<uint8_t>> bcu_frames(uint8_t op, uint8_t func, const std::vector<uint8_t>& body,
                                                    uint8_t group) {
    std::vector<std::vector<uint8_t>> out;
    auto sink = [&](const uint8_t* d, uint8_t dlc) -> bool { out.emplace_back(d, d + dlc); return true; };
    bap::sendElement(sink, (bap::Opcode)op, bap::egolf::kLsg, func, body.data(), (uint16_t)body.size(), group);
    return out;
}

// The BCU sends an unprompted GetAll right after a change it made itself. Its values are from before
// the change, and it completes after the new statuses: a property whose status completed after the
// GetAll's first frame keeps the status. A GetAll that started after the status is used.
void test_status_getall_older_than_status() {
    printf("\ntest_status_getall_older_than_status\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Climate run time over, real KCAN frames (times in ms): heartbeats with climate running, then the
    // BCU's GetAll on group 0 (start 540070, end 540820) with the ChargeState (group 1) and ClimateState
    // (group 2) statuses of the stop interleaved and complete at 540470 / 540520.
    feed_kcan_timed(v, {
        {535060, {0x39, 0x50, 0x0f, 0x00}},
        {536060, {0x80, 0x09, 0x39, 0x51, 0x31, 0x4e, 0xff, 0xff}},
        {536110, {0xc0, 0xff, 0xff, 0x00, 0xff, 0x01}},
        {537060, {0x80, 0x07, 0x39, 0x52, 0x05, 0x00, 0x00, 0x0a}},
        {537110, {0xc0, 0x00, 0xcb, 0x00}},
        {538060, {0x39, 0x53, 0x03, 0x00}},
        {539060, {0x80, 0x08, 0x39, 0x54, 0xff, 0xff, 0xff, 0x08}},
        {539110, {0xc0, 0x1e, 0x02, 0x01, 0x00}},
    });
    CHECK(str_metric("xvg.v.env.climate.state") == "running" && hvac_on(), "before: climate running");
    feed_kcan_timed(v, {
        {539990, {0x49, 0x42, 0x03, 0x00, 0x25, 0x00, 0x04, 0x00}},
        {540070, {0x80, 0x4f, 0x49, 0x41, 0x03, 0x00, 0x25, 0x00}},
        {540120, {0xc0, 0x04, 0x00, 0x08, 0x00, 0x78, 0x07, 0xfe}},
        {540170, {0xc1, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00}},
        {540220, {0xc2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
        {540270, {0xc3, 0x0f, 0x00, 0x09, 0x00, 0x31, 0x4e, 0xff}},
        {540320, {0x90, 0x09, 0x49, 0x51, 0x01, 0x4e, 0xff, 0xff}},
        {540370, {0xa0, 0x07, 0x49, 0x52, 0x00, 0x00, 0x00, 0x0a}},
        {540420, {0xc4, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01, 0x07}},
        {540470, {0xd0, 0xff, 0xff, 0x00, 0xff, 0x01}},
        {540520, {0xe0, 0x00, 0xbb, 0x00}},
    });
    CHECK(str_metric("xvg.v.env.climate.state") == "idle" && !hvac_on(), "climate stop status: idle, v.e.hvac off");
    feed_kcan_timed(v, {
        {540570, {0xc5, 0x00, 0x05, 0x00, 0x00, 0x0a, 0x00, 0xcb}},
        {540620, {0xc6, 0x00, 0x03, 0x00, 0x08, 0x00, 0xff, 0xff}},
        {540670, {0xc7, 0xff, 0x08, 0x1e, 0x02, 0x01, 0x00, 0x08}},
        {540720, {0xc8, 0x00, 0xff, 0xff, 0xff, 0x09, 0x00, 0xc0}},
        {540770, {0xc9, 0x03, 0x00, 0x08, 0x00, 0x1a, 0x0c, 0x02}},
        {540820, {0xca, 0x0f, 0x05, 0x01, 0x02, 0x00}},
    });
    CHECK(str_metric("xvg.v.env.climate.state") == "idle" && !hvac_on() && !bool_metric("ms_v_env_heating"),
          "GetAll started before the stop: climate stays idle, v.e.hvac / heating off");
    CHECK(str_metric("xvg.v.c.bcu.raw") == "01 4e ff ff ff ff 00 ff 01",
          "GetAll started before the stop: ChargeState keeps the status");
    CHECK(MyNotify.count == 0, "no notification");

    // Charge target reached: ChargeState status "idle" completes inside a GetAll that still says "running".
    const std::vector<uint8_t> kChsIdle = {0x01, 0x4f, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0x01};
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x4f, 0xa0, 0x00, 0xff, 0xff, 0x00, 0xff, 0x21});
    CHECK(str_metric("xvg.v.c.bcu.state") == "running", "charge running");
    auto ga = bcu_frames(bap::OP_STATUS, bap::egolf::FUNC_BAP_GETALL, kGetAllCharging, 0);
    auto st = bcu_frames(bap::OP_STATUS, bap::egolf::FUNC_CHARGE_STATE, kChsIdle, 1);
    std::vector<TimedFrame> seq;
    uint32_t t = 600000;
    seq.push_back({t, ga[0]});
    for (auto& f : st) seq.push_back({t += 50, f});
    for (size_t i = 1; i < ga.size(); i++) seq.push_back({t += 50, ga[i]});
    feed_kcan_timed(v, seq);
    CHECK(str_metric("xvg.v.c.bcu.state") == "idle" && str_metric("xvg.v.c.bcu.raw") == "01 4f ff ff ff ff 00 ff 01",
          "GetAll started before the charge end: ChargeState stays idle");

    // A GetAll that starts after the last status is used: SOC and remaining time move on without a
    // ChargeState status.
    inject_bap_status(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x4e, 0xaa, 0x00, 0xff, 0xff, 0x00, 0xff, 0x21});
    t += 12000;
    seq.clear();
    for (auto& f : ga) seq.push_back({t += 50, f});
    feed_kcan_timed(v, seq);
    CHECK(str_metric("xvg.v.c.bcu.raw") == "12 4f a0 00 ff ff 00 ff 21" &&
          g_metrics.numbers["xvg.v.c.bcu.remaining"] == 160, "GetAll started after the status: used (160 min)");

    // After the bus has slept, a GetAll is used whatever the clock says (no stale status time).
    for (int i = 0; i <= 31; i++) call_ticker1(v, i);  // no BCU status for > 30 s
    std::vector<uint8_t> later = kGetAllCharging;
    later[31] = 0x96;                                    // ChargeState remaining 150 min
    auto ga2 = bcu_frames(bap::OP_STATUS, bap::egolf::FUNC_BAP_GETALL, later, 0);
    seq.clear();
    t = 1000;                                            // clock behind the last status (wrapped)
    for (auto& f : ga2) seq.push_back({t += 50, f});
    feed_kcan_timed(v, seq);
    CHECK(g_metrics.numbers["xvg.v.c.bcu.remaining"] == 150, "after sleep: the next GetAll is used");

    g_tick_count = 0;
    delete v;
}

// ---------------------------------------------------------------------------
// OCU-style arming: climate and window heating as separate sequences
// ---------------------------------------------------------------------------

static const uint8_t kBothWindows =
    bap::egolf::PO2_WINDOW_HEATERS;

// make_profile0_array with a chosen operation2 byte (record [1], body index 7).
static std::vector<uint8_t> make_profile0_array_op2(uint8_t op, uint8_t op2) {
    std::vector<uint8_t> b = make_profile0_array(op);
    b[7] = op2;
    return b;
}

// Run a trigger op from CP_PROFILE through the arm: inject profile 0 (op / op2), return the RA0
// record written (empty if the arm write was skipped).
static std::vector<uint8_t> arm_record(OvmsVehicleVWeGolf* v, uint8_t op, uint8_t op2) {
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array_op2(op, op2));
    inject_plug(v);  // a charge start waits for it
    auto arm = arm_write_body(kcan(v));
    if (arm.size() < 4 + 20) return {};
    return std::vector<uint8_t>(arm.begin() + 4, arm.end());
}

// Climate arms cabin climate only (OCU setOperation(false, true, false, false)): the window heater
// bits are cleared, seat bits stay as stored.
void test_climate_arm_clears_window_bits() {
    printf("\ntest_climate_arm_clears_window_bits\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    auto rec = arm_record(v, 0x31, 0x03);  // charge + FL seat; front + rear window stored
    CHECK(rec.size() >= 20, "climate arm writes the RA0 record");
    if (rec.size() >= 20) {
        CHECK(rec[0] == 0x36, "op 0x31 -> 0x36: climate + on-battery, charge cleared, FL seat kept");
        CHECK(rec[1] == 0x00, "op2 0x03 -> 0x00: window heater bits cleared");
        CHECK(rec[12] == 0x78, "temperature preserved");
    }
    delete v;

    // Same op but window bits stored: the arm must still write (skip-write compares op2 too).
    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    v->CommandClimateControl(true);
    rec = arm_record(v, 0x06, 0x01);
    CHECK(rec.size() >= 20 && rec[1] == 0x00, "op already 0x06 but op2 0x01 -> write op2 0x00 (no skip)");
    CHECK(!sent_trigger(kcan(v)), "trigger waits for the arm echo");
    delete v;

    // Op and op2 already right: skip the write, trigger at once.
    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    v->CommandClimateControl(true);
    rec = arm_record(v, 0x06, 0x00);
    CHECK(rec.empty(), "op 0x06 / op2 0x00 already armed -> write skipped");
    CHECK(sent_trigger(kcan(v)), "skipped arm triggers immediately");
    delete v;

    // Charge clears the window bits too.
    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    v->CommandStartCharge();
    rec = arm_record(v, 0x06, 0x03);
    CHECK(rec.size() >= 20 && rec[0] == 0x01 && rec[1] == 0x00, "charge arm: op 0x01, op2 cleared");
    delete v;
}

// ClimateState with climate idle and the seat / window heater state running with both windows on.
static const std::vector<uint8_t> kHeatBothNoClimate = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbc, 0x30};
// ClimateState with climate idle and the heater state running with the rear window on. [WIRE]
static const std::vector<uint8_t> kHeatRearNoClimate = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbc, 0x20};

// Number of OperationMode triggers "29 58 00 <flag>" (1 start, 0 stop) sent on the command id.
static int count_triggers(canbus* bus, uint8_t flag);

// Window heating = the OCU's StartWindowHeating: op 0x04 (no climate, no charge) + op2 front + rear,
// then the same trigger; confirmed by the ClimateState heater state without touching v.e.hvac.
void test_window_heat_sequence() {
    printf("\ntest_window_heat_sequence\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "WindowHeat(true, both) accepted");
    auto rec = arm_record(v, 0x06, 0x00);  // after a climate start
    CHECK(rec.size() >= 20, "window heat arm writes the RA0 record");
    if (rec.size() >= 20) {
        CHECK(rec[0] == 0x04, "op 0x06 -> 0x04: on-battery only, climate cleared");
        CHECK(rec[1] == 0x03, "op2 0x00 -> 0x03: front + rear window");
        CHECK(rec[2] == 0x20 && rec[12] == 0x78 && memcmp(rec.data() + 20, "Optionen", 8) == 0,
              "current, temperature and name preserved");
    }
    CHECK(!sent_trigger(kcan(v)), "no trigger before the arm echo");
    inject_arm_echo(v);
    CHECK(sent_trigger(kcan(v)), "arm echo releases '29 58 00 01'");
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kHeatBothNoClimate);
    CHECK(!hvac_on(), "window heating confirm leaves v.e.hvac alone");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "confirmed window heating releases with no notification");
    delete v;

    // Seat bits stay as stored (the OCU keeps them); OFF arms the same bits, then stops.
    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().WindowHeat(false, kBothWindows), "WindowHeat(false, both) accepted");
    rec = arm_record(v, 0x16, 0x00);
    CHECK(rec.size() >= 20 && rec[0] == 0x14 && rec[1] == 0x03, "OFF: op 0x16 -> 0x14 (FL seat kept), op2 0x03");
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 0) == 1, "OFF sends '29 58 00 00'");
    delete v;
}

// A START the BCU processes and then reports failed (39 58 Processing, then 49 58 00 — e.g. a
// front-window-only start) ends the command at once: no more triggers, one notification. Without
// a Processing indication a "49 58 00" is not taken as a refusal; Processing then 01 confirms.
void test_start_refused() {
    printf("\ntest_start_refused\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    auto result_off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    auto result_on  = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});

    CHECK(v->test_batctrl().WindowHeat(true, bap::egolf::PO2_WINDOW_HEATER_FRONT), "front-only start accepted");
    arm_record(v, 0x16, 0x00);
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 1) == 1, "one START trigger after the arm echo");
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&result_off);
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(count_triggers(kcan(v), 1) == 1, "processed + 49 58 00 -> no further START triggers");
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value.find("not started by the car") != std::string::npos,
          "one notification: not started by the car");
    CHECK(MyNotify.last_value == "WindowHeat command failed: not started by the car (it processed the start "
                                 "and reported it failed)", "the notification is not truncated");
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "the next command is accepted");
    delete v;

    // "49 58 00" without Processing (e.g. a stale echo): keep waiting / retrying as before.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
    arm_record(v, 0x16, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&result_off);
    call_ticker1(v, 1);
    call_ticker1(v, 2);
    CHECK(count_triggers(kcan(v), 1) == 2, "no Processing: a 49 58 00 does not end the command (trigger re-sent)");
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&result_on);
    inject_bap_status(v, bap::egolf::FUNC_CLIMATE_STATE, kHeatBothNoClimate);
    for (int i = 3; i <= VWEGOLF_BATCTRL_WAKE_SECS + 3; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "Processing, 49 58 01, heater running: confirmed with no notification");
    delete v;

    // Climate the same way (seen on the car: a climate start while the car was in use, and one while
    // plugged in without supply): processed, then 49 58 00 -> failed at once, one trigger, v.e.hvac off.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    result_off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    CHECK(v->CommandClimateControl(true) == Success, "climate start accepted");
    arm_record(v, 0x04, 0x00);
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 1) == 1, "climate: one START trigger after the arm echo");
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&result_off);
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(count_triggers(kcan(v), 1) == 1, "climate: processed + 49 58 00 -> not re-sent");
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.climate" && MyNotify.last_value ==
          "Climate command failed: not started by the car (it processed the start and reported it failed)",
          "climate: failed at once, not started by the car");
    CHECK(!hvac_on(), "climate: v.e.hvac stays off");
    delete v;
}

// A window heating STOP while a fresh ClimateState says heating isn't running ends at once, with
// no arm and no trigger (the OCU's check; such a stop left the BCU in Processing for 25 s on-car). With
// heating running, or no ClimateState heard, the stop goes out as before.
void test_heat_stop_when_idle() {
    printf("\ntest_heat_stop_when_idle\n");
    using namespace bap::egolf;
    const std::vector<uint8_t> kHeatIdle    = {0x11, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00};  // climate running
    const std::vector<uint8_t> kHeatRunning = {0x11, 0x00, 0x00, 0x0a, 0x00, 0xcc, 0x20};  // + rear window
    // Only a ClimateState since the command began counts (csBeforeBegin: an older one is not used).
    struct Case { const std::vector<uint8_t>* cs; bool csBeforeBegin; bool stopSent; const char* what; };
    const Case cases[] = {
        {&kHeatIdle,    false, false, "window OFF, heater idle -> no arm, no stop"},
        {&kHeatRunning, false, true,  "window OFF, heater running -> arm + stop"},
        {nullptr,       false, true,  "window OFF, no ClimateState heard -> arm + stop"},
        {&kHeatIdle,    true,  true,  "window OFF, idle status only from before the command -> arm + stop"},
    };
    for (const Case& c : cases) {
        g_metrics = MetricStore{};
        MyNotify = OvmsNotify{};
        auto* v = new OvmsVehicleVWeGolf();
        if (c.cs && c.csBeforeBegin) inject_bap_status(v, FUNC_CLIMATE_STATE, *c.cs);
        CHECK(v->test_batctrl().WindowHeat(false, kBothWindows), "stop accepted");
        advance_to_profile_phase(v);
        if (c.cs && !c.csBeforeBegin) inject_bap_status(v, FUNC_CLIMATE_STATE, *c.cs);  // the wake GetAll
        kcan(v)->tx_log.clear();
        inject_bap_status(v, FUNC_PROFILES_ARRAY, make_profile0_array_op2(0x16, 0x00));
        const int arms = arm_write_body(kcan(v)).empty() ? 0 : 1;
        if (arms) inject_arm_echo(v);
        const int stops = count_triggers(kcan(v), 0);
        CHECK(stops == arms && stops == (c.stopSent ? 1 : 0), c.what);
        if (!c.stopSent) {
            for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
            CHECK(MyNotify.count == 0, "nothing to stop: ends as done, no failure notification");
            CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "the next command is accepted");
        }
        delete v;
    }
}

// One window (TEST): the arm replaces only the window bits of op2 with the requested one; the other
// op2 bits (park heater 0x04 / 0x08) stay as read.
void test_window_heat_single() {
    printf("\ntest_window_heat_single\n");
    using namespace bap::egolf;
    struct Case { uint8_t windows, op2In, op2Out; const char* what; };
    const Case cases[] = {
        {PO2_WINDOW_HEATER_REAR,  0x00, 0x02, "rear only: op2 0x00 -> 0x02"},
        {PO2_WINDOW_HEATER_FRONT, 0x00, 0x01, "front only: op2 0x00 -> 0x01"},
        {PO2_WINDOW_HEATER_REAR,  0x03, 0x02, "both stored -> rear: 0x03 -> 0x02 (replaced, not OR)"},
        {PO2_WINDOW_HEATER_REAR,  0x0c, 0x0e, "park heater bits kept: 0x0c -> 0x0e"},
    };
    for (const Case& c : cases) {
        g_metrics = MetricStore{};
        auto* v = new OvmsVehicleVWeGolf();
        CHECK(v->test_batctrl().WindowHeat(true, c.windows), "single-window WindowHeat accepted");
        auto rec = arm_record(v, 0x16, c.op2In);
        CHECK(rec.size() >= 20 && rec[0] == 0x14 && rec[1] == c.op2Out, c.what);
        delete v;
    }

    // Already armed for the same window: no write, trigger at once.
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().WindowHeat(true, PO2_WINDOW_HEATER_REAR), "rear again accepted");
    auto rec = arm_record(v, 0x14, 0x02);
    CHECK(rec.empty() && sent_trigger(kcan(v)), "op 0x14 / op2 0x02 already armed -> skip write, trigger");
    delete v;

    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    CHECK(!v->test_batctrl().WindowHeat(true, 0), "no window selected -> refused");
    CHECK(!v->test_batctrl().WindowHeat(true, PO2_PARK_HEATER), "a non-window bit alone -> refused");
    delete v;
}

// Window heating is confirmed from the ClimateState heater state (low nibble of byte 5) and the
// heater bits (byte 6), not from 49 58: during climate the BCU answered a windscreen start with
// "49 58 01" at once while no heater came on (seen on the car). A matching 49 58 only stops the trigger
// from being re-sent. Climate (high nibble) plays no part: a rear window start without climate confirms.
void test_heat_confirm_from_climate_state() {
    printf("\ntest_heat_confirm_from_climate_state\n");
    using namespace bap::egolf;
    const uint8_t F = FUNC_CLIMATE_STATE;
    const std::vector<uint8_t> climateOnly  = {0x05, 0x00, 0x00, 0x0a, 0x00, 0xcb, 0x00};  // [WIRE]
    const std::vector<uint8_t> climateRear  = {0x05, 0x00, 0x00, 0x0a, 0x00, 0xcc, 0x20};  // [WIRE]
    const std::vector<uint8_t> idle         = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00};  // [WIRE]
    const std::vector<uint8_t> bitsNotRun   = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x20};  // heater idle, bit set

    // Windscreen during climate: immediate 49 58 01, the heater state never runs -> failed, one trigger.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto on  = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    auto off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    inject_bap_status(v, F, climateOnly);
    CHECK(v->test_batctrl().WindowHeat(true, PO2_WINDOW_HEATER_FRONT), "windscreen start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&on);
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) {
        if (i % 13 == 1) inject_bap_status(v, F, climateOnly);
        call_ticker1(v, i);
    }
    CHECK(count_triggers(kcan(v), 1) == 1, "answered trigger is not re-sent");
    CHECK(MyNotify.count == 1 && MyNotify.last_type == "alert" && MyNotify.last_value ==
          "WindowHeat command failed: not started by the car (the heater did not come on)",
          "49 58 01 without the heater running -> failed");
    delete v;

    // Both windows during climate, only the rear runs -> success with an info note.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    inject_bap_status(v, F, climateOnly);
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&on);
    inject_bap_status(v, F, climateRear);
    CHECK(hvac_on(), "climate stays on");
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 1 && MyNotify.last_type == "info" && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value == "Window heating on: rear window; not started by the car: front window",
          "partial start -> info note naming the window the car did not start");
    delete v;

    // Rear window without climate (heater bit set, heater state idle first: not enough) -> confirmed.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    CHECK(v->test_batctrl().WindowHeat(true, PO2_WINDOW_HEATER_REAR), "rear start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    inject_bap_status(v, F, bitsNotRun);
    call_ticker1(v, 1);
    call_ticker1(v, 2);
    CHECK(count_triggers(kcan(v), 1) == 2, "heater bit with the heater state idle: not confirmed (trigger re-sent)");
    inject_bap_status(v, F, kHeatRearNoClimate);
    v->IncomingFrameCan3(&on);
    CHECK(!hvac_on(), "rear window alone leaves v.e.hvac off");
    for (int i = 3; i <= VWEGOLF_BATCTRL_WAKE_SECS + 3; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "rear window running without climate: confirmed, no notification");
    delete v;

    // Stop: 49 58 00 alone doesn't confirm; the heater state leaving "running" does.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    CHECK(v->test_batctrl().WindowHeat(false, PO2_WINDOW_HEATER_REAR), "rear stop accepted");
    arm_record(v, 0x04, 0x02);  // no ClimateState heard yet -> arm + stop
    inject_arm_echo(v);
    v->IncomingFrameCan3(&off);
    inject_bap_status(v, F, kHeatRearNoClimate);  // a heartbeat from before the stop
    call_ticker1(v, 1);
    inject_bap_status(v, F, idle);
    for (int i = 2; i <= VWEGOLF_BATCTRL_WAKE_SECS + 2; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "stop confirmed once the heater state is idle");
    delete v;

    // Stop that the car never carries out -> "not stopped by the car".
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    CHECK(v->test_batctrl().WindowHeat(false, PO2_WINDOW_HEATER_REAR), "rear stop accepted");
    arm_record(v, 0x04, 0x02);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&off);
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) {
        if (i % 13 == 1) inject_bap_status(v, F, climateRear);
        call_ticker1(v, i);
    }
    CHECK(MyNotify.count == 1 && MyNotify.last_value ==
          "WindowHeat command failed: not stopped by the car (the heater is still on)", "heater still on -> failed");
    delete v;
}

// A partial window heating start is noted only if the missing heater is still off kHeatNoteSecs (10 s)
// after the start was confirmed: a heater that comes on a few seconds after the first cancels it, and so
// does a new window heating command. The command itself ends as before and doesn't hold up the next one.
void test_heat_partial_note_grace() {
    printf("\ntest_heat_partial_note_grace\n");
    using namespace bap::egolf;
    const uint8_t F = FUNC_CLIMATE_STATE;

    // Windscreen 3 s after the rear: no note.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&on);
    inject_bap_status(v, F, kHeatRearNoClimate);  // confirmed, windscreen missing
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) {
        if (i == 3) inject_bap_status(v, F, kHeatBothNoClimate);
        call_ticker1(v, i);
    }
    CHECK(MyNotify.count == 0, "windscreen on 3 s after the rear -> no note");
    delete v;

    // Windscreen never comes on: the note after 10 s, not before.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&on);
    inject_bap_status(v, F, kHeatRearNoClimate);
    for (int i = 1; i <= 9; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "no note within the first 9 s");
    call_ticker1(v, 10);
    CHECK(MyNotify.count == 1 && MyNotify.last_type == "info" && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value == "Window heating on: rear window; not started by the car: front window",
          "note after 10 s naming the window still off");
    for (int i = 11; i <= 30; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 1, "the note goes out once");
    delete v;

    // A new window heating command within the 10 s drops the note.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
    arm_record(v, 0x06, 0x00);
    inject_arm_echo(v);
    v->IncomingFrameCan3(&on);
    inject_bap_status(v, F, kHeatRearNoClimate);
    for (int i = 1; i <= 4; i++) call_ticker1(v, i);  // the start has ended
    CHECK(v->test_batctrl().WindowHeat(false, kBothWindows), "stop accepted within the 10 s");
    for (int i = 5; i <= 15; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "new window heating command -> old note dropped");
    delete v;

    // The heating that started stops within the 10 s (the car cut it, an abort, its own controls): the
    // note goes out at once (next tick) instead of being lost.
    const std::vector<uint8_t> frontOnly = {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbc, 0x10};
    struct Stop { const std::vector<uint8_t>* start; std::vector<uint8_t> cs; const char* text; const char* what; };
    const Stop stops[] = {
        {&kHeatRearNoClimate, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00},
         "Window heating on: rear window; not started by the car: front window",
         "rear stopped (heater idle) at 5 s -> note sent at once"},
        {&kHeatRearNoClimate, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xba, 0x00},
         "Window heating on: rear window; not started by the car: front window",
         "heater aborted (battery low) at 5 s -> note sent at once"},
        {&frontOnly, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xbb, 0x00},
         "Window heating on: front window; not started by the car: rear window",
         "only the windscreen started, cut after 5 s -> note names the rear"},
    };
    for (const Stop& c : stops) {
        g_metrics = MetricStore{};
        MyNotify = OvmsNotify{};
        v = new OvmsVehicleVWeGolf();
        on = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
        CHECK(v->test_batctrl().WindowHeat(true, kBothWindows), "both-window start accepted");
        arm_record(v, 0x06, 0x00);
        inject_arm_echo(v);
        v->IncomingFrameCan3(&on);
        inject_bap_status(v, F, *c.start);
        for (int i = 1; i <= 4; i++) call_ticker1(v, i);
        inject_bap_status(v, F, c.cs);
        call_ticker1(v, 5);
        CHECK(MyNotify.count == 1 && MyNotify.last_type == "info" && MyNotify.last_value == c.text, c.what);
        for (int i = 6; i <= 12; i++) call_ticker1(v, i);
        CHECK(MyNotify.count == 1, "the note goes out once");
        delete v;
    }
}

// A start for heaters that already run, by a ClimateState received since the command began (the wake
// GetAll), finishes at once with no arm and no trigger, as the OCU does. A ClimateState from before the
// command is not used, and a start for more heaters than run goes out as usual.
void test_heat_start_already_running() {
    printf("\ntest_heat_start_already_running\n");
    using namespace bap::egolf;
    const uint8_t F = FUNC_CLIMATE_STATE;
    struct Case { uint8_t windows; bool csAfterBegin; bool skipped; const char* what; };
    const Case cases[] = {
        {PO2_WINDOW_HEATER_REAR, true,  true,  "rear already running (status since the start) -> nothing sent"},
        {PO2_WINDOW_HEATER_REAR, false, false, "rear running, status only from before the command -> start sent"},
        {kBothWindows,           true,  false, "both requested, only the rear runs -> start sent"},
    };
    for (const Case& c : cases) {
        g_metrics = MetricStore{};
        MyNotify = OvmsNotify{};
        auto* v = new OvmsVehicleVWeGolf();
        if (!c.csAfterBegin) inject_bap_status(v, F, kHeatRearNoClimate);
        CHECK(v->test_batctrl().WindowHeat(true, c.windows), "start accepted");
        advance_to_profile_phase(v);
        if (c.csAfterBegin) inject_bap_status(v, F, kHeatRearNoClimate);  // the wake GetAll
        kcan(v)->tx_log.clear();
        inject_bap_status(v, FUNC_PROFILES_ARRAY, make_profile0_array_op2(0x06, 0x00));
        const bool armed = !arm_write_body(kcan(v)).empty();
        if (armed) inject_arm_echo(v);
        const bool sent = armed || count_triggers(kcan(v), 1) > 0;
        CHECK(sent == !c.skipped, c.what);
        if (c.skipped) {
            for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
            CHECK(MyNotify.count == 0, "already running: done, no notification");
        }
        delete v;
    }
}

// ---------------------------------------------------------------------------
// Command handling: one command at a time, trigger sent once, reply waits, armed-profile logging
// ---------------------------------------------------------------------------

// One command at a time: a remote command is refused while another is in flight, also in the last
// seconds after its result (CP_DONE) until the outcome is published, and accepted again after that.
void test_busy_guard() {
    printf("\ntest_busy_guard\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    CHECK(v->CommandClimateControl(true) == Success, "climate ON accepted");
    advance_to_profile_phase(v);
    CHECK(v->CommandClimateControl(false) == Fail, "climate OFF refused while ON is in flight");
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value.find("refused") != std::string::npos, "refusal notifies on xvg.climate");
    CHECK(!v->test_batctrl().WindowHeat(true, kBothWindows) && MyNotify.last_subtype == "xvg.climate",
          "window heating refused while climate is in flight, notifies on xvg.climate");
    CHECK(v->CommandStartCharge() == Fail, "charge refused while climate is in flight");
    CHECK(v->CommandSetChargeCurrent(10) == Fail, "charge current refused while climate is in flight");
    CHECK(MyNotify.last_subtype == "xvg.charge", "charge refusals notify on xvg.charge");
    // The same command again (e.g. the scheduled climate restart, every 10 s while v.e.hvac is off) is
    // accepted without an alert and without restarting the running one.
    const int alerts = MyNotify.count;
    CHECK(v->CommandClimateControl(true) == Success, "climate ON repeated while ON is in flight: accepted");
    CHECK(MyNotify.count == alerts, "the repeat raises no alert");

    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));  // skip -> trigger
    auto echo = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    v->IncomingFrameCan3(&echo);  // confirmed -> CP_DONE
    const int before = MyNotify.count;
    CHECK(v->CommandClimateControl(true) == Success && MyNotify.count == before,
          "a repeat of the confirmed climate ON: Success, no alert");
    CHECK(v->CommandStartCharge() == Fail, "still refused right after the confirmation (CP_DONE)");
    CHECK(MyNotify.last_value == "Charge refused: a Climate command is still finishing — try again in a few seconds",
          "CP_DONE refusal says 'still finishing'");
    StandardMetrics.ms_v_env_hvac->SetValue(true);
    CHECK(v->CommandStopCharge() == Fail &&
          MyNotify.last_value == "Can't stop charging while climate is on — stop climate first",
          "charge stop with climate on: the climate reason comes first, not 'still finishing'");
    StandardMetrics.ms_v_env_hvac->SetValue(false);
    for (uint32_t i = 1; i <= 3; i++) call_ticker1(v, i);
    CHECK(v->CommandStartCharge() == Success, "accepted once the climate command has finished");
    delete v;

    // A rejected command's failure alert is published by the next tick; a command arriving before
    // that is refused instead of overwriting the failed one's state, so the alert is not lost.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    inject_plug(v);                                                                    // arm
    inject_arm_echo(v);                                                                // -> trigger
    auto err = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x58});  // OP_ERROR, func 0x18 -> CP_DONE
    v->IncomingFrameCan3(&err);
    CHECK(v->CommandClimateControl(true) == Fail, "climate refused while the rejected charge is finishing");
    CHECK(v->CommandStartCharge() == Fail, "a repeat of the rejected charge is refused too, not Success");
    CHECK(MyNotify.last_value == "Charge refused: a Charge command is still finishing — try again in a few seconds",
          "the repeat's refusal says 'still finishing'");
    for (uint32_t i = 1; i <= 3; i++) call_ticker1(v, i);
    CHECK(MyNotify.last_subtype == "xvg.charge" &&
          MyNotify.last_value == "Charge command failed: rejected by the battery control unit",
          "the rejected charge's failure alert is still sent");
    delete v;
}

// Number of OperationMode triggers "29 58 00 <flag>" sent on the command id (flag 1 START, 0 STOP).
static int count_triggers(canbus* bus, uint8_t flag) {
    int n = 0;
    for (auto& f : ext_frames(bus, BAP_CMD_ID))
        if (f.len == 4 && f.data[0] == 0x29 && f.data[1] == 0x58 && f.data[3] == flag) n++;
    return n;
}

// Fresh vehicle with a climate command up to its trigger: profile 0 read as charge (0x01), so the arm
// writes, then the arm echo releases the trigger (CP_CONFIRM). Metrics and notifications are reset.
static OvmsVehicleVWeGolf* climate_to_confirm(bool on) {
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->CommandClimateControl(on) == Success, on ? "climate ON accepted" : "climate OFF accepted");
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));  // arm write
    inject_arm_echo(v);
    return v;
}

// The START trigger goes out once, as the OCU sends it: while the BCU reports Processing (39 58, every
// 300 ms on-car) it is not re-sent; only when nothing is heard for the backstop time (a lost frame) is
// it re-fired. A command that runs out of time while still Processing says so in its notification.
void test_processing_holds_retry() {
    printf("\ntest_processing_holds_retry\n");
    auto* v = climate_to_confirm(true);
    auto processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    auto result_on  = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x01});
    CHECK(count_triggers(kcan(v), 1) == 1, "one START trigger after the arm echo");
    for (int i = 1; i <= 8; i++) {
        v->IncomingFrameCan3(&processing);
        call_ticker1(v, i);
    }
    CHECK(count_triggers(kcan(v), 1) == 1, "8 s of Processing -> still one START trigger");
    call_ticker1(v, 9);
    call_ticker1(v, 10);
    CHECK(count_triggers(kcan(v), 1) == 2, "Processing stops for 2 s -> trigger re-sent (lost-reply backstop)");
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&result_on);
    for (int i = 11; i <= VWEGOLF_BATCTRL_WAKE_SECS + 11; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "49 58 01: confirmed with no notification");
    delete v;

    // Still Processing when the wake window ends: one trigger, and the notification says so.
    v = climate_to_confirm(false);
    processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) {
        v->IncomingFrameCan3(&processing);
        call_ticker1(v, i);
    }
    CHECK(count_triggers(kcan(v), 0) == 1, "STOP trigger sent once while Processing");
    CHECK(MyNotify.count == 1 && MyNotify.last_value.find("still processing") != std::string::npos,
          "timeout while Processing -> 'the car was still processing it'");
    delete v;
}

// Number of arm-write telegrams (segmented "80 <len> 29 59" starts) on the command id.
static int arm_writes(canbus* bus) {
    int n = 0;
    for (auto& f : ext_frames(bus, BAP_CMD_ID))
        if (f.len >= 4 && f.data[0] == 0x80 && f.data[2] == 0x29 && f.data[3] == 0x59) n++;
    return n;
}

// The arm ack took up to 1.35 s on-car; the backstop must not re-arm before ~2 s (ticks are whole
// seconds, so the first one can land right after the write), but still re-arms if the ack is lost.
void test_arm_echo_wait() {
    printf("\ntest_arm_echo_wait\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));  // write -> ARM_WAIT
    CHECK(arm_writes(kcan(v)) == 1, "one arm write");
    call_ticker1(v, 1);
    call_ticker1(v, 2);
    CHECK(arm_writes(kcan(v)) == 1, "no re-arm after 2 ticks (ack may take ~1.4 s)");
    call_ticker1(v, 3);
    CHECK(arm_writes(kcan(v)) == 2, "ack lost: re-arm after 3 ticks");
    CHECK(!sent_trigger(kcan(v)), "still no trigger without the ack");
    inject_arm_echo(v);
    CHECK(sent_trigger(kcan(v)), "the ack releases the trigger");
    delete v;
}

// Number of profile GetArray requests ("80 04 19 59 ..", first frame) sent on the command id.
static int profile_gets(canbus* bus) {
    int n = 0;
    for (auto& f : ext_frames(bus, BAP_CMD_ID))
        if (f.len >= 4 && f.data[0] == 0x80 && f.data[1] == 0x04 && f.data[2] == 0x19 && f.data[3] == 0x59) n++;
    return n;
}

// The profile 0 read reply took 1.85 s on-car and the 2 s backstop re-sent the GET under
// it; the read now waits 3 ticks like the arm ack, and a lost reply is still re-requested.
void test_profile_read_wait() {
    printf("\ntest_profile_read_wait\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    CHECK(profile_gets(kcan(v)) == 1, "one profile GET after the handshake ack");
    call_ticker1(v, 1);
    call_ticker1(v, 2);
    CHECK(profile_gets(kcan(v)) == 1, "no second GET after 2 ticks (reply may take ~1.9 s)");
    call_ticker1(v, 3);
    CHECK(profile_gets(kcan(v)) == 2, "reply lost: GET re-sent after 3 ticks");
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));
    CHECK(arm_writes(kcan(v)) == 1, "the reply drives the arm");
    delete v;
}

// The armed-profile log check compares only the BCU's answer to our write (addressed to OVMS, SET flag
// 0x80): a read reply -- another client's (id 1) or a late one to our own GET -- can still show the
// profile from before the write (seen on the car) and must not warn.
void test_armed_profile_log_own_id_only() {
    printf("\ntest_armed_profile_log_own_id_only\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));  // write 0x01 -> 0x06
    int before = g_log_warnings;
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01, 0x11));  // id 1, old op
    CHECK(g_log_warnings == before, "id 1 report with the old op: no warning");
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01, 0x32));  // own GET reply, old op
    CHECK(g_log_warnings == before, "late own read reply with the old op: no warning");
    CHECK(!sent_trigger(kcan(v)), "read replies don't release the trigger");
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06, 0xb3));  // answer to the write
    CHECK(g_log_warnings == before, "answer to the write with the armed op: no warning");
    delete v;

    // The answer to our write shows another op: warning.
    g_metrics = MetricStore{};
    v = new OvmsVehicleVWeGolf();
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));  // write 0x01 -> 0x06
    before = g_log_warnings;
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01, 0xb4));
    CHECK(g_log_warnings == before + 1, "answer to the write with another op: warning");
    delete v;
}

// A BAP error while no command is running (a late answer, or one to another client's request) is ignored:
// it must not leave the controller busy, which nothing would reset.
void test_error_while_idle_ignored() {
    printf("\ntest_error_while_idle_ignored\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto err = make_kcan_frame(v, BAP_STS_ID, {0x79, 0x58, 0x42});  // OP_ERROR, func 0x18, code 0x42
    v->IncomingFrameCan3(&err);
    for (uint32_t i = 1; i <= 3; i++) call_ticker1(v, i);
    CHECK(v->CommandClimateControl(true) == Success, "climate accepted after an error while idle");
    CHECK(MyNotify.count == 0, "no refusal alert");
    delete v;
}

// Climate OFF stops the scheduled climate restart (as the base OvmsVehicle::CommandClimateControl does),
// also when the OFF itself is refused as busy; ON leaves it alone.
void test_climate_off_stops_scheduled_restart() {
    printf("\ntest_climate_off_stops_scheduled_restart\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    v->m_climate_restart = true;
    v->m_climate_restart_ticker = 20;
    CHECK(v->CommandClimateControl(true) == Success, "climate ON accepted");
    CHECK(v->m_climate_restart && v->m_climate_restart_ticker == 20, "ON keeps the scheduled restart");
    CHECK(v->CommandClimateControl(false) == Fail, "OFF refused while ON is in flight");
    CHECK(!v->m_climate_restart && v->m_climate_restart_ticker == 0, "OFF stops the scheduled restart anyway");
    delete v;
}

// The Result (49 58) ends the Processing, also when it does not match the request: a timeout after it is
// not reported as "still processing".
void test_result_clears_processing() {
    printf("\ntest_result_clears_processing\n");
    auto* v = climate_to_confirm(true);
    auto processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    auto result_off = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&processing);
    v->IncomingFrameCan3(&result_off);  // START answered 00: no confirm
    for (int i = 1; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 1 && MyNotify.last_value.find("still processing") == std::string::npos,
          "failure after a Result is not reported as 'still processing'");
    delete v;

    // Processing that stops (its Result lost on the bus): the backstop re-sends the trigger and the
    // timeout is not reported as "still processing" either.
    v = climate_to_confirm(true);
    processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    for (int i = 1; i <= 4; i++) {
        v->IncomingFrameCan3(&processing);
        call_ticker1(v, i);
    }
    for (int i = 5; i <= VWEGOLF_BATCTRL_WAKE_SECS + 5; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 1 && MyNotify.last_value.find("still processing") == std::string::npos,
          "Processing stopped long before the timeout: not reported as 'still processing'");
    delete v;
}

// A charge current change without a running charge waits for its write echo (49 59 bx, up to 1.35 s
// on-car) in CP_CONFIRM: re-written only after 3 ticks. A 39 58 there (another client's trigger) does
// not hold that backstop.
void test_write_echo_wait() {
    printf("\ntest_write_echo_wait\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->CommandSetChargeCurrent(10) == Success, "charge current accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));  // write -> CP_CONFIRM
    CHECK(arm_writes(kcan(v)) == 1, "one profile write");
    auto processing = make_kcan_frame(v, BAP_STS_ID, {0x39, 0x58, 0x00});
    for (uint32_t i = 1; i <= 2; i++) {
        v->IncomingFrameCan3(&processing);
        call_ticker1(v, i);
    }
    CHECK(arm_writes(kcan(v)) == 1, "no re-write after 2 ticks (echo may take ~1.4 s)");
    v->IncomingFrameCan3(&processing);
    call_ticker1(v, 3);
    CHECK(arm_writes(kcan(v)) == 2, "echo lost: re-written after 3 ticks, a foreign 39 58 does not hold it");
    delete v;
}

// The arm echo is a bare ack; a pos-0 record reported during the command is only logged, never gates
// the trigger. Compact RA6 records decode, but are never used as the arm base.
void test_ra6_and_echo_logging() {
    printf("\ntest_ra6_and_echo_logging\n");
    using namespace bap::egolf;

    // RA6 record for pos 0 as another client would see it: lead 0x21 = client id 2 (OCU), flags 0x46 =
    // PosTransmit + RA6, one element: pos 0, op 0x04, op2 0x03, 32 A, target 0.
    const std::vector<uint8_t> ra6 = {0x21, 0x01, 0x46, 0x00, 0x01, 0x00, 0x04, 0x03, 0x20, 0x00};
    Profile profs[2];
    ArrayResult ares;
    size_t n = decodeProfileArray(ra6.data(), (uint16_t)ra6.size(), profs, 2, &ares);
    CHECK(n == 1 && ares.complete && ares.recordAddr == 6, "RA6 array decodes one record, type reported");
    CHECK(n == 1 && profs[0].position == 0 && profs[0].operation == 0x04 &&
          profs[0].operation2 == 0x03 && profs[0].maxCurrent == 0x20, "RA6 fields: op / op2 / current");
    // Other record types (here RA1) are not modeled: reported malformed, never read with the RA0 layout.
    std::vector<uint8_t> ra1 = make_profile0_array(0x06, 0x21);
    ra1[2] = (uint8_t)((ra1[2] & 0xF0) | 0x01);
    n = decodeProfileArray(ra1.data(), (uint16_t)ra1.size(), profs, 2, &ares);
    CHECK(n == 0 && ares.malformed, "RA1 array: malformed, nothing decoded");

    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();
    v->CommandClimateControl(true);
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    // An own-id RA6 reply in the read phase must not arm anything.
    std::vector<uint8_t> ownRa6 = ra6;
    ownRa6[0] = 0x31;
    inject_bap_status(v, FUNC_PROFILES_ARRAY, ownRa6);
    CHECK(arm_write_body(kcan(v)).empty() && !sent_trigger(kcan(v)), "compact record is never the arm base");
    inject_bap_status(v, FUNC_PROFILES_ARRAY, make_profile0_array(0x01));
    CHECK(!arm_write_body(kcan(v)).empty(), "the full RA0 record then arms");
    // A record reported while waiting for the echo (OCU id, RA6) is logged only: still no trigger.
    inject_bap_status(v, FUNC_PROFILES_ARRAY, ra6);
    CHECK(!sent_trigger(kcan(v)), "a reported record does not release the trigger");
    inject_arm_echo(v);
    CHECK(sent_trigger(kcan(v)), "the arm echo does");
    delete v;
}

// RA0 [7..11] re-modeled (u16 duration, u16 range, packed unit / setup): decode -> encode stays
// byte-identical, so the read-modify-write is unaffected.
void test_profile_widths_roundtrip() {
    printf("\ntest_profile_widths_roundtrip\n");
    using namespace bap::egolf;
    std::vector<uint8_t> body = make_profile0_array(0x06);
    body[6 + 7] = 0x34; body[6 + 8] = 0x12;   // duration 0x1234
    body[6 + 9] = 0x78; body[6 + 10] = 0x56;  // range 0x5678
    body[6 + 11] = 0x21;                      // unit 2, setup 1
    Profile p[1];
    CHECK(decodeProfileArray(body.data(), (uint16_t)body.size(), p, 1) == 1, "profile decodes");
    CHECK(p[0].targetChargeDuration == 0x1234 && p[0].targetChargeRange == 0x5678 && p[0].unitRange == 2 &&
          p[0].rangeCalculationSetup == 1, "duration u16 [7-8], range u16 [9-10], [11] nibbles");
    uint8_t out[64];
    size_t len = encodeProfile(out, sizeof(out), p[0]);
    CHECK(len == body.size() - 6 && memcmp(out, body.data() + 6, len) == 0, "encode is byte-identical");
}

// ClimateState bytes 1-4 / heater state and ChargeState byte 8.
void test_status_extra_fields() {
    printf("\ntest_status_extra_fields\n");
    using namespace bap::egolf;
    ClimateState cs;
    const uint8_t cb[] = {0x11, 0x78, 0x00, 0x0a, 0x00, 0xbc, 0x30};
    CHECK(decodeClimateState(cb, sizeof(cb), cs) && cs.temperatureRaw == 0x78 && cs.temperatureUnit == 0 &&
          cs.climatingTimeRaw == 10 && cs.state == CS_IDLE && cs.heaterState == CS_RUNNING &&
          cs.heaters == (CH_WINDOW_FRONT | CH_WINDOW_REAR), "ClimateState bytes 1-4 and both nibbles");

    ChargeState chs;
    const uint8_t charging[] = {0x12, 0x4a, 0xaf, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11};
    CHECK(decodeChargeState(charging, sizeof(charging), chs) && chs.has8 && chs.startReason == 1 &&
          chs.batteryClimateState == 1, "ChargeState byte 8 0x11 = start reason 1 / battery climate 1");
    const uint8_t shortCs[] = {0x12, 0x4a, 0xaf, 0x00};
    CHECK(decodeChargeState(shortCs, sizeof(shortCs), chs) && !chs.has8, "no byte 8 -> has8 false");
    char s[48];
    chargeStartReasonName(1, s, sizeof(s));
    CHECK(strcmp(s, "timer 1") == 0, "start reason 1 = timer 1 (seen on the car)");
    chargeStartReasonName(5, s, sizeof(s));
    CHECK(strcmp(s, "immediately") == 0, "start reason 5 = immediately (seen on the car)");
    chargeStartReasonName(3, s, sizeof(s));
    CHECK(strcmp(s, "timer 3") == 0, "start reason 3 = timer 3 (seen on the car)");
    chargeStartReasonName(0, s, sizeof(s));
    CHECK(strcmp(s, "none") == 0, "start reason 0 = none (no charge started)");
    chargeStartReasonName(6, s, sizeof(s));
    CHECK(strcmp(s, "push button") == 0, "start reason 6 = push button (not seen on a car yet)");
    chargeStateName(CHS_COMPLETED, s, sizeof(s));
    CHECK(strcmp(s, "completed") == 0, "charge state completed (seen on the car)");
    climateStateName(CS_COMPLETED, s, sizeof(s));
    CHECK(strcmp(s, "completed") == 0, "climate state completed (seen on the car)");
    climateStateName(CS_ABORT_POWER_REDUCTION, s, sizeof(s));
    CHECK(strcmp(s, "aborted: power reduction") == 0, "climate state power reduction (seen on the car)");

    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    inject_bap_status(v, FUNC_CHARGE_STATE, {0x12, 0x4a, 0xaf, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11});
    CHECK(str_metric("xvg.v.c.bcu.startreason") == "timer 1", "start reason metric");

    inject_bap_status(v, FUNC_CLIMATE_STATE, std::vector<uint8_t>(cb, cb + sizeof(cb)));
    CHECK(bool_metric("xvg.v.env.heated_front_window") && bool_metric("xvg.v.env.heated_rear_window"),
          "heater bits 0x30 -> front + rear window metrics");
    CHECK(!hvac_on(), "window heating with cabin climate idle: v.e.hvac off");
    // Heater state running -> battery low notifies (after the 15 s hold); -> ignition on does not.
    inject_bap_status(v, FUNC_CLIMATE_STATE, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xba, 0x00});
    tick_secs(v, 15);
    CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value == "Window/seat heating stopped: aborted: battery low",
          "heater state running -> battery low notifies");
    inject_bap_status(v, FUNC_CLIMATE_STATE, std::vector<uint8_t>(cb, cb + sizeof(cb)));
    inject_bap_status(v, FUNC_CLIMATE_STATE, {0x00, 0x00, 0x00, 0x0a, 0x00, 0xb2, 0x00});
    tick_secs(v, 20);
    CHECK(MyNotify.count == 1, "heater state running -> ignition on: no notification");
    CHECK(!bool_metric("xvg.v.env.heated_rear_window"), "rear window metric clears with the bit");
    delete v;
}

// FCAN (can2) charging fallback: used only while KCAN sleeps, passive only
// ---------------------------------------------------------------------------

// Frame a BCU telegram as a heartbeat and feed it on FCAN (IncomingFrameCan2).
static void inject_fcan_bap(OvmsVehicleVWeGolf* v, uint8_t func, const std::vector<uint8_t>& body) {
    auto sink = [&](const uint8_t* frame, uint8_t dlc) -> bool {
        CAN_frame_t f{};
        f.MsgID = BAP_STS_ID;
        f.origin = v->m_can2;
        f.FIR.B.DLC = dlc;
        for (uint8_t i = 0; i < dlc; i++) f.data.u8[i] = frame[i];
        v->IncomingFrameCan2(&f);
        return true;
    };
    bap::sendElement(sink, bap::OP_HEARTBEAT, bap::egolf::kLsg, func, body.data(),
                     static_cast<uint16_t>(body.size()));
}

static void fcan_frame(OvmsVehicleVWeGolf* v, uint32_t id, std::initializer_list<uint8_t> bytes) {
    CAN_frame_t f = make_kcan_frame(v, id, bytes);
    f.origin = v->m_can2;
    v->IncomingFrameCan2(&f);
}

void test_fcan_charging_fallback() {
    printf("\ntest_fcan_charging_fallback\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    // Recorded on FCAN while AC charging with KCAN asleep.
    const std::initializer_list<uint8_t> charging594 = {0x00, 0xf0, 0x21, 0xe3, 0x01, 0x34, 0x30, 0x0e};
    const std::initializer_list<uint8_t> soc131      = {0x00, 0x00, 0x00, 0x98, 0x00, 0x00, 0xd0, 0xff};

    // KCAN awake: FCAN is ignored (KCAN carries the same frames).
    auto kcan_frame = make_kcan_frame(v, 0x5EA, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    v->IncomingFrameCan3(&kcan_frame);
    fcan_frame(v, 0x594, charging594);
    inject_fcan_bap(v, bap::egolf::FUNC_PLUG_STATE, {0x1f, 0x11});
    CHECK(!StandardMetrics.ms_v_charge_inprogress->AsBool(), "KCAN awake: FCAN 0x594 ignored");
    CHECK(str_metric("xvg.v.c.plug.state") == "no data", "KCAN awake: FCAN BCU status ignored");

    // KCAN asleep (> 10 s without a KCAN frame): the FCAN charging set is decoded.
    for (int i = 0; i <= 10; i++) call_ticker1(v, i);
    fcan_frame(v, 0x594, charging594);
    fcan_frame(v, 0x131, soc131);
    CHECK(StandardMetrics.ms_v_charge_inprogress->AsBool(), "KCAN asleep: FCAN 0x594 -> charging");
    CHECK(StandardMetrics.ms_v_bat_soc->AsFloat() == 76.0f, "KCAN asleep: FCAN 0x131 -> SOC 76 %");
    inject_fcan_bap(v, bap::egolf::FUNC_PLUG_STATE, {0x1f, 0x11});
    inject_fcan_bap(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x4c, 0x9b, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11});
    CHECK(str_metric("xvg.v.c.plug.state") == "plugged" && str_metric("xvg.v.c.bcu.state") == "running" &&
          g_metrics.numbers["xvg.v.c.bcu.remaining"] == 155, "KCAN asleep: FCAN BCU status decoded");
    fcan_frame(v, 0x5F5, {0xdb, 0x00, 0x70, 0x80, 0x14, 0x83, 0x88, 0x14});
    CHECK(StandardMetrics.ms_v_bat_range_est->AsFloat() == 0, "FCAN ids outside the set are ignored");

    // The BCU keeps reporting on FCAN: the climate state holds (no flapping to "no data").
    bool flapped = false;
    for (int i = 0; i < 40; i++) {
        if (i % 13 == 0) inject_fcan_bap(v, bap::egolf::FUNC_CLIMATE_STATE, kCsIdle);
        call_ticker1(v, 100 + i);
        if (str_metric("xvg.v.env.climate.state") != "idle") flapped = true;
    }
    CHECK(!flapped, "FCAN ClimateState every 13 s: climate state stays 'idle' while KCAN sleeps");

    // FCAN never drives the command path: a climate command waiting in CP_WAKE gets no handshake
    // from an FCAN BCU frame (a KCAN one would send "19 42" / "19 41").
    v->CommandClimateControl(true);
    kcan(v)->tx_log.clear();
    inject_fcan_bap(v, bap::egolf::FUNC_CHARGE_STATE, {0x12, 0x4c, 0x9a, 0x00, 0xff, 0xff, 0x00, 0xff, 0x11});
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "FCAN BCU frame: no handshake / command TX");

    delete v;
}

// ---------------------------------------------------------------------------
// The FCAN reassembler gets the receive time too: a continuation more than 500 ms after the previous
// frame drops the message (the KCAN-idle gate and RX overflows can cut FCAN telegrams), so a stale
// start frame can't be completed by another telegram's continuation.
void test_fcan_reassembler_timeout() {
    printf("\ntest_fcan_reassembler_timeout\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto feed = [&](uint32_t ms, std::initializer_list<uint8_t> bytes) {
        g_tick_count = ms;  // mock: 1 tick = 1 ms
        CAN_frame_t f = make_kcan_frame(v, BAP_STS_ID, bytes);
        f.origin = v->m_can2;
        v->IncomingFrameCan2(&f);
    };
    // KCAN asleep (> 10 s without a KCAN frame): FCAN feeds the status. ClimateState running.
    for (int i = 0; i <= 10; i++) call_ticker1(v, i);
    feed(20000, {0x80, 0x07, 0x39, 0x52, 0x11, 0x00, 0x00, 0x0a});
    feed(21000, {0xc0, 0x00, 0xcb, 0x00});
    CHECK(str_metric("xvg.v.env.climate.state") == "no data", "continuation 1 s late -> dropped");
    feed(22000, {0x80, 0x07, 0x39, 0x52, 0x11, 0x00, 0x00, 0x0a});
    feed(22050, {0xc0, 0x00, 0xcb, 0x00});
    CHECK(str_metric("xvg.v.env.climate.state") == "running", "continuation 50 ms later -> running");

    g_tick_count = 0;
    delete v;
}

// SAFETY chokepoint: a profile-set write must hard-cap maxCurrent at 0x20 even when the read-back byte
// is garbled above the limit and the edit does NOT touch current (a value >0x20 bricks charging).
void test_set_profile_hard_caps_current() {
    printf("\ntest_set_profile_hard_caps_current\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    PE e;
    e.fields = PE::F_MINSOC;   // edit minSoC only — current is NOT in the edit
    e.minChargeLevel = 30;
    CHECK(v->test_batctrl().SetProfile(0, e), "SetProfile(0) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // Profile 0 read back with a garbled maxCurrent 0xFF.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06, 0x31, 0xFF));
    auto w = arm_write_body(kcan(v));
    CHECK(w.size() >= 4 + 20, "record written");
    if (w.size() >= 4 + 20)
        CHECK(w[4 + 2] == 0x20, "maxCurrent 0xFF read-back HARD-CAPPED to 0x20 in the write");

    delete v;
}

// A profile whose stored name is too long to model (nameTruncated) can't be safely RMW'd — re-encoding
// would write a shorter name and corrupt the record. The set must ABORT with no write, then report FAILED.
void test_set_profile_truncated_name_aborts() {
    printf("\ntest_set_profile_truncated_name_aborts\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    PE e;
    e.fields = PE::F_TGTSOC;
    e.targetChargeLevel = 80;
    CHECK(v->test_batctrl().SetProfile(1, e), "SetProfile(1) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();

    // Profile 1 with a 30-char name (> kProfileMaxName 24) -> decodes nameTruncated.
    std::vector<uint8_t> body = {0x31, 0x01, 0x40, 0x00, 0x01};
    append_profile_record(body, 1, 0x01, 0x0d, 0x00, 0x50, 0xff, "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, body);

    CHECK(arm_write_body(kcan(v)).empty(), "truncated-name profile: NO write emitted (unsafe RMW aborted)");
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_FAILED, "... FAILED without a tick");
    for (int i = 0; i <= VWEGOLF_BATCTRL_WAKE_SECS + 1; i++) call_ticker1(v, i);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_FAILED,
          "unsafe-to-edit profile reports FAILED, not a silent corruption");

    delete v;
}

// Guard rails: an empty edit is rejected, and a set is refused while another command is in flight.
void test_set_profile_guards() {
    printf("\ntest_set_profile_guards\n");
    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    PE empty;  // fields == 0
    CHECK(!v->test_batctrl().SetProfile(1, empty), "empty edit (no fields) refused");

    PE e; e.fields = PE::F_TGTSOC; e.targetChargeLevel = 80;
    CHECK(v->CommandClimateControl(true) == Success, "climate command starts");
    CHECK(!v->test_batctrl().SetProfile(1, e), "SetProfile refused while a command is in flight");

    delete v;
}

// ---------------------------------------------------------------------------
// Departure timers (xvg charge timer ...): read-back decode + write framing on 0x17332500
// ---------------------------------------------------------------------------

static const uint32_t BAP_TIMER_ID = 0x17332500;  // the MIB's FCAN-local id — we must NOT transmit here

// An 8-byte timer record [year mon day hr min weekdays refId pad]. Recurring => date bytes 0xFF.
static std::vector<uint8_t> timer_rec(uint8_t hr, uint8_t min, uint8_t weekdays, uint8_t refId) {
    return {0xff, 0xff, 0xff, hr, min, weekdays, refId, 0x00};
}

// Reassemble a timer RECORD element (SET_GET, func 0x14..0x17) written on 0x17332500; func_out = its
// func. Empty if none.
static std::vector<uint8_t> timer_record_body(canbus* bus, uint8_t& func_out) {
    bap::AssemblerT<256, 4> asmb;
    for (auto& r : bus->tx_log) {
        if (!r.extended || r.id != BAP_CMD_ID) continue;
        bap::Element el;
        if (asmb.feed(r.data, r.len, el, 0) && el.opcode == bap::OP_SET_GET &&
            el.lsg == bap::egolf::kLsg && bap::egolf::timerSlotForFunc(el.func) >= 1) {
            func_out = el.func;
            return std::vector<uint8_t>(el.body, el.body + el.bodyLen);
        }
    }
    return {};
}

// The last TimerState mask (29 53) written on 0x17332500, or -1 if none.
static int timer_mask_written(canbus* bus) {
    bap::AssemblerT<256, 4> asmb;
    int mask = -1;
    for (auto& r : bus->tx_log) {
        if (!r.extended || r.id != BAP_CMD_ID) continue;
        bap::Element el;
        if (asmb.feed(r.data, r.len, el, 0) && el.opcode == bap::OP_SET_GET &&
            el.lsg == bap::egolf::kLsg && el.func == bap::egolf::FUNC_TIMER_STATE && el.bodyLen >= 1)
            mask = el.body[0];
    }
    return mask;
}

// Timer GETs on 0x17332501: bare "19 53" for TimerState / segmented "80 04 19 5x .." for slots 1-3.
struct TimerGets { int bareState = 0, segState = 0, segSlots = 0, lastSlot = 0; };
static TimerGets timer_gets(canbus* bus) {
    TimerGets g;
    for (auto& r : ext_frames(bus, BAP_CMD_ID)) {
        if (r.len == 2 && r.data[0] == 0x19 && r.data[1] == 0x53) g.bareState++;
        if (r.len == 8 && r.data[0] == 0x80 && r.data[1] == 0x04 && r.data[2] == 0x19) {
            if (r.data[3] == 0x53) g.segState++;
            if (r.data[3] >= 0x54 && r.data[3] <= 0x56) { g.segSlots++; g.lastSlot = r.data[3] - 0x53; }
        }
    }
    return g;
}

void test_timer_list_readonly() {
    printf("\ntest_timer_list_readonly\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    CHECK(v->test_batctrl().ListTimers(), "ListTimers() accepted");
    advance_to_profile_phase(v);   // wake -> handshake -> ack -> timer GET prompts
    kcan(v)->tx_log.clear();

    // The BCU broadcasts the 3 records + the enable mask (inject as STATUS 49 5x / 49 53). Mask last so
    // the "all slots + mask" early-finish fires on the last frame. (A slot-4 broadcast is ignored — the
    // e-Golf has 3 slots; injecting FUNC_TIMER_4 must NOT be stored.)
    inject_bap_status(v, bap::egolf::FUNC_TIMER_1, timer_rec(0x07, 0x00, 0x3e, 0x01));  // 07:00 Mon-Fri p1
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(0x0a, 0x00, 0x40, 0x02));  // 10:00 Sat    p2
    inject_bap_status(v, bap::egolf::FUNC_TIMER_4, timer_rec(0x06, 0x00, 0x02, 0x03));  // slot 4: IGNORED
    inject_bap_status(v, bap::egolf::FUNC_TIMER_3, timer_rec(0x10, 0x1e, 0xfe, 0x00));  // 16:30 daily  p0
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x05, 0x00});                   // slots 1+3 enabled

    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY,
          "timer list READY once mask + all 3 records are in");
    uint8_t f = 0;
    CHECK(timer_record_body(kcan(v), f).empty(), "read-only: NO timer record write emitted");
    CHECK(timer_mask_written(kcan(v)) == -1, "read-only: NO TimerState write emitted");

    bap::egolf::Timer got[4];
    bool seen[4] = {};
    uint8_t mask = 0;
    uint8_t n = v->test_batctrl().GetTimers(got, 4, mask, seen);
    CHECK(n == 3, "3 timer slots returned (e-Golf has 3, not 4)");
    CHECK(mask == 0x05, "enable mask = 0x05 (slots 1+3)");
    CHECK(!seen[3], "slot-4 broadcast was ignored (only 3 slots)");
    if (n == 3) {
        CHECK(seen[0] && got[0].hour == 7 && got[0].weekdays == 0x3e && got[0].refId == 1,
              "slot 1 = 07:00 Mon-Fri, profile 1");
        CHECK(got[2].hour == 16 && got[2].minute == 30 && got[2].weekdays == 0xfe && got[2].refId == 0,
              "slot 3 = 16:30 daily, profile 0");
    }
    CHECK(MyNotify.last_value.empty(), "timer list pushes no user notification");
    delete v;
}

void test_timer_set_writes_record_and_mask() {
    printf("\ntest_timer_set_writes_record_and_mask\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    bap::egolf::Timer t;
    t.hour = 7; t.minute = 0; t.weekdays = 0x3e; t.refId = 1;  // 07:00 Mon-Fri, profile 1 (recurring)
    CHECK(v->test_batctrl().SetTimer(2, t), "SetTimer(slot 2) accepted");
    advance_to_profile_phase(v);

    // ALL timer traffic goes on kCanIdCommand (0x17332501) — our KCAN node's channel, which the gateway
    // bridges to the FCAN bus where the BCU lives. The MIB's 0x17332500 is FCAN-local and NOT bridged,
    // so a write there from KCAN never reaches the BCU (confirmed on-car).
    bool hs_cmd = false;
    for (auto& f : ext_frames(kcan(v), BAP_CMD_ID)) if (f.len >= 2 && f.data[0] == 0x19 && f.data[1] == 0x42) hs_cmd = true;
    CHECK(hs_cmd, "timer handshake goes on 0x17332501 (our bus's gatewayed channel)");
    CHECK(ext_frames(kcan(v), BAP_TIMER_ID).empty(), "NO timer traffic on the FCAN-local 0x17332500");

    kcan(v)->tx_log.clear();

    // The write is gated on reading the current enable mask. Inject it (mask 0 = nothing enabled).
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x00, 0x00});

    uint8_t func = 0;
    auto rec = timer_record_body(kcan(v), func);
    CHECK(rec.size() == 8, "a full 8-byte timer record was written");
    CHECK(func == bap::egolf::FUNC_TIMER_2, "slot 2 -> func 0x15 (header '29 55'), slot in the func");
    if (rec.size() == 8) {
        CHECK(rec[0] == 0xff && rec[1] == 0xff && rec[2] == 0xff, "recurring: date bytes 0xFF");
        CHECK(rec[3] == 0x07 && rec[4] == 0x00, "07:00 -> hour 0x07, minute 0x00");
        CHECK(rec[5] == 0x3e, "weekdays = Mon-Fri (0x3e)");
        CHECK(rec[6] == 0x01, "refId = profile 1");
        CHECK(rec[7] == 0x00, "trailing pad 0x00");
    }
    CHECK(timer_mask_written(kcan(v)) == -1, "no enable mask yet: the record is not confirmed");
    TimerGets g = timer_gets(kcan(v));
    CHECK(g.segSlots == 0 && g.bareState == 0, "no GET next to the record");

    // The BCU reports the stored record -> now the mask.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    CHECK(timer_mask_written(kcan(v)) == 0x02, "record confirmed -> enable mask RMW: 0x00 | slot-2 bit = 0x02");
    CHECK(timer_record_body(kcan(v), func).empty(), "the record is not written again");
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "not done before the mask echo");

    // BCU echoes the new mask -> confirmed.
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x02, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY,
          "SetTimer confirmed once the mask echo reflects the write");
    delete v;
}

void test_timer_enable_disable_rmw() {
    printf("\ntest_timer_enable_disable_rmw\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};

    // Enable slot 3 with slot 1 already on: mask 0x01 -> 0x05, NO record write.
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().EnableTimer(3, true), "EnableTimer(3, on) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    uint8_t f = 0;
    CHECK(timer_record_body(kcan(v), f).empty(), "enable: NO timer record write (mask-only RMW)");
    CHECK(timer_mask_written(kcan(v)) == 0x05, "enable RMW: 0x01 | slot-3 bit = 0x05");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x05, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "enable confirmed");
    delete v;

    // Disable slot 2 with slots 1+2+3 on: mask 0x07 -> 0x05.
    v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().EnableTimer(2, false), "EnableTimer(2, off) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x07, 0x00});
    CHECK(timer_mask_written(kcan(v)) == 0x05, "disable RMW: 0x07 & ~slot-2 bit = 0x05");
    delete v;
}

// The persistent cache: an ambient TimerState broadcast BEFORE any command lets a later SET write
// immediately at the handshake ack, with no in-command mask-broadcast wait (the ~13 s -> ~instant win).
void test_timer_set_uses_cache() {
    printf("\ntest_timer_set_uses_cache\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Ambient broadcast (no command in flight) populates the cache: mask 0x01 (slot 1 enabled).
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});  // first BCU frame (opens the asm)
    v->IncomingFrameCan3(&sts);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    CHECK(v->test_batctrl().TimerMaskSeen(), "ambient broadcast populated the persistent mask cache");

    // SET slot 2 -> the write must fire from the cache at the handshake ack (no mask injected here).
    bap::egolf::Timer t;
    t.hour = 7; t.minute = 0; t.weekdays = 0x3e; t.refId = 1;
    CHECK(v->test_batctrl().SetTimer(2, t), "SetTimer accepted");
    advance_to_profile_phase(v);  // wake -> handshake -> ack; write should fire HERE from the cache

    uint8_t func = 0;
    auto rec = timer_record_body(kcan(v), func);
    CHECK(rec.size() == 8 && func == bap::egolf::FUNC_TIMER_2,
          "record written immediately from cache at the handshake ack (no broadcast wait)");
    CHECK(timer_mask_written(kcan(v)) == -1, "no mask before the record is confirmed");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    CHECK(timer_mask_written(kcan(v)) == 0x03, "mask RMW from cache: 0x01 | slot-2 bit = 0x03");

    // BCU echoes the new mask -> confirmed.
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x03, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "SetTimer confirmed");
    delete v;
}

// TimerState answers a bare GET and ignores the segmented one; the slots the other way round. The bare
// GET goes out only while the mask is not cached: its 49 53 answer looks like the echo of a mask write.
void test_timer_state_plain_get() {
    printf("\ntest_timer_state_plain_get\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();

    // Mask not cached: the handshake ack GETs TimerState bare and the slots segmented.
    CHECK(v->test_batctrl().ListTimers(), "ListTimers() accepted");
    advance_to_profile_phase(v);
    TimerGets g = timer_gets(kcan(v));
    CHECK(g.bareState == 1, "mask not cached: one bare GET 19 53 for TimerState");
    CHECK(g.segState == 0, "no segmented GET for TimerState (the BCU ignores it)");
    CHECK(g.segSlots == 3, "segmented GETs for timer slots 1-3 kept");

    // No answer yet: the 2 s retry asks again.
    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    g = timer_gets(kcan(v));
    CHECK(g.bareState == 1 && g.segSlots == 3, "retry re-sends 19 53 and the slot GETs");

    // The 49 53 answer fills the cache; later retries no longer ask for the mask.
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x03, 0x00});
    CHECK(v->test_batctrl().TimerMaskSeen(), "the 49 53 answer fills the mask cache");
    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    g = timer_gets(kcan(v));
    CHECK(g.bareState == 0 && g.segSlots == 3, "mask cached: retry GETs the slots only");
    delete v;

    // Mask cached, re-setting an enabled slot (target mask = current mask): the write fires from the
    // cache and no 19 53 goes out, so only the write's own echo can confirm it.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    bap::egolf::Timer t;
    t.hour = 7; t.minute = 30; t.weekdays = 0x3e; t.refId = 1;
    CHECK(v->test_batctrl().SetTimer(1, t), "SetTimer(1) accepted");
    advance_to_profile_phase(v);
    g = timer_gets(kcan(v));
    CHECK(g.bareState == 0, "mask cached: no 19 53 during a timer write");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_1, timer_rec(7, 30, 0x3e, 1));
    CHECK(timer_mask_written(kcan(v)) == 0x01, "mask write from the cache (unchanged 0x01)");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "confirmed on the write's echo");
    delete v;
}

// ---------------------------------------------------------------------------

// SetTimer(2, 07:00 Mon-Fri, `profile`) up to the wait for the car's enable mask.
static void timer_set_start(OvmsVehicleVWeGolf* v, uint8_t profile) {
    bap::egolf::Timer t;
    t.hour = 7; t.minute = 0; t.weekdays = 0x3e; t.refId = profile;
    CHECK(v->test_batctrl().SetTimer(2, t), "SetTimer accepted");
    advance_to_profile_phase(v);
}

static OvmsVehicleVWeGolf* timer_set_new(uint8_t profile) {
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    timer_set_start(v, profile);
    return v;
}

// ... up to the record write, with the car's enable mask `mask`.
static OvmsVehicleVWeGolf* timer_set_at_record(uint8_t profile, uint8_t mask = 0x01) {
    auto* v = timer_set_new(profile);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {mask, 0x00});
    uint8_t func = 0;
    CHECK(!timer_record_body(kcan(v), func).empty() && timer_mask_written(kcan(v)) == -1, "record sent, no mask");
    kcan(v)->tx_log.clear();
    return v;
}

static std::string timer_failure(OvmsVehicleVWeGolf* v) {
    char s[192] = "";
    return v->test_batctrl().TimerSetFailureText(s, sizeof(s)) ? s : "";
}

// The car refuses the record of timer 2 (79 55 41).
static void inject_record_error(OvmsVehicleVWeGolf* v) {
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, {0x41}, bap::OP_ERROR);
}

static bool list_failed(OvmsVehicleVWeGolf* v) {
    return v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_FAILED;
}

// A record or its echo is lost: only the record is repeated (plus a GET of that slot), and the mask waits for
// the written values. A lost mask echo repeats only the mask.
void test_timer_set_retries() {
    printf("\ntest_timer_set_retries\n");
    auto* v = timer_set_at_record(1);
    uint8_t func = 0;

    // Reports that are not the new record: the old one of this slot, the new values in another slot, too short.
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(9, 0, 0xc0, 1));
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 1, 0x3e, 1));
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3c, 1));
    inject_bap_status(v, bap::egolf::FUNC_TIMER_1, timer_rec(7, 0, 0x3e, 1));
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, {0xff, 0xff, 0xff, 7, 0, 0x3e, 1});
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x03, 0x00});
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "other reports: nothing sent");

    for (int i = 0; i < 2; i++) {
        kcan(v)->tx_log.clear();
        tick_secs(v, 2);
        auto rec = timer_record_body(kcan(v), func);
        TimerGets g = timer_gets(kcan(v));
        CHECK(rec == timer_rec(7, 0, 0x3e, 1) && func == bap::egolf::FUNC_TIMER_2, "no echo for 2 s: record again");
        CHECK(g.segSlots == 1 && g.lastSlot == 2 && g.bareState == 0, "... plus one GET, for slot 2");
        CHECK(timer_mask_written(kcan(v)) == -1, "... and no mask");
    }

    // The periodic broadcast carries the written values: just as good as the echo.
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1), bap::OP_HEARTBEAT);
    CHECK(timer_mask_written(kcan(v)) == 0x03, "heartbeat with the new values -> mask");

    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    CHECK(timer_mask_written(kcan(v)) == 0x03 && timer_record_body(kcan(v), func).empty() &&
          timer_gets(kcan(v)).segSlots == 0, "mask echo lost: only the mask again");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x03, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "confirmed on the mask echo");
    delete v;
}

// The record can't be sent at first: no mask either, and the retry sends it.
void test_timer_set_tx_fail() {
    printf("\ntest_timer_set_tx_fail\n");
    auto* v = timer_set_new(1);
    kcan(v)->fail_tx = true;
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    kcan(v)->fail_tx = false;
    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    uint8_t func = 0;
    CHECK(timer_record_body(kcan(v), func).size() == 8, "TX failed: the record is sent on the retry");
    CHECK(timer_mask_written(kcan(v)) == -1, "... and no mask");
    delete v;
}

// The record never confirmed / refused / stored but the mask not confirmed: FAILED, and the text says what
// the car's timer is. The mask is never written without a confirmed record.
void test_timer_set_failures() {
    printf("\ntest_timer_set_failures\n");
    auto* v = timer_set_at_record(1);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v), "record never confirmed: FAILED");
    CHECK(timer_mask_written(kcan(v)) == -1, "... and the mask was never written");
    CHECK(timer_failure(v) == "The car did not confirm the new settings of timer 2. It may still have the old ones.",
          "... text: not confirmed");
    CHECK(MyNotify.last_value.empty(), "no user notification from a console command");
    delete v;

    v = timer_set_at_record(1);
    inject_record_error(v);
    CHECK(list_failed(v), "record refused (0x41): FAILED without a tick");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    tick_secs(v, 4);
    CHECK(list_failed(v), "... and still after it");
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "... nothing sent after the refusal, also no mask");
    CHECK(timer_failure(v) == "Timer 2 keeps its old settings.", "... text: old settings");
    bap::egolf::Timer t;
    t.weekdays = 0x3e; t.refId = 1;
    CHECK(v->test_batctrl().SetTimer(2, t), "the next SetTimer is accepted");
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v) && timer_failure(v).empty(), "... and does not keep the text of the refused one");
    delete v;

    // After a retry the first record may be stored (answer lost), the error is for the second one or the GET.
    for (bool tx_fails : {false, true}) {
        v = timer_set_at_record(1);
        kcan(v)->fail_tx = tx_fails;
        tick_secs(v, 2);
        kcan(v)->fail_tx = false;
        inject_record_error(v);
        char why[96] = "";
        CHECK(list_failed(v) && v->test_batctrl().RejectionText(why, sizeof(why)), "error after a retry: FAILED");
        CHECK(timer_failure(v) ==
              "The car did not confirm the new settings of timer 2. It may still have the old ones.",
              "... text: not known which settings the timer has");
        delete v;
    }
    // ... and the next command starts afresh.
    v = timer_set_at_record(1);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    timer_set_start(v, 1);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    inject_record_error(v);
    CHECK(timer_failure(v) == "Timer 2 keeps its old settings.", "... refused at its first record: old settings");
    delete v;

    v = timer_set_at_record(1);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {0x41}, bap::OP_ERROR);
    tick_secs(v, 4);
    CHECK(list_failed(v) && timer_failure(v).find("did not confirm") != std::string::npos,
          "an error for another function says nothing about the record");
    delete v;

    v = timer_set_at_record(1);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v), "mask never confirmed: FAILED");
    CHECK(timer_failure(v) == "Timer 2 has the new settings, but the car did not confirm that it is on.",
          "... text: stored, not confirmed on");
    delete v;

    // Not sent at all, or another command: no timer text.
    v = new OvmsVehicleVWeGolf();
    v->test_batctrl().SetTimer(2, t);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v) && timer_failure(v).empty(), "car never answered: the general text only");
    v->test_batctrl().EnableTimer(2, true);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v) && timer_failure(v).empty(), "failed enable: no text about a record");
    delete v;
}

// The BCU stores a profile that does not exist as profile 1, without an error. The old record can look the
// same when only the profile is changed, so it takes answers to two re-sent records.
void test_timer_set_other_profile() {
    printf("\ntest_timer_set_other_profile\n");
    g_tick_count = 1000;  // mock: 1 tick = 1 ms
    auto* v = timer_set_at_record(3);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING &&
          ext_frames(kcan(v), BAP_CMD_ID).empty(), "profile 1 instead of 3 before the retry: wait");

    // A report that began before the retry, completed after it.
    auto old1 = make_kcan_frame(v, BAP_STS_ID, {0x80, 0x08, 0x49, 0x55, 0xff, 0xff, 0xff, 0x07});
    auto old2 = make_kcan_frame(v, BAP_STS_ID, {0xc0, 0x00, 0x3e, 0x01, 0x00});
    v->IncomingFrameCan3(&old1);
    g_tick_count = 1050;
    tick_secs(v, 2);
    v->IncomingFrameCan3(&old2);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "report from before the retry: wait");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1), bap::OP_HEARTBEAT);
    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    uint8_t func = 0;
    CHECK(!timer_record_body(kcan(v), func).empty(), "a heartbeat does not decide either");

    // First answer to a re-sent record; a second report without another re-send counts as the same answer.
    g_tick_count = 1100;
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    // A re-send that fails in OVMS does not count either, only its GET could be answered.
    kcan(v)->fail_tx = true;
    tick_secs(v, 2);
    kcan(v)->fail_tx = false;
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    kcan(v)->tx_log.clear();
    tick_secs(v, 2);
    CHECK(!timer_record_body(kcan(v), func).empty() &&
          v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "one answer: another try");

    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    CHECK(list_failed(v), "second re-sent record answered with profile 1: FAILED at once");
    tick_secs(v, 1);
    CHECK(ext_frames(kcan(v), BAP_CMD_ID).empty(), "... no mask, no further record");
    CHECK(timer_failure(v) == "The car reports profile 1 for timer 2 instead of profile 3. "
                              "OVMS did not switch the timer on.", "... text: other profile");
    tick_secs(v, 2);
    timer_set_start(v, 3);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x01, 0x00});
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    tick_secs(v, 2);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    tick_secs(v, 1);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "... and counts its own answers");
    delete v;

    // The timer was on: it now runs with the new time and the car's profile, so the text must not sound like off.
    v = timer_set_at_record(3, 0x02);
    for (int i = 0; i < 2; i++) {
        tick_secs(v, 2);
        inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    }
    tick_secs(v, 1);
    CHECK(list_failed(v) && timer_failure(v) ==
          "The car reports profile 1 for timer 2 instead of profile 3. The timer is still on with this profile. "
          "To switch it off: xvg charge timer disable 2", "timer already on: the text says it is still on");
    delete v;

    // Only the profile changes, and the first record is lost: the old record first, then the new one.
    v = timer_set_at_record(3);
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 1));
    tick_secs(v, 2);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_2, timer_rec(7, 0, 0x3e, 3));
    CHECK(timer_mask_written(kcan(v)) == 0x03, "profile 3 reported after the retry -> mask");
    delete v;
    g_tick_count = 0;
}

// A failed write may have arrived with only its answer lost: the cached slot and mask are not used any more.
void test_timer_cache_after_failure() {
    printf("\ntest_timer_cache_after_failure\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    auto car = [&](uint8_t mask, const std::vector<uint8_t>& t2) {
        inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {mask, 0x00});
        inject_bap_status(v, bap::egolf::FUNC_TIMER_1, timer_rec(8, 30, 0x02, 1));
        inject_bap_status(v, bap::egolf::FUNC_TIMER_2, t2);
        inject_bap_status(v, bap::egolf::FUNC_TIMER_3, timer_rec(15, 0, 0x3e, 2));
    };
    auto sts = make_kcan_frame(v, BAP_STS_ID, {0x49, 0x58, 0x00});
    v->IncomingFrameCan3(&sts);
    car(0x02, timer_rec(9, 0, 0xc0, 1));

    // set timer 2 to 09:15: no answer at all. The list then waits for the car instead of showing 09:00.
    bap::egolf::Timer t;
    t.hour = 9; t.minute = 15; t.weekdays = 0xc0; t.refId = 1;
    CHECK(v->test_batctrl().SetTimer(2, t), "SetTimer accepted");
    advance_to_profile_phase(v);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v), "set without an answer: FAILED");
    kcan(v)->tx_log.clear();
    CHECK(v->test_batctrl().ListTimers(), "ListTimers accepted");
    advance_to_profile_phase(v);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "list after it: not from the cache");
    TimerGets g = timer_gets(kcan(v));
    CHECK(g.bareState == 1 && g.segSlots == 3, "... the car is asked for the mask and the slots");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x02, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_PENDING, "... the mask alone is not enough");
    car(0x02, timer_rec(9, 15, 0xc0, 1));
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "... and its answers complete the list");
    bap::egolf::Timer got[3];
    uint8_t mask = 0;
    v->test_batctrl().GetTimers(got, 3, mask, nullptr);
    CHECK(got[1].hour == 9 && got[1].minute == 15 && mask == 0x02, "... with the car's 09:15");
    tick_secs(v, 3);

    // enable 1 arrives, its echo is lost. enable 3 must not write the old mask and switch timer 1 off again.
    CHECK(v->test_batctrl().EnableTimer(1, true), "EnableTimer(1) accepted");
    advance_to_profile_phase(v);
    tick_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(list_failed(v), "enable without an echo: FAILED");
    kcan(v)->tx_log.clear();
    CHECK(v->test_batctrl().EnableTimer(3, true), "EnableTimer(3) accepted");
    advance_to_profile_phase(v);
    g = timer_gets(kcan(v));
    CHECK(timer_mask_written(kcan(v)) == -1 && g.bareState == 1 && g.segSlots == 0,
          "the mask is read first, and only the mask");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x03, 0x00});
    CHECK(timer_mask_written(kcan(v)) == 0x07, "timer 1 stays on: 0x03 | slot-3 bit = 0x07");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x07, 0x00});
    tick_secs(v, 3);

    // After a write that succeeded the cache stays in use.
    CHECK(v->test_batctrl().ListTimers(), "ListTimers accepted");
    advance_to_profile_phase(v);
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY, "after a success: list from the cache");
    delete v;
}

void test_timer_same_schedule() {
    printf("\ntest_timer_same_schedule\n");
    bap::egolf::Timer a, b;
    a.hour = b.hour = 7; a.weekdays = b.weekdays = 0x3e;
    b.year = 0x1a; b.month = 12; b.day = 9; b.refId = 3;
    CHECK(bap::egolf::sameSchedule(a, b), "recurring: date and profile don't count");
    a.weekdays = b.weekdays = bap::egolf::WD_ONESHOT;
    CHECK(!bap::egolf::sameSchedule(a, b), "one-shot: another date");
    a.year = 0x1a; a.month = 12; a.day = 9;
    CHECK(bap::egolf::sameSchedule(a, b), "one-shot: same date");
}

// `xvg charge timer set` as typed: argument checks (nothing is sent) and the result text.
static std::string timer_set_cli(OvmsVehicleVWeGolf* v, std::vector<const char*> args) {
    OvmsWriter w;
    v->test_set_timer_cmd(&w, (int)args.size(), args.data());
    return w.out;
}

void test_timer_set_command() {
    printf("\ntest_timer_set_command\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    kcan(v)->tx_log.clear();
    for (const char* p : {"0", "4", "-1", "home", ""})
        CHECK(timer_set_cli(v, {"2", "09:00", "weekends", p}).find("Profile must be 1-3") == 0, "profile refused");
    CHECK(timer_set_cli(v, {"2", "09:00", "weekends", "profile", "0"}).find("Profile must be 1-3") == 0,
          "'profile 0' refused");
    for (const char* d : {"mon,tuu,fri", "mon-thu", "mon,", ",mon", "mo", "", "once", "mondays", "monfri"})
        CHECK(timer_set_cli(v, {"2", "09:00", d, "1"}).find("Days must be") == 0, d);
    CHECK(kcan(v)->tx_log.empty(), "nothing sent to the car");
    delete v;

    // Type `timer set 2 09:15 <days> 3`; the car answers while the command waits: only the first `steps` of
    // its answers and no tick if `steps` is given (a command run over MQTT can block the tick). `report` is
    // the answer to the record, empty = refused.
    auto run = [&](const char* days, const std::vector<uint8_t>& report, int steps = 1000) {
        auto* c = new OvmsVehicleVWeGolf();
        int step = 0;
        g_delay_hook = [&](TickType_t) {
            if (step > steps) return;
            switch (step++) {
                case 1: advance_to_profile_phase(c); break;
                case 2: inject_bap_status(c, bap::egolf::FUNC_TIMER_STATE, {0x00, 0x00}); break;
                case 3:
                    if (report.empty()) inject_record_error(c);
                    else                inject_bap_status(c, bap::egolf::FUNC_TIMER_2, report);
                    break;
                case 4: inject_bap_status(c, bap::egolf::FUNC_TIMER_STATE, {0x02, 0x00}); break;
            }
            if (step > 5) tick_secs(c, 1);
        };
        std::string out = timer_set_cli(c, {"2", "09:15", days, "3"});
        g_delay_hook = nullptr;
        delete c;
        return out;
    };
    struct { const char* days; uint8_t mask; const char* shown; } ok[] = {
        {"mon,tue,fri", 0x26, "Mon,Tue,Fri"}, {"Monday,Tues,SUN", 0x86, "Mon,Tue,Sun"},
        {"mon-fri", 0x3e, "Mon-Fri"}, {"weekends", 0xc0, "Sat,Sun"}, {"daily", 0xfe, "daily"},
        {"monday,tuesday,wednesday,thursday,friday,saturday,sunday,monday,sunday", 0xfe, "daily"},
    };
    for (auto& o : ok)
        CHECK(run(o.days, timer_rec(9, 15, o.mask, 3)) ==
              std::string("Writing timer 2: 09:15 ") + o.shown + ", profile 3 (waking vehicle)...\n"
              "Timer 2 set and enabled.\n", o.days);

    const std::string writing = "Writing timer 2: 09:15 daily, profile 3 (waking vehicle)...\n";
    const std::string timeout = writing + "Timed out waiting for the vehicle.\n";
    const std::string see     = "See 'xvg charge timer list'.\n";
    const std::string refused = writing + "The command was rejected by the battery control unit: unknown error "
                                "(error 0x41).\nTimer 2 keeps its old settings.\n" + see;
    const auto stored = timer_rec(9, 15, 0xfe, 3);
    CHECK(run("daily", {}) == refused, "refused: the reason and what the timer now is");
    CHECK(run("daily", {}, 3) == refused, "no tick, refused: the same");
    CHECK(run("daily", stored, 4) == writing + "Timer 2 set and enabled.\n", "no tick, all answered: success");
    CHECK(run("daily", stored, 3) == timeout + "Timer 2 has the new settings, but the car did not confirm that "
                                     "it is on.\n" + see, "no tick, mask echo lost: timed out + what is known");
    CHECK(run("daily", stored, 2) == timeout + "The car did not confirm the new settings of timer 2. It may still "
                                     "have the old ones.\n" + see, "no tick, record not answered: the same");
    CHECK(run("daily", stored, 0) == timeout, "no tick, car never answered: timed out only");
}

// TimerState writes carry only the timer 1-3 bits: the e-Golf has three departure timers.
void test_timer_mask_write_3_timers() {
    printf("\ntest_timer_mask_write_3_timers\n");
    uint8_t body[2];
    CHECK(bap::egolf::encodeTimerState(body, sizeof(body), 0x0F) == 2 && body[0] == 0x07 && body[1] == 0x00,
          "enable mask 0x0F is written as 0x07");

    // A bit 3 in the car's mask is not written, and the echo is compared on the written bits only.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->test_batctrl().EnableTimer(2, true), "EnableTimer(2, on) accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x09, 0x00});
    CHECK(timer_mask_written(kcan(v)) == 0x03, "0x09 | slot-2 bit, written as 0x03");
    inject_bap_status(v, bap::egolf::FUNC_TIMER_STATE, {0x0B, 0x00});
    CHECK(v->test_batctrl().ListStatus() == VWeGolfBatteryControl::LIST_READY,
          "echo 0x0B (bit 3 still reported) confirms the write");
    delete v;
}

// Number of PlugState GETs "19 50" sent.
static int plug_gets(canbus* bus) {
    int n = 0;
    for (auto& f : ext_frames(bus, BAP_CMD_ID))
        if (f.len == 2 && f.data[0] == 0x19 && f.data[1] == 0x50) n++;
    return n;
}

// Fresh vehicle with a charge start waiting for the plug state (profile 0 read with op 0x06).
static OvmsVehicleVWeGolf* charge_to_plug_check() {
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    CHECK(v->CommandStartCharge() == Success, "charge start accepted");
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(plug_gets(kcan(v)) == 1, "the plug state is requested once profile 0 is read");
    return v;
}

static bool nothing_sent(OvmsVehicleVWeGolf* v) {
    return arm_write_body(kcan(v)).empty() && !sent_trigger(kcan(v));
}

// The BCU works on the start for n seconds (Processing 39 58).
static void processing_secs(OvmsVehicleVWeGolf* v, int n) {
    for (int i = 0; i < n; i++) {
        inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {}, bap::OP_HEARTBEAT);
        clock_secs(v, 1);
    }
}

// A charge start needs the cable plugged in and locked: otherwise profile 0 is not written, no
// start goes out, and one alert says what is missing.
void test_charge_start_plug_check() {
    printf("\ntest_charge_start_plug_check\n");
    struct Case { uint8_t lock, supply_plug; int secs; const char* alert; };
    const Case cases[] = {
        {0x0f, 0x00, 2, "Charge command failed: the charge cable is not plugged in"},
        {0x0f, 0x11, 6, "Charge command failed: the charge cable is not locked"},
        {0x0f, 0x01, 6, "Charge command failed: the charge cable is not locked"},
    };
    for (const Case& c : cases) {
        auto* v = charge_to_plug_check();
        inject_plug(v, c.lock, c.supply_plug);
        for (int i = 0; i < c.secs; i++) {
            clock_secs(v, 1);
            inject_plug(v, c.lock, c.supply_plug);  // the answer to the GET of this tick
        }
        clock_secs(v, 1);
        CHECK(nothing_sent(v), "nothing written, no start sent");
        CHECK(MyNotify.count == 1 && MyNotify.last_subtype == "xvg.charge" && MyNotify.last_value == c.alert, c.alert);
        CHECK(v->CommandClimateControl(true) == Success, "the next command is accepted");
        delete v;
    }

    // Seen at a wake with the cable plugged in: supply off and not locked first, both on within 1 s.
    auto* v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x01);
    inject_plug(v, 0x0f, 0x11);
    CHECK(nothing_sent(v), "plugged in but not locked yet: still waiting");
    inject_plug(v);
    CHECK(!arm_write_body(kcan(v)).empty(), "locked and supplied: the start goes on without waiting for a tick");
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 1) == 1, "one start trigger");
    inject_plug(v, 0x0f, 0x00);
    inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {0x01});
    clock_secs(v, VWEGOLF_BATCTRL_WAKE_SECS + 1);
    CHECK(MyNotify.count == 0, "a plug state after the check does not fail the command");
    delete v;
}

// How long OVMS waits for the lock.
void test_plug_check_timing() {
    printf("\ntest_plug_check_timing\n");
    // Late lock after 3 s, and one single "unplugged" answer: both still start.
    auto* v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x00);
    clock_secs(v, 1);
    CHECK(plug_gets(kcan(v)) == 2, "asked again after 1 s");
    inject_plug(v, 0x0f, 0x11);
    clock_secs(v, 2);
    inject_plug(v);
    CHECK(!arm_write_body(kcan(v)).empty(), "locked after 3 s: the start goes on");
    delete v;

    // A tick right after the first request: two "unplugged" answers within the first second are not enough.
    v = charge_to_plug_check();
    call_ticker1(v, 1);
    call_ticker1(v, 2);
    g_tick_count += 900;
    inject_plug(v, 0x0f, 0x00);
    inject_plug(v, 0x0f, 0x00);
    clock_secs(v, 1);
    CHECK(MyNotify.count == 0, "'unplugged' in the first second does not refuse the start");
    inject_plug(v);
    CHECK(!arm_write_body(kcan(v)).empty(), "plugged in and locked after that: the start goes on");
    delete v;

    // Delayed ticks arrive in a burst: they don't use up the time for the lock.
    v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x11);
    for (int i = 0; i < 8; i++) call_ticker1(v, i);
    CHECK(MyNotify.count == 0, "eight ticks at once do not refuse the start");
    inject_plug(v);
    CHECK(!arm_write_body(kcan(v)).empty(), "locked after the burst: the start goes on");
    delete v;

    // "Locked" arrives just while the last tick gives up: the start goes on, once and without an alert.
    v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x11);
    clock_secs(v, 4);
    g_swap_hook = [v]() { inject_plug(v); };
    clock_secs(v, 1);
    CHECK(!g_swap_hook, "the last tick ends the check with an atomic swap");
    g_swap_hook = nullptr;
    CHECK(!arm_write_body(kcan(v)).empty(), "locked at the last tick: the start goes on");
    inject_arm_echo(v);
    clock_secs(v, 1);
    CHECK(count_triggers(kcan(v), 1) == 1 && MyNotify.count == 0, "one start trigger, no alert");
    delete v;

    // Slow profile read (5 s) and no plug state (5 s): the car still gets its 10 s to answer the start.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    clock_secs(v, 5);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    clock_secs(v, 5);
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 1) == 1, "start trigger after 10 s");
    processing_secs(v, 11);
    CHECK(MyNotify.count == 0, "still waiting for the car's answer");
    inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {0x00});
    clock_secs(v, 3);
    CHECK(MyNotify.count == 1 && MyNotify.last_value.find("not started by the car") != std::string::npos,
          "the alert gives the car's answer");
    delete v;
}

// The answers that do not count, and the arm write after the check.
void test_plug_check_answers() {
    printf("\ntest_plug_check_answers\n");
    // The ignition is switched on while OVMS waits for the lock.
    OvmsVehicleVWeGolf* v;
    for (int by_tick = 0; by_tick < 2; by_tick++) {
        v = charge_to_plug_check();
        if (!by_tick) inject_plug(v, 0x0f, 0x11);
        clock_secs(v, 2);
        set_ignition(v, true);
        if (by_tick) clock_secs(v, 3);  // no plug state: the unchecked start is due
        else         inject_plug(v);
        clock_secs(v, 1);
        CHECK(nothing_sent(v), "ignition on during the wait: nothing written, no start sent");
        CHECK(MyNotify.count == 1 && MyNotify.last_value == "Charge command failed: the ignition is on",
              "the alert names the ignition");
        delete v;
    }

    // No usable answer (none, an error, or start-up values): sent unchecked after 5 s, as before.
    for (int kind = 0; kind < 3; kind++) {
        v = charge_to_plug_check();
        if (kind == 1) inject_bap_status(v, bap::egolf::FUNC_PLUG_STATE, {0x41}, bap::OP_ERROR);
        if (kind == 2) inject_plug(v, 0xff, 0xff);
        clock_secs(v, 4);
        CHECK(nothing_sent(v), "no plug state yet: waiting");
        clock_secs(v, 1);
        CHECK(!arm_write_body(kcan(v)).empty(), "no plug state after 5 s: the start goes out unchecked");
        CHECK(plug_gets(kcan(v)) == 5, "five plug state requests");
        CHECK(MyNotify.count == 0, "no alert");
        delete v;
    }

    // The supply does not hold the start back, whatever its state.
    for (int supply : {0x01, 0x21, 0xf1}) {
        v = charge_to_plug_check();
        inject_plug(v, 0x1f, (uint8_t)supply);
        CHECK(!arm_write_body(kcan(v)).empty(), "plugged in and locked: sent");
        delete v;
    }

    // The BCU's own reports from before the check do not count.
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    inject_plug(v, 0x0f, 0x00);
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    inject_plug(v, 0x0f, 0x00);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    clock_secs(v, 1);
    CHECK(MyNotify.count == 0, "an older 'unplugged' does not refuse the start");
    inject_plug(v);
    CHECK(!arm_write_body(kcan(v)).empty(), "the answer to the request counts");
    delete v;

    // The arm write can't be sent after the check: the backstop sends it later, without a second check.
    v = charge_to_plug_check();
    kcan(v)->fail_tx = true;
    inject_plug(v);
    kcan(v)->fail_tx = false;
    kcan(v)->tx_log.clear();
    clock_secs(v, 4);
    CHECK(!arm_write_body(kcan(v)).empty() && plug_gets(kcan(v)) == 0, "arm write repeated, plug state not");
    delete v;
}

// A charge start the car reports as failed: "no power" only if the supply is still off then.
void test_charge_start_no_power() {
    printf("\ntest_charge_start_no_power\n");
    for (int power_later = 0; power_later < 2; power_later++) {
        auto* v = charge_to_plug_check();
        inject_plug(v, 0x1f, 0x01);
        inject_arm_echo(v);
        CHECK(count_triggers(kcan(v), 1) == 1, "locked, no power: the start is sent");
        processing_secs(v, 10);
        if (power_later) inject_plug(v);
        inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {0x00});
        clock_secs(v, 3);
        CHECK(MyNotify.count == 1 &&
                  (MyNotify.last_value == "Charge command failed: no power from the charging station") == !power_later,
              power_later ? "power is on: the general reason" : "the alert names the missing power");
        delete v;
    }
    // The power arrives while the car works on the start: the start succeeds.
    auto* v = charge_to_plug_check();
    inject_plug(v, 0x1f, 0x01);
    inject_arm_echo(v);
    clock_secs(v, 1);
    inject_plug(v);
    inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {0x01});
    clock_secs(v, 3);
    CHECK(MyNotify.count == 0, "power arrives in time: no alert");
    delete v;
}

// What else can happen while OVMS waits for the lock.
void test_events_during_plug_check() {
    printf("\ntest_events_during_plug_check\n");
    // A charge starts by itself: the lock no longer matters ("unlocked" is possible during a charge).
    for (int by_tick = 0; by_tick < 2; by_tick++) {
        auto* v = charge_to_plug_check();
        inject_plug(v, 0x0f, 0x11);
        clock_secs(v, 2);
        StandardMetrics.ms_v_charge_inprogress->SetValue(true);
        if (by_tick) clock_secs(v, 3);
        else         inject_plug(v, 0x0f, 0x11);
        CHECK(!arm_write_body(kcan(v)).empty() && MyNotify.count == 0, "a charge has started: the start goes on");
        delete v;
    }

    // The cable is pulled.
    auto* v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x11);
    clock_secs(v, 2);
    inject_plug(v, 0x0f, 0x00);
    clock_secs(v, 1);
    CHECK(nothing_sent(v) && MyNotify.count == 1 &&
          MyNotify.last_value == "Charge command failed: the charge cable is not plugged in", "cable pulled: refused");
    delete v;

    // `xvg offline`.
    v = charge_to_plug_check();
    v->test_batctrl().Abort();
    inject_plug(v);
    clock_secs(v, 6);
    CHECK(nothing_sent(v) && MyNotify.count == 0, "aborted: nothing sent, no alert");
    delete v;

    // The same command again, and a stop.
    v = charge_to_plug_check();
    CHECK(v->CommandStartCharge() == Success && MyNotify.count == 0, "repeated start: accepted");
    CHECK(v->CommandStopCharge() == Fail && MyNotify.count == 1, "stop: refused, a command is in progress");
    CHECK(nothing_sent(v), "neither ends the check");

    // A second profile reply and somebody else's operation mode.
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    inject_bap_status(v, bap::egolf::FUNC_OPERATION_MODE, {0x01});
    CHECK(nothing_sent(v) && plug_gets(kcan(v)) == 1, "second profile reply, 49 58 01: still waiting");
    inject_plug(v);
    inject_arm_echo(v);
    CHECK(count_triggers(kcan(v), 1) == 1, "then one start");
    delete v;

    // The car rejects something else of the command.
    v = charge_to_plug_check();
    inject_plug(v, 0x0f, 0x11);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, {0x41}, bap::OP_ERROR);
    inject_plug(v);
    clock_secs(v, 3);
    CHECK(nothing_sent(v) && MyNotify.count == 1, "profile error: ended with one alert");
    CHECK(MyNotify.last_value.find("rejected") != std::string::npos, "it names the rejection, not the open lock");
    delete v;

    // The backstop tick runs while the profile reply is being handled (setting a metric can switch tasks).
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    v->CommandStartCharge();
    advance_to_profile_phase(v);
    clock_secs(v, VWEGOLF_BATCTRL_ARRAY_REPLY_SECS - 1);
    kcan(v)->tx_log.clear();
    g_metric_hook = [v](const std::string& name) {
        if (name != StandardMetrics.ms_v_charge_climit->name) return;
        g_metric_hook = nullptr;
        call_ticker1(v, 1);
    };
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x06));
    CHECK(!g_metric_hook, "the tick ran");
    g_metric_hook = nullptr;
    CHECK(nothing_sent(v) && plug_gets(kcan(v)) == 1, "nothing written before the check");
    delete v;
}

// No plug check: a stop, a charge that already runs (the lock can read "unlocked" then), a current change,
// and climate / window heating, which OVMS starts with "climatise on battery power".
void test_start_check_not_needed() {
    printf("\ntest_start_check_not_needed\n");
    struct Case { const char* what; bool charging; std::function<bool(OvmsVehicleVWeGolf*)> start; };
    const Case cases[] = {
        {"charge stop", false, [](OvmsVehicleVWeGolf* v) { return v->CommandStopCharge() == Success; }},
        {"charge start while charging", true, [](OvmsVehicleVWeGolf* v) { return v->CommandStartCharge() == Success; }},
        {"charge current", false, [](OvmsVehicleVWeGolf* v) { return v->CommandSetChargeCurrent(10) == Success; }},
        {"charge current while charging", true, [](OvmsVehicleVWeGolf* v) { return v->CommandSetChargeCurrent(10) == Success; }},
        {"climate start", false, [](OvmsVehicleVWeGolf* v) { return v->CommandClimateControl(true) == Success; }},
        {"window heating start", false, [](OvmsVehicleVWeGolf* v) { return v->test_batctrl().WindowHeat(true, kBothWindows); }},
    };
    for (const Case& c : cases) {
        g_metrics = MetricStore{};
        MyNotify = OvmsNotify{};
        auto* v = new OvmsVehicleVWeGolf();
        StandardMetrics.ms_v_charge_inprogress->SetValue(c.charging);
        inject_plug(v, 0x0f, 0x00);
        CHECK(c.start(v), c.what);
        advance_to_profile_phase(v);
        kcan(v)->tx_log.clear();
        inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x10));
        CHECK(!arm_write_body(kcan(v)).empty(), "profile 0 written at once");
        CHECK(plug_gets(kcan(v)) == 0, "no plug state request");
        delete v;
    }
}

// The three starts are refused with the ignition on, before the wake. Stops and a current change are not.
void test_start_refused_ignition_on() {
    printf("\ntest_start_refused_ignition_on\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    set_ignition(v, true);
    kcan(v)->tx_log.clear();
    CHECK(v->CommandClimateControl(true) == Fail && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value == "Climate refused: the ignition is on", "climate start refused");
    CHECK(!v->test_batctrl().WindowHeat(true, kBothWindows) && MyNotify.last_subtype == "xvg.climate" &&
          MyNotify.last_value == "WindowHeat refused: the ignition is on", "window heating start refused");
    CHECK(v->CommandStartCharge() == Fail && MyNotify.last_subtype == "xvg.charge" &&
          MyNotify.last_value == "Charge refused: the ignition is on", "charge start refused");
    CHECK(kcan(v)->tx_log.empty(), "nothing sent, not even the wake");
    CHECK(MyNotify.count == 3, "one alert each");
    CHECK(v->CommandClimateControl(false) == Success, "climate stop accepted");
    v->test_batctrl().Abort();
    CHECK(v->CommandSetChargeCurrent(10) == Success, "charge current accepted");
    v->test_batctrl().Abort();
    set_ignition(v, false);
    CHECK(v->CommandClimateControl(true) == Success, "accepted once the ignition is off");

    // Switched on while the command waits for the profile.
    advance_to_profile_phase(v);
    kcan(v)->tx_log.clear();
    set_ignition(v, true);
    inject_bap_status(v, bap::egolf::FUNC_PROFILES_ARRAY, make_profile0_array(0x01));
    tick_secs(v, 1);
    CHECK(nothing_sent(v), "ignition on before the write: nothing written, no start sent");
    CHECK(MyNotify.count == 4 && MyNotify.last_value == "Climate command failed: the ignition is on",
          "the alert names the ignition");
    delete v;
}

// A climate schedule keeps trying while the ignition is on (m_climate_retry), with one alert only.
void test_scheduled_climate_ignition_on() {
    printf("\ntest_scheduled_climate_ignition_on\n");
    g_metrics = MetricStore{};
    MyNotify = OvmsNotify{};
    auto* v = new OvmsVehicleVWeGolf();
    set_ignition(v, true);
    kcan(v)->tx_log.clear();
    MyEvents.in_events_task = true;  // where the schedule runs
    CHECK(v->CommandClimateControl(true) == Fail && v->m_climate_retry, "refused, but the schedule may retry");
    CHECK(MyNotify.count == 1, "one alert for the first start");
    v->m_climate_restart = true;  // what the framework's schedule does then
    v->m_climate_restart_ticker = 20;
    for (int i = 0; i < 3; i++) CHECK(v->CommandClimateControl(true) == Fail, "repeat refused");
    CHECK(MyNotify.count == 1, "the repeats raise no alert");
    MyEvents.in_events_task = false;
    CHECK(v->CommandClimateControl(true) == Fail && MyNotify.count == 2 &&
              MyNotify.last_value == "Climate refused: the ignition is on",
          "a user's command during the schedule raises the alert");
    CHECK(kcan(v)->tx_log.empty(), "nothing sent");
    CHECK(v->m_climate_restart && v->m_climate_restart_ticker == 20, "the schedule stays active");
    set_ignition(v, false);
    CHECK(v->CommandClimateControl(true) == Success, "ignition off: the next repeat starts climate");
    delete v;

    // In READY the framework cancels the schedule, so no retry is announced.
    MyNotify = OvmsNotify{};
    v = new OvmsVehicleVWeGolf();
    set_ignition(v, true);
    StandardMetrics.ms_v_env_on->SetValue(true);
    v->m_climate_retry = false;
    CHECK(v->CommandClimateControl(true) == Fail && !v->m_climate_retry, "READY: refused, no retry");
    CHECK(MyNotify.count == 1, "one alert");
    delete v;
}

void test_bat_ctrl_all() {
    test_climate_command_kicks_nm_wake();
    test_climate_ticks_wait_for_bcu();
    test_climate_start_sequence();
    test_climate_stop_sequence();
    test_climate_ignores_foreign_asg_array();
    test_climate_arm_sets_op_preserves_fields();
    test_climate_no_trigger_without_profile();
    test_climate_multiple_commands_stale_partials();
    test_bap_reassembler_timeout();
    test_climate_confirm_sets_hvac();
    test_climate_hvac_from_5ea();
    test_climate_hvac_clears_on_sleep();
    test_climate_tx_fail_notifies();
    test_climate_error_notifies();
    test_climate_abort_releases_wake();
    // charge control (shared BCU path)
    test_charge_start_sequence();
    test_charge_start_plug_check();
    test_plug_check_timing();
    test_plug_check_answers();
    test_charge_start_no_power();
    test_events_during_plug_check();
    test_start_check_not_needed();
    test_start_refused_ignition_on();
    test_scheduled_climate_ignition_on();
    test_charge_stop_sequence();
    test_charge_stop_blocked_when_climate_on();
    test_empty_profile_array_no_crash();
    test_set_charge_current();
    test_set_charge_current_auto_apply();
    test_set_charge_current_clamps();
    test_arm_hard_caps_max_current();
    test_arm_skips_write_when_op_matches();
    test_error_aborts_no_retry_no_confirm();
    test_error_code_named();
    test_profile_read_populates_metrics();
    // read-only profile list (xvg charge profile list)
    test_list_profiles_readonly();
    test_list_profiles_refused_when_busy();
    // profile field write (xvg charge profile set)
    test_set_profile_location_soc_current();
    test_set_profile_global_minsoc_temp();
    test_set_profile_flags_preserve_other_bits();
    // passive BCU status decode (PlugState / ChargeState / ClimateState)
    test_status_decoders_and_names();
    test_climate_state_metrics();
    test_climate_state_owns_hvac();
    test_status_abort_notifications();
    test_charge_pilot();
    test_heater_unknown_state_no_alert();
    test_climate_abort_held();
    test_climate_power_reduction();
    test_status_from_getall_and_sleep();
    test_status_getall_older_than_status();
    // OCU-style arming: climate and window heating as separate sequences
    test_climate_arm_clears_window_bits();
    test_window_heat_sequence();
    test_window_heat_single();
    test_heat_confirm_from_climate_state();
    test_heat_partial_note_grace();
    test_heat_start_already_running();
    test_start_refused();
    test_heat_stop_when_idle();
    test_status_extra_fields();
    // FCAN (can2) charging fallback
    test_fcan_charging_fallback();
    test_fcan_reassembler_timeout();
    test_set_profile_hard_caps_current();
    test_set_profile_truncated_name_aborts();
    test_set_profile_guards();
    // departure timers (xvg charge timer ...)
    test_timer_list_readonly();
    test_timer_set_writes_record_and_mask();
    test_timer_enable_disable_rmw();
    test_timer_set_uses_cache();
    test_timer_state_plain_get();
    test_timer_mask_write_3_timers();
    test_timer_set_retries();
    test_timer_set_tx_fail();
    test_timer_set_failures();
    test_timer_set_other_profile();
    test_timer_cache_after_failure();
    test_timer_same_schedule();
    test_timer_set_command();
    // command handling: one command at a time, trigger once, reply waits, armed-profile logging
    test_busy_guard();
    test_processing_holds_retry();
    test_arm_echo_wait();
    test_profile_read_wait();
    test_ra6_and_echo_logging();
    test_profile_widths_roundtrip();
    test_result_clears_processing();
    test_write_echo_wait();
    test_climate_off_stops_scheduled_restart();
    test_armed_profile_log_own_id_only();
    test_error_while_idle_ignored();
}
