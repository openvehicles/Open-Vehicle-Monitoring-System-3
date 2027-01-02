// test_read.cpp — `xvg obd read [wake]` (vehicle_vwegolf_obd.cpp, read session): waking only with `wake`, no wake
// or hold frame without it, the wake hold past 10 s up to 60 s, release at the end, the guards (12 V alert, 15 min
// gap, pause, disabled), failures (no answer, car falls asleep, cap), and the BMS mode coming with the request.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "bms_sim.hpp"
#include "../src/egolf/bms.h"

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

static CAN_frame_t frame(uint32_t id, std::initializer_list<uint8_t> bytes, bool ext = false) {
    CAN_frame_t f{};
    f.MsgID = id;
    f.FIR.B.FF = ext ? CAN_frame_ext : CAN_frame_std;
    f.FIR.B.DLC = static_cast<uint8_t>(bytes.size());
    int i = 0;
    for (uint8_t b : bytes) f.data.u8[i++] = b;
    return f;
}

static const CAN_frame_t kKcan    = frame(0x3C0, {0x00, 0x00, 0x00, 0x00});  // KCAN traffic, ignition off
static const CAN_frame_t kKl15On  = frame(0x3C0, {0x00, 0x00, 0x03, 0x00});
static const CAN_frame_t kChgOn   = frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
static const CAN_frame_t kFcan    = frame(0x131, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
static const CAN_frame_t kChgOff  = frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
static const CAN_frame_t kBcu     = frame(0x17332510, {0x09, 0x42});         // the BCU answering a wake
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);
static const uint32_t kNmId = 0x1B00007D;  // OVMS's NM frames (spare node 0x7D)

static std::string hex(const char* s) {
    std::string out;
    unsigned v;
    int n;
    while (sscanf(s, " %2x%n", &v, &n) == 1) {
        out.push_back((char)v);
        s += n;
    }
    return out;
}
static std::string cells() {
    std::string c(88, (char)0xA6);  // 99.6 Ah each
    return c;
}
// 74CB 98.50 Ah + 51E0 FF FE + 7448 = 1 (HV active)
static const std::string kReply = hex("26 7A 00 58") + cells() + hex("51 E0 FF FE 74 48 01");

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    bool poll_rounds = true;  // false: the poller task does not run a round
    bool gateway = true;      // false: no gateway frame on can1
    BmsSim sim;
    bool cells_answer = true;

    Rig() {
        g_metrics = MetricStore{};
        g_tick_count = 100000;
        g_delay_hook = nullptr;
        MyConfig = OvmsConfig{};
        MyEvents = OvmsEvents{};
        MyPollers = OvmsPollers{};
        MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        MyConfig.SetParamValue("xvg", "variant.detected", "300 VIN");
        MyPcpApp.devices.clear();
        MyPcpApp.devices["can1"] = &can1;
        vwegolf_test_wall_time = 1765000000;
        v = new OvmsVehicleVWeGolf();
    }
    ~Rig() {
        delete v;
        MyPcpApp.devices.clear();
        vwegolf_test_wall_time = 0;
    }
    OvmsVehicle* base() { return static_cast<OvmsVehicle*>(v); }

    // n seconds: optional KCAN frame, gateway frame on can1 while it runs, Ticker1, one poll round.
    void sec(const CAN_frame_t* kcan, int n = 1, const CAN_frame_t* fcan = nullptr) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            vwegolf_test_wall_time++;
            if (kcan) { CAN_frame_t f = *kcan; v->IncomingFrameCan3(&f); }
            if (fcan) { CAN_frame_t f = *fcan; v->IncomingFrameCan2(&f); }
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) {
                CAN_frame_t f = kGateway;
                v->IncomingFrameCan1(&f);
            }
            base()->Ticker1(1);
            if (poll_rounds && base()->m_can1) v->PollerStateTicker(base()->m_can1);
            sim.answer(base(), cells_answer);
        }
    }
    void kcan(const CAN_frame_t& f) { CAN_frame_t c = f; v->IncomingFrameCan3(&c); }
    std::shared_ptr<OvmsPoller::OnceOffPoll> request() {
        auto it = base()->m_test_poll_requests.find("!v.xvg.health");
        if (it == base()->m_test_poll_requests.end()) return nullptr;
        return std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
    }
    // Until the read request is queued (KCAN kept alive), at most `secs` seconds.
    bool until_request(int secs) {
        for (int i = 0; i < secs && !request(); i++) sec(&kKcan);
        return request() != nullptr;
    }
    void answer(const std::string& data) {
        auto q = request();
        base()->m_test_poll_requests.erase("!v.xvg.health");
        if (q) q->Succeed(data);
        sec(&kKcan, 4);  // result applied, cells read and applied, session ends
    }
    int nm_frames() {
        int n = 0;
        for (auto& r : base()->m_can3->tx_log) if (r.extended && r.id == kNmId) n++;
        return n;
    }
    bool last_nm_is_release() {
        const TxRecord* last = nullptr;
        for (auto& r : base()->m_can3->tx_log) if (r.extended && r.id == kNmId) last = &r;
        return last && (last->data[2] & 0x40) == 0;  // wake-request bit cleared
    }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
    std::string cmd(bool wake) {
        OvmsWriter w;
        v->test_obd_read_cmd(&w, wake);
        return w.out;
    }
};
}  // namespace

