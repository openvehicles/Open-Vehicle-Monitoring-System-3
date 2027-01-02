// test_obd.cpp — OBD diagnostics on can1 (vehicle_vwegolf_obd.cpp): opt-in, can1 started only while the car
// is CHARGING and stopped (+ status cleared) afterwards, settle time after a start, the send gate (poll
// list installed only with a KCAN / FCAN frame and a gateway frame within 1 s), pauses (another tester,
// can1 errors, manual), hands off a can1 someone else runs, and the BMS mode reply.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"

#include <cstdio>
#include <string>

extern int tests_run;
extern int tests_passed;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s\n", msg); } \
} while(0)

static CAN_frame_t frame(uint32_t id, std::initializer_list<uint8_t> bytes, bool ext = false) {
    CAN_frame_t f{};
    f.MsgID = id;
    f.FIR.B.FF = ext ? CAN_frame_ext : CAN_frame_std;
    f.FIR.B.DLC = static_cast<uint8_t>(bytes.size());
    int i = 0;
    for (uint8_t b : bytes) f.data.u8[i++] = b;
    return f;
}

static const CAN_frame_t kKl15On  = frame(0x3C0, {0x00, 0x00, 0x03, 0x00});
static const CAN_frame_t kChgOn   = frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
static const CAN_frame_t kChgOff  = frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
static const CAN_frame_t kFcanSoc = frame(0x131, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);

namespace {
// One vehicle with a can1 object the test can inspect. Each sec(): optional KCAN / FCAN frame, the
// gateway frame on can1 (only while can1 runs ACTIVE, as on the car), Ticker1, then one poll round.
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    bool poll_rounds = true;  // false = the poller task is stuck / paused

    explicit Rig(bool enable = true) {
        g_metrics = MetricStore{};
        g_tick_count = 100000;
        MyConfig = OvmsConfig{};
        MyEvents = OvmsEvents{};
        MyPollers = OvmsPollers{};
        if (enable) MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        MyPcpApp.devices.clear();
        MyPcpApp.devices["can1"] = &can1;
        v = new OvmsVehicleVWeGolf();
    }
    ~Rig() {
        delete v;
        MyPcpApp.devices.clear();
    }
    OvmsVehicle* base() { return static_cast<OvmsVehicle*>(v); }
    void config_changed(const char* name = "xvg") {
        OvmsConfigParam p{name};
        v->ConfigChanged(&p);
    }

    void sec(const CAN_frame_t* kcan, bool gateway = true, int n = 1, const CAN_frame_t* fcan = nullptr) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            if (kcan) { CAN_frame_t f = *kcan; v->IncomingFrameCan3(&f); }
            if (fcan) { CAN_frame_t f = *fcan; v->IncomingFrameCan2(&f); }
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) {
                CAN_frame_t f = kGateway;
                v->IncomingFrameCan1(&f);
            }
            base()->Ticker1(1);
            if (poll_rounds && base()->m_can1) v->PollerStateTicker(base()->m_can1);
        }
    }
    void can1_rx(const CAN_frame_t& f) { CAN_frame_t c = f; v->IncomingFrameCan1(&c); }
    bool list() { return base()->m_test_poll_list != nullptr; }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
    uint8_t poll_state() { return MyPollers.poller.PollState(); }  // what the can1 poller runs

    // Plugged in until the car state is CHARGING and the requests have started.
    void to_requests() {
        sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);  // CHARGING reached, can1 started
        sec(&kChgOn, true, 4);                         // settle 2 s + 3 open rounds
    }
};
}  // namespace

static void test_obd_disabled_by_default() {
    printf("\ntest_obd_disabled_by_default\n");
    Rig r(false);
    r.sec(&kChgOn, true, 60);
    CHECK(r.v->test_car_state() == VWEGOLF_CHARGING, "car charging");
    CHECK(r.can1.start_count == 0 && r.base()->m_can1 == nullptr, "obd.enable not set: can1 never started");
    CHECK(r.base()->m_test_poll_list_sets == 0, "no poll list");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("disabled") != std::string::npos, "status: disabled");
}