static void test_read_decoder_mode() {
    printf("\ntest_read_decoder_mode\n");
    VWeGolfBmsHealth h;
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)kReply.data(), kReply.size(), h) && h.has_precise && h.has_mode &&
          h.mode == 1, "74CB + 51E0 + 7448: mode 1 after the precise value");
    const std::string no_precise = hex("26 7A 00 58") + cells() + hex("74 48 04");
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)no_precise.data(), no_precise.size(), h) && !h.has_precise &&
          h.has_mode && h.mode == 4, "51E0 left out: 7448 still found");
    const std::string unknown = hex("26 7A 00 58") + cells() + hex("12 34 05 74 48 01");
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)unknown.data(), unknown.size(), h) && !h.has_mode,
          "an unknown DID stops the parsing (its length is unknown)");
}

static void test_read_asleep_without_wake() {
    printf("\ntest_read_asleep_without_wake\n");
    Rig r;
    r.sec(nullptr, 3);
    CHECK(r.v->test_car_state() == VWEGOLF_OFF, "car asleep");
    CHECK(r.cmd(false).find("Not read: the car is asleep (to wake it: xvg obd read wake)") != std::string::npos,
          "plain read: refused with the hint");
    r.sec(nullptr, 5);
    CHECK(r.base()->m_can3->tx_log.empty() && r.can1.start_count == 0, "nothing sent, can1 not started");
}

static void test_read_wake() {
    printf("\ntest_read_wake\n");
    Rig r;
    r.sec(nullptr, 3);
    CHECK(r.cmd(true).find("Waking the car and reading") != std::string::npos, "read wake: accepted");
    r.sec(nullptr);
    CHECK(r.nm_frames() >= 2 && r.v->test_read_phase() == 1 /*WAKING*/ && r.v->test_wake_session(),
          "wake sent (NM burst), waiting for the BCU");
    r.kcan(kBcu);
    r.sec(&kKcan);
    CHECK(r.v->test_read_phase() == 2 /*RUNNING*/, "BCU answered: running");
    CHECK(r.until_request(20), "can1 started, settled, request queued");
    CHECK(r.can1.start_count == 1 && r.v->test_car_state() == VWEGOLF_AWAKE, "can1 started while the car is AWAKE");
    const int nm_before = r.nm_frames();
    r.sec(&kKcan, 12);  // hold past the usual 10 s while the reply is outstanding
    CHECK(r.v->test_wake_session() && r.nm_frames() > nm_before, "hold continues past 10 s (NM frames go on)");
    r.answer(kReply);
    CHECK(fabs(g_metrics.numbers["ms_v_bat_cac"] - 98.5) < 0.01 && g_metrics.numbers["xvg.b.bms.mode"] == 1,
          "values set, BMS mode from the same request");
    CHECK(r.v->test_read_phase() == 0 && !r.v->test_wake_session() && r.last_nm_is_release(),
          "session over: wake released (release frame)");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Read (command):  last 0 min ago, woken: 98.50 Ah, SOH 88.7 % (estimate); cells 3.863-3.870 V, modules "
                     "10.5-13.5 C") != std::string::npos,
          "status: last read with its result");
    CHECK(w.out.find("Read with wake:  allowed again in 15 min") != std::string::npos, "status: 15 min gap");
    r.sec(&kKcan, 5);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "can1 stopped after the read (AWAKE)");

    // 15 min gap for `wake`, none for a plain read.
    CHECK(r.cmd(true).find("Not read: the last read that woke the car was less than 15 min ago") != std::string::npos,
          "second read wake within 15 min: refused");
    CHECK(r.cmd(false).find("Reading") != std::string::npos, "plain read while awake: allowed");
}