static void test_obd_charge_cycle() {
    printf("\ntest_obd_charge_cycle\n");
    Rig r;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS - 1);
    CHECK(r.can1.start_count == 0, "plugged in, car not yet CHARGING: can1 stays off");
    r.sec(&kChgOn);
    CHECK(r.v->test_car_state() == VWEGOLF_CHARGING, "car CHARGING");
    CHECK(r.can1.start_count == 1 && r.can1.m_mode == CAN_MODE_ACTIVE, "can1 started ACTIVE");
    CHECK(r.v->test_obd_can1_owned() && r.v->test_obd_can1() == 1 /*SETTLING*/, "owned, settling");
    CHECK(MyPollers.get_poller_count == 1, "can1 poller created");
    CHECK(!r.list(), "no poll list while settling");

    r.sec(&kChgOn);
    CHECK(r.v->test_obd_can1() == 1 && !r.list(), "1 s after the start: still settling");
    r.sec(&kChgOn);
    CHECK(r.v->test_obd_can1() == 2 /*READY*/, "2 s + gateway frame: ready");
    CHECK(!r.list(), "... requests wait for the gate to be open 3 rounds");
    r.sec(&kChgOn, true, 2);
    CHECK(r.list(), "gate open 3 rounds: poll list installed");
    CHECK(r.poll_state() == VWEGOLF_CHARGING, "poll state CHARGING");

    const OvmsPoller::poll_pid_t* p = r.base()->m_test_poll_list;
    CHECK(p[0].txmoduleid == 0x7E5 && p[0].rxmoduleid == 0x7ED && p[0].type == 0x22 && p[0].pid == 0x7448,
          "list: BMS 22 7448 (0x7E5 -> 0x7ED)");
    CHECK(p[0].polltime[0] == 0 && p[0].polltime[1] == 0 && p[0].polltime[2] == 60 && p[0].polltime[3] == 0,
          "intervals off/awake/charging/on = 0/0/60/0");
    CHECK(p[1].pid == 0x1E32 && p[2].txmoduleid == 0, "then the energy counter and the end marker");
    for (int i = 0; i < 2; i++)
        CHECK(p[i].polltime[0] == 0 && p[i].polltime[1] == 0 && p[i].polltime[3] == 0, "only while charging");

    OvmsPoller::poll_job_t job;
    job.type = 0x22;
    job.pid = 0x7448;
    uint8_t data[] = {0x01};
    r.v->IncomingPollReply(job, data, 1);
    CHECK(g_metrics.numbers["xvg.b.bms.mode"] == 1, "reply 62 74 48 01 -> xvg.b.bms.mode 1");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("BMS mode (7448): 1 HV active") != std::string::npos, "status shows the BMS mode");

    r.sec(&kChgOff);
    CHECK(r.v->test_car_state() == VWEGOLF_AWAKE, "charge ended -> awake");
    CHECK(!r.list(), "poll list removed in the same second");
    CHECK(r.can1.stop_count == 0, "can1 not stopped yet (stop delay)");
    r.sec(&kChgOff, true, VWEGOLF_OBD_STOP_DELAY_SECS);
    CHECK(r.can1.stop_count == 1 && r.can1.m_mode == CAN_MODE_OFF, "can1 stopped after the delay");
    CHECK(r.can1.clear_count >= 1 && !r.v->test_obd_can1_owned(), "status cleared, no longer owned");
    CHECK(r.poll_state() == VWEGOLF_AWAKE, "poll state follows the car state");

    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(r.can1.start_count == 2 && MyPollers.get_poller_count == 1, "next charge: can1 restarted, same poller");
}

static void test_obd_send_gate() {
    printf("\ntest_obd_send_gate\n");
    Rig r;
    r.to_requests();
    CHECK(r.list(), "requests running");
    r.sec(&kChgOn, true, 60);  // the list install is 60 s old: a reopen may install it again at once

    r.sec(&kChgOn, false);
    CHECK(r.list(), "one missed gateway frame (1 s old): gate still open");
    r.sec(&kChgOn, false);
    CHECK(!r.list(), "no gateway frame for 2 s: poll list removed");
    r.sec(&kChgOn, true, 2);
    CHECK(!r.list(), "gateway back: closed for 2 more rounds");
    r.sec(&kChgOn);
    CHECK(r.list(), "... reopened on the 3rd round");

    r.sec(nullptr, true, 1, &kFcanSoc);
    CHECK(r.list(), "KCAN quiet, FCAN frame within 1 s: open");
    r.sec(nullptr, true, 1);
    CHECK(r.list(), "last FCAN frame 1 s old: open");
    r.sec(nullptr, true, 1);
    CHECK(!r.list(), "no KCAN / FCAN frame for 2 s: closed although the gateway runs");
    CHECK(r.v->test_car_state() == VWEGOLF_CHARGING, "... while the car state is still CHARGING (10 s bus timeout)");

    MyConfig.SetParamValue("xvg", "obd.enable", "no");
    r.config_changed();
    r.sec(&kChgOn, true, 4);
    CHECK(!r.list(), "disabled: no requests");
    CHECK(r.can1.stop_count == 1 && r.can1.m_mode == CAN_MODE_OFF, "disabled: can1 stopped");
}

static void test_obd_foreign_tester() {
    printf("\ntest_obd_foreign_tester\n");
    Rig r;
    r.to_requests();
    r.can1_rx(frame(0x7ED, {0x03, 0x62, 0x74, 0x48, 0x01}));
    r.sec(&kChgOn);
    CHECK(r.list(), "BMS reply id and gateway frame are not foreign");

    r.can1_rx(frame(0x7E0, {0x02, 0x10, 0x03}));
    r.sec(&kChgOn);
    CHECK(!r.list(), "request 0x7E0 from another tester: poll list removed");
    CHECK(r.can1.m_mode == CAN_MODE_ACTIVE, "can1 stays on to see when the tester is gone");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("another tester on can1 (last frame 0x7e0") != std::string::npos, "status names the frame");

    r.can1_rx(frame(0x17FC0076, {0x00}, true));
    r.sec(&kChgOn, true, VWEGOLF_OBD_FOREIGN_HOLD_MS / 1000 - 1);
    CHECK(!r.list(), "VW 29-bit diagnostic frame too; still paused just under 10 min after the last frame");
    r.sec(&kChgOn, true, 1 + VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    CHECK(r.list(), "10 min without foreign frames: requests resume");

    r.sec(&kChgOn, true, 60);
    r.can1_rx(frame(0x7DF, {0x02, 0x01, 0x00}));
    r.sec(&kChgOn);
    CHECK(!r.list(), "OBD broadcast 0x7DF: paused again");
    r.v->test_obd_resume_cmd();
    r.sec(&kChgOn, true, VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    CHECK(r.list(), "xvg obd resume ends the pause for another tester");
}

static void test_obd_error_pause() {
    printf("\ntest_obd_error_pause\n");
    Rig r;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(r.can1.start_count == 1, "can1 started");
    r.can1.error_state = CAN_errorstate_passive;  // start into the awake bus: receive errors
    r.sec(&kChgOn, true, 3);
    CHECK(r.v->test_obd_pause() == 0 && r.can1.m_mode == CAN_MODE_ACTIVE, "error-passive within 5 s of the start: ignored");
    r.can1.error_state = CAN_errorstate_active;
    r.sec(&kChgOn, true, 3);
    CHECK(r.list(), "requests running");

    r.can1.error_state = CAN_errorstate_passive;
    r.sec(&kChgOn);
    CHECK(r.v->test_obd_pause() == 2 /*ERROR*/ && !r.list(), "error-passive later: paused, list removed");
    r.sec(&kChgOn, true, VWEGOLF_OBD_STOP_DELAY_SECS);
    CHECK(r.can1.stop_count == 1 && r.can1.m_mode == CAN_MODE_OFF, "can1 stopped");
    r.sec(&kChgOn, true, 60);
    CHECK(r.can1.start_count == 1, "not restarted while the car keeps charging");

    r.sec(nullptr, false, VWEGOLF_BUS_TIMEOUT_SECS + 1);
    CHECK(r.v->test_car_state() == VWEGOLF_OFF && r.v->test_obd_pause() == 0, "car off: error pause ended");
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(r.can1.start_count == 2, "next charge: can1 started again");
}

static void test_obd_manual_pause() {
    printf("\ntest_obd_manual_pause\n");
    Rig r;
    r.to_requests();
    r.v->test_obd_pause_cmd();
    r.sec(&kChgOn);
    CHECK(!r.list(), "xvg obd pause: list removed at the next round");
    r.sec(&kChgOn, true, VWEGOLF_OBD_STOP_DELAY_SECS + 30);
    CHECK(r.can1.stop_count == 1 && r.can1.start_count == 1, "can1 stopped and stays off");
    r.v->test_obd_resume_cmd();
    r.sec(&kChgOn);
    CHECK(r.can1.start_count == 2, "xvg obd resume: can1 started again");
}

static void test_obd_charging() {
    printf("\ntest_obd_charging\n");
    Rig r;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 4);
    CHECK(r.v->test_car_state() == VWEGOLF_CHARGING && r.list(), "charging: requests running");
    CHECK(r.poll_state() == VWEGOLF_CHARGING, "poll state CHARGING");
}

static void test_obd_can1_in_use() {
    printf("\ntest_obd_can1_in_use\n");
    {
        Rig r;
        r.can1.m_mode = CAN_MODE_LISTEN;  // started from the shell
        r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 10);
        CHECK(r.can1.start_count == 0 && r.v->test_obd_can1_busy(), "can1 already running: not touched");
        r.sec(nullptr, false, VWEGOLF_BUS_TIMEOUT_SECS + 1);
        CHECK(r.v->test_obd_can1_busy(), "car off, can1 still running: still hands off");
        r.can1.m_mode = CAN_MODE_OFF;
        r.sec(nullptr, false);
        CHECK(!r.v->test_obd_can1_busy(), "can1 stopped by its user, car off: free again");
        r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);
        CHECK(r.can1.start_count == 1, "next charge: started by the e-Golf code");
        CHECK(r.can1.stop_count == 0, "never stopped what it did not start");
    }
    {
        Rig r;
        r.to_requests();
        r.can1.m_mode = CAN_MODE_LISTEN;  // `can can1 start listen` while it was ours
        r.sec(&kChgOn, true, 5);
        CHECK(!r.v->test_obd_can1_owned() && r.v->test_obd_can1_busy(), "changed from outside: released");
        CHECK(r.can1.stop_count == 0 && r.can1.m_mode == CAN_MODE_LISTEN && !r.list(), "not stopped, no requests");
    }
}

static void test_obd_stopped_can1_flags() {
    printf("\ntest_obd_stopped_can1_flags\n");
    Rig r;
    r.to_requests();
    r.sec(&kChgOff, true, 1 + VWEGOLF_OBD_STOP_DELAY_SECS);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "can1 stopped");
    int clears = r.can1.clear_count;
    r.can1.m_status.error_flags = 0x40c7b;  // e.g. an error interrupt after the stop
    r.sec(&kChgOff);
    CHECK(r.can1.clear_count == clears + 1 && r.can1.m_status.error_flags == 0, "flags on the stopped can1 cleared");
}