static void test_read_wake_no_answer() {
    printf("\ntest_read_wake_no_answer\n");
    Rig r;
    r.sec(nullptr, 3);
    r.cmd(true);
    r.sec(nullptr, 5);  // the car never answers
    CHECK(r.v->test_read_phase() == 0 && !r.v->test_wake_session(), "no BCU answer within 3 s: session over");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("the car did not wake") != std::string::npos, "status: the car did not wake");
    CHECK(r.can1.start_count == 0, "can1 never started");
    CHECK(r.cmd(true).find("less than 15 min ago") != std::string::npos, "a failed wake counts for the gap");
    g_tick_count += VWEGOLF_READ_WAKE_GAP_MS;
    CHECK(r.cmd(true).find("Waking") != std::string::npos, "15 min later: allowed again");
}

static void test_read_wake_cap() {
    printf("\ntest_read_wake_cap\n");
    Rig r;
    r.sec(nullptr, 3);
    r.cmd(true);
    r.sec(nullptr);
    r.kcan(kBcu);
    CHECK(r.until_request(20), "request queued");
    r.base()->m_test_poll_requests.clear();  // never answered, and lost (no 30 s give-up either way)
    r.sec(&kKcan, VWEGOLF_READ_MAX_SECS);
    CHECK(r.v->test_read_phase() == 0 && !r.v->test_wake_session() && r.last_nm_is_release(),
          "60 s cap: session over, wake released");
}

static void test_read_guards() {
    printf("\ntest_read_guards\n");
    {
        Rig r;
        r.sec(nullptr, 3);
        StandardMetrics.ms_v_bat_12v_voltage_alert->SetValue(true);
        CHECK(r.cmd(true).find("Not read: 12 V battery alert") != std::string::npos, "12 V alert: no wake");
        r.sec(nullptr, 3);
        CHECK(r.base()->m_can3->tx_log.empty(), "nothing sent");
        StandardMetrics.ms_v_bat_12v_voltage_alert->SetValue(false);
    }
    {
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable", "no");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        CHECK(r.cmd(true).find("disabled") != std::string::npos, "obd.enable no: refused");
    }
    {
        Rig r;
        r.v->test_obd_pause_cmd(nullptr);
        CHECK(r.cmd(true).find("Not read: paused") != std::string::npos, "paused: refused");
    }
}

// xvg obd.enable.alarm_armed = no
static void test_read_alarm() {
    printf("\ntest_read_alarm\n");
    const CAN_frame_t armed    = frame(0x583, {0x00, 0x00, 0x0A, 0x00, 0x00, 0x08, 0x57, 0x80});
    const CAN_frame_t unlocked = frame(0x583, {0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x43, 0x40});
    {
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable.alarm_armed", "no");
        r.v->ConfigChanged(nullptr);
        r.sec(nullptr, 3);
        CHECK(r.cmd(true).find("Not read: anti-theft alarm state not known") != std::string::npos,
              "asleep, state not known: refused with wake");
        r.sec(&armed);
        CHECK(r.cmd(false).find("Not read: anti-theft alarm armed") != std::string::npos, "armed, awake: refused");
        r.sec(nullptr, VWEGOLF_BUS_TIMEOUT_SECS + 2);
        CHECK(r.v->test_car_state() == VWEGOLF_OFF, "car asleep");
        CHECK(r.cmd(true).find("Not read: anti-theft alarm armed") != std::string::npos,
              "armed, asleep: refused with wake");
        r.sec(nullptr, 5);
        CHECK(r.base()->m_can3->tx_log.empty() && r.can1.start_count == 0, "car not woken, can1 not started");

        r.sec(&unlocked);
        r.cmd(false);
        CHECK(r.until_request(12), "unlocked: read sent");
        r.kcan(armed);
        CHECK(!r.request(), "locked during the read: request cancelled at once");
        r.sec(&armed, 2);
        CHECK(r.status().find("anti-theft alarm armed") != std::string::npos, "status: why the read ended");
        r.sec(&armed, VWEGOLF_OBD_STOP_DELAY_SECS + 1);
        CHECK(r.can1.m_mode == CAN_MODE_OFF, "can1 stopped");
    }
    {
        // Charge with the car locked: the automatic read waits and goes out after the unlock.
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable.alarm_armed", "no");
        r.v->ConfigChanged(nullptr);
        r.sec(&armed);
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS + 60);
        CHECK(!r.request() && r.can1.start_count == 0, "charging locked: nothing read");
        CHECK(r.status().find("waiting (anti-theft alarm armed)") != std::string::npos, "status: battery health waits");
        r.sec(&unlocked);
        r.sec(&kChgOn, 6);
        CHECK(r.request() != nullptr, "unlocked: battery health read sent");
    }
}