static void test_obd_shutdown() {
    printf("\ntest_obd_shutdown\n");
    canbus* can1;
    {
        Rig r;
        r.to_requests();
        can1 = &r.can1;
        delete r.v;
        r.v = nullptr;
        CHECK(can1->stop_count == 1 && can1->m_mode == CAN_MODE_OFF && can1->m_status.error_flags == 0,
              "vehicle module stopped: can1 stopped and cleared");
        r.v = new OvmsVehicleVWeGolf();  // Rig deletes it
    }
}

static void test_obd_shutdown_gate() {
    printf("\ntest_obd_shutdown_gate\n");
    Rig r;
    for (int i = 0; i < 60 && !(r.v->test_obd_can1() == 2 /*READY*/ && !r.list()); i++) r.sec(&kChgOn);
    CHECK(r.v->test_obd_can1() == 2 && !r.list(), "can1 ready, poll list not installed yet");
    const int sets = r.base()->m_test_poll_list_sets;
    r.base()->ShuttingDown();  // vehicle module unload starts
    r.sec(&kChgOn, true, VWEGOLF_OBD_GATE_REOPEN_ROUNDS + 5);
    CHECK(!r.list() && r.base()->m_test_poll_list_sets == sets,
          "after ShuttingDown: a PollerStateTicker call installs no poll list");
    r.v->test_obd_set_ticker_busy(true);
    CHECK(!r.v->IsShutdown(), "PollerStateTicker call in progress: not shut down yet (no delete)");
    r.v->test_obd_set_ticker_busy(false);
    CHECK(r.v->IsShutdown(), "no call in progress: shut down");
}

static void test_obd_other_frames() {
    printf("\ntest_obd_other_frames\n");
    Rig r;
    r.to_requests();
    for (int i = 0; i < 5; i++) {
        r.can1_rx(frame(0x1B000010, {0x10, 0x00}, true));  // e.g. a gateway network frame not seen so far
        r.can1_rx(frame(0x3C0, {0x00}));
        r.sec(&kChgOn);
    }
    CHECK(r.list(), "non-diagnostic frames on can1: no pause");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Other frames:    10 not diagnostic") != std::string::npos, "... counted in the status");
}

static void test_obd_poll_state_retry() {
    printf("\ntest_obd_poll_state_retry\n");
    Rig r;
    r.to_requests();
    CHECK(r.poll_state() == VWEGOLF_CHARGING, "poll state CHARGING");
    MyPollers.drop_state = true;  // full poll queue: the change is lost
    r.sec(&kChgOff);
    CHECK(r.base()->m_poll_state == VWEGOLF_AWAKE && r.poll_state() == VWEGOLF_CHARGING, "change to AWAKE lost");
    MyPollers.drop_state = false;
    r.sec(&kChgOff, true, VWEGOLF_OBD_STATE_RETRY_SECS - 2);
    CHECK(r.poll_state() == VWEGOLF_CHARGING, "not resent before the retry time");
    r.sec(&kChgOff);
    CHECK(r.poll_state() == VWEGOLF_AWAKE, "resent after the retry time: poller runs AWAKE");
    int sets = r.base()->m_test_poll_state_sets;
    r.sec(&kChgOff, true, 10);
    CHECK(r.base()->m_test_poll_state_sets == sets, "applied: nothing more sent");
}

static void test_obd_stop_waits_for_list() {
    printf("\ntest_obd_stop_waits_for_list\n");
    Rig r;
    r.to_requests();
    r.poll_rounds = false;  // poller task stuck: the list is not removed
    r.sec(&kChgOff, true, VWEGOLF_OBD_STOP_DELAY_SECS + 3);
    CHECK(r.list() && r.can1.stop_count == 0, "list still installed: can1 not stopped");
    r.sec(&kChgOff, true, VWEGOLF_OBD_STOP_TIMEOUT_SECS);
    CHECK(r.can1.stop_count == 1 && r.can1.m_mode == CAN_MODE_OFF, "timeout: can1 stopped anyway");
    CHECK(r.list(), "... the list is left to the poller task (no poller mutexes from Ticker1)");
    r.poll_rounds = true;
    r.sec(&kChgOff);
    CHECK(!r.list(), "poller task back: its next round removes the list");
}

static void test_obd_start_failure() {
    printf("\ntest_obd_start_failure\n");
    Rig r;
    r.can1.start_result = ESP_FAIL;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 60);
    CHECK(r.can1.start_count == 1 && r.v->test_obd_start_failed(), "start failed: tried once, not every second");
    CHECK(r.can1.m_mode == CAN_MODE_OFF && r.can1.stop_count == 1 && r.can1.clear_count >= 1,
          "failed start left the mode set (as esp32can): can1 put back to off and cleared");
    CHECK(r.v->test_obd_can1() == 0 /*OFF*/ && !r.v->test_obd_can1_busy() && !r.v->test_obd_can1_owned(),
          "not settling, not taken for a can1 run by someone else");
    CHECK(MyPollers.can1_poweroff == OvmsPollers::BusPoweroff::None, "registered without auto power-off");
    r.sec(nullptr, false, VWEGOLF_BUS_TIMEOUT_SECS + 1);
    CHECK(!r.v->test_obd_start_failed(), "car off: may try again");
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 5);
    CHECK(r.can1.start_count == 2 && r.v->test_obd_start_failed() && r.can1.m_mode == CAN_MODE_OFF,
          "restart of a registered can1 fails too: detected by the result, can1 off");
    r.sec(nullptr, false, VWEGOLF_BUS_TIMEOUT_SECS + 1);
    r.can1.start_result = ESP_OK;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS);
    CHECK(r.can1.start_count == 3 && r.can1.m_mode == CAN_MODE_ACTIVE, "next charge: started");
}