static void test_read_awake_plain() {
    printf("\ntest_read_awake_plain\n");
    {
        Rig r;
        r.sec(&kKcan, 3);  // unlocked: KCAN awake
        CHECK(r.v->test_car_state() == VWEGOLF_AWAKE, "car awake");
        CHECK(r.cmd(false).find("Reading") != std::string::npos, "plain read: accepted");
        CHECK(r.until_request(20), "can1 started, request queued");
        r.answer(kReply);
        CHECK(fabs(g_metrics.numbers["ms_v_bat_cac"] - 98.5) < 0.01, "values set");
        CHECK(r.nm_frames() == 0, "no wake or hold frame at any time");
    }
    {
        Rig r;
        r.sec(&kKcan, 3);
        r.cmd(false);
        CHECK(r.until_request(20), "request queued");
        r.sec(nullptr, VWEGOLF_BUS_TIMEOUT_SECS + 2);  // the car falls asleep before the reply
        CHECK(r.v->test_read_phase() == 0, "session over");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        // The gate closes 1 s after the bus goes quiet and cancels the request, before the car state is OFF.
        CHECK(w.out.find("interrupted: no KCAN / FCAN frame") != std::string::npos,
              "status: interrupted when the bus went quiet");
        CHECK(r.nm_frames() == 0, "still no wake frame");
    }
    {
        // `wake` with the car already awake: no wake burst, but the hold.
        Rig r;
        r.sec(&kKcan, 3);
        r.cmd(true);
        r.sec(&kKcan);
        CHECK(r.v->test_wake_session() && r.base()->m_can3->reset_count == 0,
              "read wake while awake: hold started without a controller reset");
        CHECK(r.until_request(20), "request queued");
        r.answer(kReply);
        CHECK(!r.v->test_wake_session() && r.last_nm_is_release(), "released at the end");
    }
}

static void test_read_on() {
    printf("\ntest_read_on\n");
    Rig r;
    r.sec(&kKl15On, VWEGOLF_STATE_ENTRY_SECS + 4);
    CHECK(r.can1.start_count == 0, "car on: can1 off, nothing read by itself");
    CHECK(r.cmd(true).find("Reading") != std::string::npos, "car on: read wake = plain read");
    r.sec(&kKl15On, 5);
    CHECK(r.request() != nullptr && r.nm_frames() == 0 && !r.v->test_wake_session(),
          "can1 started and read, no wake / hold");
    auto q = r.request();
    r.base()->m_test_poll_requests.erase("!v.xvg.health");
    q->Succeed(kReply);
    r.sec(&kKl15On, 4);
    CHECK(r.v->test_read_phase() == 0, "session over");
    r.sec(&kKl15On, 5);
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "car still on: can1 stopped again after the read");
    CHECK(r.cmd(true).find("Reading") != std::string::npos, "no 15 min gap after a read that did not wake");
}

// Fix 1: an automatic read waiting at the session start finishes the session (no "not finished within 60 s").
static void test_read_takes_auto_read() {
    printf("\ntest_read_takes_auto_read\n");
    Rig r;
    r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS - 5);
    r.poll_rounds = false;  // the automatic read becomes due, but no poll round queues it yet
    for (int i = 0; i < 10 && r.v->test_health_want() == 0; i++) r.sec(&kChgOn);
    CHECK(r.v->test_health_want() == 1 /*AUTO*/ && r.request() == nullptr, "automatic read waiting");
    CHECK(r.cmd(false).find("Reading") != std::string::npos, "read while charging: accepted");
    r.poll_rounds = true;
    r.sec(&kChgOn);
    CHECK(r.request() != nullptr, "the (automatic) read goes out");
    auto q = r.request();
    r.base()->m_test_poll_requests.erase("!v.xvg.health");
    q->Succeed(kReply);
    r.sec(&kChgOn, 4);
    CHECK(r.v->test_read_phase() == 0, "session finished with that result");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("car charging: 98.50 Ah") != std::string::npos, "status: the session's result (not 60 s)");
    CHECK(r.base()->m_test_poll_request_names["!v.xvg.health"] == 1, "no second read");
}

// Fix 1, other case: an automatic read already in flight at the session start is not the session's; the session
// sends its own read after it.
static void test_read_auto_in_flight() {
    printf("\ntest_read_auto_in_flight\n");
    Rig r;
    r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS + 2);
    auto autoq = r.request();
    CHECK(autoq != nullptr, "automatic read in flight");
    r.cmd(false);
    r.sec(&kChgOn);
    r.base()->m_test_poll_requests.erase("!v.xvg.health");
    autoq->Succeed(kReply);
    r.sec(&kChgOn, 2);
    CHECK(r.v->test_read_phase() != 0 && r.request() != nullptr && r.request() != autoq,
          "its result does not end the session; the session's own read follows");
    r.answer(kReply);
    CHECK(r.v->test_read_phase() == 0, "the session's own result ends it");
}

// Fix 3: awake on FCAN only (KCAN asleep, e.g. right after a charge): `wake` does the full wake, not the light hold.
static void test_read_wake_fcan_only() {
    printf("\ntest_read_wake_fcan_only\n");
    Rig r;
    r.sec(nullptr, 3, &kFcan);
    CHECK(r.v->test_car_state() == VWEGOLF_AWAKE, "car awake on FCAN only");
    CHECK(r.cmd(true).find("Waking the car") != std::string::npos, "read wake: full wake");
    CHECK(r.base()->m_can3->reset_count == 1 && r.nm_frames() >= 2, "controller reset + wake burst on KCAN");
    r.sec(nullptr, 1, &kFcan);
    CHECK(r.v->test_read_phase() == 1 /*WAKING*/, "waiting for the BCU's answer");
}

// Fix 4: can1 unusable: the session ends at once (or after the 20 s send deadline), the hold is released.
static void test_read_can1_blocked() {
    printf("\ntest_read_can1_blocked\n");
    {
        Rig r;
        r.sec(&kKcan, 3);
        r.can1.start_result = ESP_FAIL;
        r.cmd(true);  // KCAN active: hold
        r.sec(&kKcan, 3);
        CHECK(r.v->test_read_phase() == 0 && !r.v->test_wake_session() && r.last_nm_is_release(),
              "can1 start failed: session over at once, hold released");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        CHECK(w.out.find("can1 start failed") != std::string::npos, "status: can1 start failed");
        CHECK(r.cmd(false).find("Not read: can1 start failed (retried after the car was off)") != std::string::npos,
              "next command: refused");
        r.can1.start_result = ESP_OK;
    }
    {
        Rig r;
        r.gateway = false;  // can1 never settles, the gate never opens
        r.sec(&kKcan, 3);
        r.cmd(true);
        r.sec(&kKcan, VWEGOLF_READ_SEND_SECS - 2);
        CHECK(r.v->test_read_phase() != 0 && r.v->test_wake_session(), "still trying before 20 s");
        r.sec(&kKcan, 3);
        CHECK(r.v->test_read_phase() == 0 && !r.v->test_wake_session(), "not sent within 20 s: over, released");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        CHECK(w.out.find("not sent within 20 s (can1 not ready)") != std::string::npos, "status names the blocker");
    }
}

// Fix 6: the BMS mode is used even when the capacity is not, and named in the failure.
static void test_read_mode_kept() {
    printf("\ntest_read_mode_kept\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.cmd(false);
    CHECK(r.until_request(20), "request queued");
    const std::string bad = hex("FF FF 00 58") + cells() + hex("51 E0 FF FE 74 48 07");
    r.answer(bad);
    CHECK(g_metrics.numbers["xvg.b.bms.mode"] == 7, "BMS mode 7 set although the capacity is implausible");
    CHECK(g_metrics.numbers.count("ms_v_bat_cac") == 0, "capacity not used");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("implausible capacity (pack 655.35 Ah, BMS mode 7 initializing)") != std::string::npos,
          "failure names the BMS mode");
}