static void test_obd_config_changed() {
    printf("\ntest_obd_config_changed\n");
    Rig r(false);
    MyConfig.SetParamValue("xvg", "obd.enable", "yes");
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 2);
    CHECK(r.can1.start_count == 0, "config not re-read every second");
    r.config_changed("vehicle");
    r.sec(&kChgOn);
    CHECK(r.can1.start_count == 0, "change of another config instance: ignored");
    r.config_changed();
    r.sec(&kChgOn);
    CHECK(r.can1.start_count == 1, "xvg changed: enabled, can1 started");
    MyConfig.SetParamValue("xvg", "obd.enable", "no");
    r.v->ConfigChanged(nullptr);  // config.mounted: all instances
    r.sec(&kChgOn, true, VWEGOLF_OBD_STOP_DELAY_SECS + 2);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "config reloaded: disabled, can1 stopped");
}

// 0x583 (ZV_02) with the lock state in d[2]; d[7] = locking mode.
static CAN_frame_t lock_frame(uint8_t state) {
    const bool locked = state != 0x40 && state != 0x80;
    return frame(0x583, {0x00, 0x00, state, 0x00, 0x00, 0x08, 0x57, (uint8_t)(locked ? 0x80 : 0x40)});
}
static void alarm_config(Rig& r, const char* value) {
    MyConfig.SetParamValue("xvg", "obd.enable.alarm_armed", value);
    r.config_changed();
}

static void test_obd_alarm_default() {
    printf("\ntest_obd_alarm_default\n");
    Rig r;
    r.to_requests();
    CHECK(r.list(), "setting not set, alarm state not known: requests run");
    const CAN_frame_t armed = lock_frame(0x0A);
    r.sec(&armed, true, 5);
    CHECK(r.list() && r.can1.m_mode == CAN_MODE_ACTIVE, "setting not set, alarm armed: requests run");
    CHECK(r.status().find("Alarm:") == std::string::npos, "status: no alarm line");
}

static void test_obd_alarm_states() {
    printf("\ntest_obd_alarm_states\n");
    static const char* const kArmed = "anti-theft alarm armed";
    static const char* const kNotArmed = "not armed";
    static const char* const kUnknown = "anti-theft alarm state not known";
    static const struct { uint8_t d2, d3, d7; const char* status; const char* msg; } kStates[] = {
        {0x08, 0x00, 0x80, kArmed, "08 (just locked with the fob): can1 off"},
        {0x0A, 0x00, 0x80, kArmed, "0A (locked with the fob): can1 off"},
        {0x0A, 0x80, 0x80, kArmed, "0A with the alarm bit: can1 off"},
        {0x8A, 0x10, 0x80, kArmed, "8A (locked with the fob, tailgate open): can1 off"},
        {0x28, 0x00, 0x80, kArmed, "28 (just locked with safelock): can1 off"},
        {0x3A, 0x00, 0x80, kArmed, "3A (locked with safelock): can1 off"},
        {0x40, 0x80, 0x40, kArmed, "40 with the alarm bit (just unlocked): can1 off"},
        {0x04, 0x00, 0x80, kNotArmed, "04 (locked from inside, a door unlocked): can1 runs"},
        {0x05, 0x00, 0x80, kNotArmed, "05 (locked from inside): can1 runs"},
        {0x84, 0x10, 0x80, kNotArmed, "84 (just locked from inside, tailgate open): can1 runs"},
        {0x85, 0x10, 0x80, kNotArmed, "85 (locked from inside, tailgate open): can1 runs"},
        {0x00, 0x00, 0x40, kNotArmed, "00 (unlocked, tailgate locked): can1 runs"},
        {0x40, 0x00, 0x40, kNotArmed, "40 (driver side unlocked): can1 runs"},
        {0x80, 0x00, 0x40, kNotArmed, "80 (unlocked): can1 runs"},
        {0xC0, 0x10, 0x40, kNotArmed, "C0 (driver side unlocked, tailgate open): can1 runs"},
        {0x00, 0x00, 0x00, kUnknown, "00 without a locking mode: can1 off"},
        {0x80, 0x00, 0x80, kUnknown, "locked without a lock bit: can1 off"},
    };
    for (const auto& s : kStates) {
        Rig r;
        alarm_config(r, "no");
        const CAN_frame_t f = frame(0x583, {0x00, 0x00, s.d2, s.d3, 0x00, 0x08, 0x57, s.d7});
        const bool runs = s.status == kNotArmed;
        r.sec(&f);
        r.to_requests();
        CHECK(r.list() == runs && (r.can1.start_count == 1) == runs, s.msg);
        CHECK(r.status().find(s.status) != std::string::npos, "status: alarm state");
    }
}

static void test_obd_alarm_not_known() {
    printf("\ntest_obd_alarm_not_known\n");
    {
        Rig r;
        alarm_config(r, "no");
        r.to_requests();
        CHECK(r.v->test_car_state() == VWEGOLF_CHARGING && r.can1.start_count == 0, "no 0x583 yet: can1 stays off");
        CHECK(r.status().find("anti-theft alarm state not known") != std::string::npos, "status: why");
        r.sec(&kKl15On);
        r.sec(&kChgOn, true, 5);
        CHECK(r.list(), "ignition on: requests run");
        const CAN_frame_t armed = lock_frame(0x0A);
        r.sec(&armed);
        CHECK(!r.list(), "armed counts also with the ignition on");
    }
    {
        Rig r;
        alarm_config(r, "no");
        r.sec(&kKl15On);
        r.sec(nullptr, true, VWEGOLF_BUS_TIMEOUT_SECS + 1);
        r.sec(nullptr, true, VWEGOLF_STATE_ENTRY_SECS + 5, &kChgOn);  // charging, only FCAN awake
        CHECK(r.v->test_car_state() == VWEGOLF_CHARGING && r.can1.start_count == 0,
              "KCAN silent since the ignition was on: can1 stays off");
    }
}

static void test_obd_alarm_lock_unlock() {
    printf("\ntest_obd_alarm_lock_unlock\n");
    Rig r;
    alarm_config(r, "no");
    const CAN_frame_t unlocked = lock_frame(0x80), arming = lock_frame(0x08), armed = lock_frame(0x0A);
    r.sec(&unlocked);
    r.to_requests();
    CHECK(r.list(), "unlocked, charging: requests run");
    CHECK(r.status().find("not armed") != std::string::npos, "status: not armed");

    // The frame arrives between two poll rounds: nothing more is sent, without waiting for the next round.
    CAN_frame_t f = arming;
    r.v->IncomingFrameCan3(&f);
    CHECK(!r.list(), "locked: list removed at once, before the next poll round");
    r.sec(&armed, true, VWEGOLF_OBD_STOP_DELAY_SECS + 1);
    CHECK(r.can1.m_mode == CAN_MODE_OFF && r.can1.stop_count == 1, "can1 stopped");
    CHECK(r.status().find("anti-theft alarm armed") != std::string::npos, "status: armed");
    r.sec(nullptr, true, 600, &kChgOn);
    CHECK(r.can1.start_count == 1 && !r.list(), "KCAN asleep for 10 min: still off");

    r.sec(&unlocked);
    r.sec(&kChgOn, true, 5);
    CHECK(r.can1.start_count == 2 && r.list(), "unlocked: requests run again");

    r.sec(&armed, true, VWEGOLF_OBD_STOP_DELAY_SECS + 2);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "locked again: can1 stopped");
    alarm_config(r, "yes");
    r.sec(&kChgOn);
    CHECK(r.can1.m_mode == CAN_MODE_ACTIVE, "setting back to yes: can1 runs while armed");
}

// "Not armed" while KCAN sleeps: kept for an unlocked car, but not for a car locked from inside.
static void test_obd_alarm_kcan_asleep() {
    printf("\ntest_obd_alarm_kcan_asleep\n");
    {
        Rig r;
        alarm_config(r, "no");
        const CAN_frame_t unlocked = lock_frame(0x80);
        r.sec(&unlocked);
        r.to_requests();
        r.sec(nullptr, true, 600, &kChgOn);
        CHECK(r.list() && r.can1.stop_count == 0, "unlocked, KCAN asleep for 10 min: requests run");
    }
    {
        Rig r;
        alarm_config(r, "no");
        const CAN_frame_t inside = lock_frame(0x05), armed = lock_frame(0x0A);
        r.sec(&inside);
        r.to_requests();
        r.sec(nullptr, true, VWEGOLF_BUS_TIMEOUT_SECS - 2, &kChgOn);
        CHECK(r.list(), "locked from inside, KCAN silent for less than the timeout: requests run");
        r.sec(nullptr, true, 1, &kChgOn);
        CHECK(!r.list(), "KCAN asleep: no requests");
        CHECK(r.status().find("anti-theft alarm state not known") != std::string::npos, "status: why");
        r.sec(nullptr, true, VWEGOLF_OBD_STOP_DELAY_SECS + 1, &kChgOn);
        CHECK(r.can1.m_mode == CAN_MODE_OFF, "can1 stopped");
        r.sec(&inside);
        r.sec(&kChgOn, true, VWEGOLF_OBD_MIN_INTERVAL_MS / 1000);  // the rate limit for a new poll list
        CHECK(r.list(), "KCAN awake, still locked from inside: requests run again");
        r.sec(&armed);
        r.sec(nullptr, true, VWEGOLF_BUS_TIMEOUT_SECS + 5, &kChgOn);
        CHECK(r.status().find("anti-theft alarm armed") != std::string::npos, "armed, KCAN asleep: stays armed");
    }
}

static void test_obd_status_frame_newer_than_now() {
    printf("\ntest_obd_status_frame_newer_than_now\n");
    Rig r;
    r.to_requests();
    g_tick_count -= 5;  // a KCAN frame arrives while the status is printed: its time is after `now`
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("KCAN 0 ms ago") != std::string::npos && w.out.find("4294967") == std::string::npos,
          "frame time after now: age 0, no wrap-around");
    g_tick_count += 5;
}