// A plain `wakeup` on a sleeping car, the BCU answering during its wait (as in test_wake).
static bool wakeup(Rig& r) {
    int delays = 0;
    g_delay_hook = [&](TickType_t t) {
        g_tick_count += t;
        if (++delays == 3) r.kcan(kBcu);
    };
    const bool ok = r.v->CommandWakeup() == Success;
    g_delay_hook = nullptr;
    return ok;
}

// Round 2, fix 1: a request found while a session already runs is discarded (logged), the session goes on.
static void test_read_stray_request() {
    printf("\ntest_read_stray_request\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.cmd(false);
    r.sec(&kKcan);
    CHECK(r.v->test_read_phase() == 2, "session running");
    CHECK(r.cmd(false).find("already in progress") != std::string::npos, "second command: refused");
    r.v->test_set_read_request(2 /*PLAIN*/);
    r.sec(&kKcan);
    CHECK(r.v->test_read_request() == 0 && r.v->test_read_phase() == 2, "stray request discarded, session goes on");
}

// Round 2, fix 2: `xvg obd read wake` just before a `wakeup` session's 10 s are over joins and holds it.
static void test_read_joins_wakeup() {
    printf("\ntest_read_joins_wakeup\n");
    Rig r;
    r.sec(nullptr, 3);
    CHECK(wakeup(r), "plain wakeup");
    r.sec(&kKcan, VWEGOLF_WAKE_HOLD_SECS - 1);
    CHECK(r.v->test_wake_session(), "wakeup session in its last second");
    CHECK(r.cmd(true).find("Reading") != std::string::npos, "read wake: car awake, held");
    r.sec(&kKcan, 5);
    CHECK(r.v->test_wake_session() && !r.last_nm_is_release(), "the session goes on past the 10 s (held)");
    CHECK(r.until_request(20), "request queued");
    r.answer(kReply);
    CHECK(!r.v->test_wake_session() && r.last_nm_is_release(), "released when the read is done");
}

// Round 2, fix 3: an automatic read the session counts on stays wanted when charging ends meanwhile.
static void test_read_auto_charge_ends() {
    printf("\ntest_read_auto_charge_ends\n");
    Rig r;
    r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS - 5);
    r.poll_rounds = false;
    for (int i = 0; i < 10 && r.v->test_health_want() == 0; i++) r.sec(&kChgOn);
    CHECK(r.v->test_health_want() == 1 && r.request() == nullptr, "automatic read waiting");
    r.cmd(false);
    r.sec(&kChgOff, 2);  // the charge ends: AWAKE
    CHECK(r.v->test_car_state() == VWEGOLF_AWAKE && r.v->test_health_want() == 1, "charge over, the read stays wanted");
    r.poll_rounds = true;
    CHECK(r.until_request(10), "the read goes out (the session allows AWAKE)");
    r.answer(kReply);
    CHECK(r.v->test_read_phase() == 0, "session finished with its result");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("car charging: 98.50 Ah") != std::string::npos, "status: the result (not 'not sent within 20 s')");
}