static void test_obd_other_ids_logged_once() {
    printf("\ntest_obd_other_ids_logged_once\n");
    Rig r;
    r.to_requests();
    for (int i = 0; i < 10; i++) {
        r.can1_rx(frame(0x1B000010, {0x10}, true));
        r.can1_rx(frame(0x1B000011, {0x11}, true));
    }
    r.can1_rx(frame(0x1B000012, {0x12}, true));
    CHECK(r.v->test_obd_other_logs() == 3, "two alternating ids + a third: each logged once (3 log lines)");
}

static void test_obd_can1_reset_gap() {
    printf("\ntest_obd_can1_reset_gap\n");
    Rig r;
    r.to_requests();
    r.can1.m_mode = CAN_MODE_OFF;  // a bus Reset() (Stop + Start) seen in its gap
    r.sec(&kChgOn, false);
    r.can1.m_mode = CAN_MODE_ACTIVE;
    r.sec(&kChgOn, true, 5);
    CHECK(r.v->test_obd_can1_owned() && !r.v->test_obd_can1_busy() && r.list(), "one tick not ACTIVE: still ours");
}

static void test_obd_pause_wording() {
    printf("\ntest_obd_pause_wording\n");
    {
        Rig r;
        r.to_requests();
        OvmsWriter w;
        r.v->test_obd_pause_cmd(&w);
        CHECK(w.out.find("can1 stops within a few seconds") != std::string::npos, "running: says can1 stops");
    }
    {
        Rig r;
        r.can1.m_mode = CAN_MODE_LISTEN;  // started from the shell
        r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 2);
        OvmsWriter w;
        r.v->test_obd_pause_cmd(&w);
        CHECK(w.out.find("left running") != std::string::npos && w.out.find("can1 stops") == std::string::npos,
              "can1 run by the shell: says it is left running");
    }
    {
        Rig r;
        OvmsWriter w;
        r.v->test_obd_pause_cmd(&w);
        CHECK(w.out.find("paused: no requests (until") != std::string::npos, "car off: no claim about can1");
    }
}

static void test_obd_bms_age_long_ago() {
    printf("\ntest_obd_bms_age_long_ago\n");
    Rig r;
    r.to_requests();
    OvmsPoller::poll_job_t job;
    job.type = 0x22;
    job.pid = 0x7448;
    uint8_t data[] = {0x01};
    r.v->IncomingPollReply(job, data, 1);
    g_tick_count += 30u * 24 * 3600 * 1000;  // 30 days later
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("BMS mode (7448): 1 HV active, long ago") != std::string::npos &&
              w.out.find("4294967") == std::string::npos,
          "reply older than ~24.8 days: 'long ago', no wrap-around");
}

static void test_obd_aux12v_refreshed() {
    printf("\ntest_obd_aux12v_refreshed\n");
    Rig r;
    r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 2);
    const int before = g_metrics.writes["ms_v_env_aux12v"];
    r.sec(&kChgOn, true, 5);
    CHECK(StandardMetrics.ms_v_env_aux12v->AsBool() && g_metrics.writes["ms_v_env_aux12v"] - before == 5,
          "state unchanged: v.e.aux12v still set every second (no staleness)");
}

static void test_obd_long_uptime() {
    printf("\ntest_obd_long_uptime\n");
    Rig r;
    r.to_requests();
    r.can1_rx(frame(0x7E0, {0x02, 0x10, 0x03}));
    r.sec(&kChgOn, true, VWEGOLF_OBD_FOREIGN_HOLD_MS / 1000 + 1);
    r.sec(&kChgOff, true, 3);
    r.sec(nullptr, false, VWEGOLF_BUS_TIMEOUT_SECS + 1);
    CHECK(r.v->test_car_state() == VWEGOLF_OFF && r.can1.m_mode == CAN_MODE_OFF, "tester gone, car asleep");
    g_tick_count += 30u * 24 * 3600 * 1000;  // 30 days later (old stamps now look "negative")
    r.sec(&kChgOn, false, VWEGOLF_STATE_ENTRY_SECS + 5);
    CHECK(r.can1.m_mode == CAN_MODE_ACTIVE && r.v->test_obd_can1() == 1 /*SETTLING*/,
          "30 days on, no gateway frame: can1 settling, not ready on an old gateway time");
    CHECK(!r.list(), "no requests");
    r.sec(&kChgOn, true, 2 + VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    CHECK(r.list(), "gateway frames: requests start, no stale 'another tester' pause");
}

static void test_obd_tx_failure_not_nrc() {
    printf("\ntest_obd_tx_failure_not_nrc\n");
    Rig r;
    r.to_requests();
    OvmsPoller::poll_job_t job;
    job.type = 0x22;
    job.pid = 0x7448;
    r.v->IncomingPollTxCallback(job, false);
    r.v->IncomingPollError(job, -2);  // POLLSINGLE_TXFAILURE from the poller
    r.v->IncomingPollError(job, 0x31);  // requestOutOfRange from the BMS
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("sent 0, failed 1, replies 0, negative 1") != std::string::npos,
          "transmit failure counted once as failed, only the real NRC as negative");
}