// Round 2, fix 4: a read whose hold was ended by something else does not end a later `wakeup` session.
static void test_read_hold_cleared() {
    printf("\ntest_read_hold_cleared\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.cmd(true);  // hold
    CHECK(r.until_request(20), "request queued, car held");
    r.sec(nullptr, VWEGOLF_BUS_TIMEOUT_SECS + 1, &kFcan);  // KCAN idle (FCAN still up): Ticker1 ends the session
    CHECK(!r.v->test_wake_session() && r.v->test_read_phase() != 0, "wake session ended (KCAN idle), read goes on");
    CHECK(wakeup(r), "user's wakeup: a new session");
    r.answer(kReply);
    CHECK(r.v->test_read_phase() == 0, "read finished");
    CHECK(r.v->test_wake_session() && !r.last_nm_is_release(), "the user's wakeup session is left alone");
}

// A request that could not be sent is reported as such (not as "no reply").
static void test_read_tx_failure() {
    printf("\ntest_read_tx_failure\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.cmd(false);
    CHECK(r.until_request(20), "request queued");
    auto q = r.request();
    r.base()->m_test_poll_requests.erase("!v.xvg.health");
    q->Fail(POLLSINGLE_TXFAILURE);
    r.sec(&kKcan, 4);
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Last read failed: transmit failed") != std::string::npos, "status: transmit failed");
}

// A read session sends only once the gate has been open VWEGOLF_OBD_GATE_REOPEN_ROUNDS rounds, as the poll list.
static void test_read_gate_rounds() {
    printf("\ntest_read_gate_rounds\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.cmd(false);
    int waiting = 0;
    bool early = false;
    for (int i = 0; i < 20 && !r.request(); i++) {
        r.sec(&kKcan);
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        if (w.out.find("Send gate:       open, waiting to resume") != std::string::npos) {
            waiting++;
            early |= r.request() != nullptr;
        }
    }
    CHECK(waiting == VWEGOLF_OBD_GATE_REOPEN_ROUNDS - 1 && !early, "nothing sent in the first open rounds");
    CHECK(r.request() != nullptr, "sent in the round the poll list is installed");
    r.answer(kReply);
    r.sec(&kKcan, 5);
    CHECK(r.v->test_read_phase() == 0 && r.can1.m_mode == CAN_MODE_OFF, "first read done, can1 stopped");

    // A second read within VWEGOLF_OBD_MIN_INTERVAL_MS: the poll list stays out (rate limit), the session's request
    // goes out after the same rounds all the same.
    r.cmd(false);
    waiting = 0;
    bool sent_waiting = false;
    for (int i = 0; i < 20 && !r.request(); i++) {
        r.sec(&kKcan);
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        if (w.out.find("Send gate:       open, waiting to resume") != std::string::npos) {
            waiting++;
            sent_waiting = r.request() != nullptr;
        }
    }
    CHECK(sent_waiting && waiting == VWEGOLF_OBD_GATE_REOPEN_ROUNDS,
          "second read: sent in the 3rd open round, poll list still held back");
    r.answer(kReply);
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(r.v->test_read_phase() == 0 && w.out.find("car awake: 98.50 Ah") != std::string::npos,
          "second read finished with its result");
}

// Another command still deciding: refused, its reservation left as it is.
static void test_read_reserved() {
    printf("\ntest_read_reserved\n");
    Rig r;
    r.sec(&kKcan, 3);
    r.v->test_set_read_request(1 /*RESERVED*/);
    CHECK(r.cmd(false).find("already in progress") != std::string::npos, "second command while one decides: refused");
    CHECK(r.v->test_read_request() == 1 && r.v->test_read_phase() == 0, "reservation kept, no session started");
    r.v->test_set_read_request(0);
    CHECK(r.cmd(false).find("Reading") != std::string::npos, "reservation released: accepted");
}

// Without a read session, an automatic read that was not sent yet is dropped when charging ends.
static void test_read_auto_dropped() {
    printf("\ntest_read_auto_dropped\n");
    Rig r;
    r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS - 5);
    r.poll_rounds = false;
    for (int i = 0; i < 10 && r.v->test_health_want() == 0; i++) r.sec(&kChgOn);
    CHECK(r.v->test_health_want() == 1 && r.request() == nullptr, "automatic read waiting");
    r.sec(&kChgOff, 2);
    CHECK(r.v->test_car_state() == VWEGOLF_AWAKE && r.v->test_health_want() == 0, "charge over: the read is dropped");
    r.poll_rounds = true;
    r.sec(&kKcan, 5);
    CHECK(r.request() == nullptr, "nothing sent afterwards");
}

void test_read_all() {
    test_read_decoder_mode();
    test_read_asleep_without_wake();
    test_read_wake();
    test_read_wake_no_answer();
    test_read_wake_cap();
    test_read_guards();
    test_read_alarm();
    test_read_awake_plain();
    test_read_on();
    test_read_takes_auto_read();
    test_read_auto_in_flight();
    test_read_wake_fcan_only();
    test_read_can1_blocked();
    test_read_mode_kept();
    test_read_stray_request();
    test_read_joins_wakeup();
    test_read_auto_charge_ends();
    test_read_hold_cleared();
    test_read_tx_failure();
    test_read_gate_rounds();
    test_read_reserved();
    test_read_auto_dropped();
}