static void test_obd_resume_clears_blocks() {
    printf("\ntest_obd_resume_clears_blocks\n");
    {
        Rig r;
        r.can1.start_result = ESP_FAIL;
        r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 5);
        CHECK(r.v->test_obd_start_failed() && r.can1.start_count == 1, "start failed");
        r.can1.start_result = ESP_OK;
        r.v->test_obd_resume_cmd();
        r.sec(&kChgOn);
        CHECK(r.can1.start_count == 2 && r.can1.m_mode == CAN_MODE_ACTIVE, "xvg obd resume: started again at once");
    }
    {
        Rig r;
        r.can1.m_mode = CAN_MODE_LISTEN;  // started from the shell
        r.sec(&kChgOn, true, VWEGOLF_STATE_ENTRY_SECS + 2);
        OvmsWriter w;
        r.v->test_obd_resume_cmd(&w);
        CHECK(r.v->test_obd_can1_busy() && w.out.find("can can1 stop") != std::string::npos,
              "resume with someone else's can1 running: still hands off, says why");
        r.can1.m_mode = CAN_MODE_OFF;  // `can can1 stop`
        r.v->test_obd_resume_cmd();
        r.sec(&kChgOn);
        CHECK(!r.v->test_obd_can1_busy() && r.can1.start_count == 1, "stopped, resume: started by the e-Golf code");
    }
}

static void test_obd_flapping_gate_rate() {
    printf("\ntest_obd_flapping_gate_rate\n");
    Rig r;
    r.to_requests();
    OvmsPoller::poll_job_t job;
    job.type = 0x22;
    job.pid = 0x7448;
    r.v->IncomingPollTxCallback(job, true);  // 22 7448 sent now
    const int sets = r.base()->m_test_poll_list_sets;
    for (int i = 0; i < 10; i++) {  // gateway frames 2 s apart: the gate closes and opens again
        r.sec(&kChgOn, false, 2);
        r.sec(&kChgOn, true, 3);
    }
    CHECK(!r.list() && r.base()->m_test_poll_list_sets == sets + 1,
          "gate flapping for 50 s after a request: list removed, not installed again (no extra request)");
    r.sec(&kChgOn, true, 12);
    CHECK(r.list(), "60 s after the last request: installed again");
}

static void test_obd_flapping_gate_failed_tx() {
    printf("\ntest_obd_flapping_gate_failed_tx\n");
    Rig r;
    r.to_requests();  // list installed now: counts like a request
    const int sets = r.base()->m_test_poll_list_sets;
    OvmsPoller::poll_job_t job;
    for (int i = 0; i < 10; i++) {
        r.v->IncomingPollTxCallback(job, false);  // every request fails
        r.sec(&kChgOn, false, 2);
        r.sec(&kChgOn, true, 3);
    }
    CHECK(r.base()->m_test_poll_list_sets == sets + 1, "failed requests also hold the reinstall back");
}

static void test_obd_status_left_for_other_users() {
    printf("\ntest_obd_status_left_for_other_users\n");
    Rig r;
    r.to_requests();
    r.sec(&kChgOff, true, 1 + VWEGOLF_OBD_STOP_DELAY_SECS);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "can1 stopped by the e-Golf code");
    r.can1.m_mode = CAN_MODE_ACTIVE;  // the user starts it (`can can1 start ...`)
    r.sec(&kChgOff);
    r.can1.m_mode = CAN_MODE_OFF;     // ... and stops it again, with errors to inspect
    r.can1.m_status.error_flags = 0x800c11;
    const int clears = r.can1.clear_count;
    r.sec(&kChgOff, true, 3);
    CHECK(r.can1.clear_count == clears && r.can1.m_status.error_flags == 0x800c11,
          "can1 used by someone else since our stop: its status is left alone");
}

void test_obd_all() {
    test_obd_disabled_by_default();
    test_obd_charge_cycle();
    test_obd_send_gate();
    test_obd_foreign_tester();
    test_obd_error_pause();
    test_obd_manual_pause();
    test_obd_charging();
    test_obd_can1_in_use();
    test_obd_stopped_can1_flags();
    test_obd_shutdown();
    test_obd_shutdown_gate();
    test_obd_other_frames();
    test_obd_poll_state_retry();
    test_obd_stop_waits_for_list();
    test_obd_start_failure();
    test_obd_config_changed();
    test_obd_alarm_default();
    test_obd_alarm_states();
    test_obd_alarm_not_known();
    test_obd_alarm_lock_unlock();
    test_obd_alarm_kcan_asleep();
    test_obd_status_frame_newer_than_now();
    test_obd_other_ids_logged_once();
    test_obd_can1_reset_gap();
    test_obd_long_uptime();
    test_obd_tx_failure_not_nrc();
    test_obd_resume_clears_blocks();
    test_obd_flapping_gate_rate();
    test_obd_flapping_gate_failed_tx();
    test_obd_status_left_for_other_users();
    test_obd_pause_wording();
    test_obd_bms_age_long_ago();
    test_obd_aux12v_refreshed();
}
