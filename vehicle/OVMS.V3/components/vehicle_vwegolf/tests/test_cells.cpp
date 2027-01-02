// Cell voltages and module temperatures: the read of all cells and modules while charging and by command.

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

static const CAN_frame_t kKl15On  = frame(0x3C0, {0x00, 0x00, 0x03, 0x00});
static const CAN_frame_t kChgOn   = frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
static const CAN_frame_t kChgOff  = frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
static const CAN_frame_t kKcan    = frame(0x3C0, {0x00, 0x00, 0x00, 0x00});
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);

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
static bool near(double a, double b, double eps = 0.0005) { return fabs(a - b) < eps; }
static double num(const char* name) { return g_metrics.numbers.count(name) ? g_metrics.numbers[name] : -999; }

static const std::string kHealth = hex("26 7A 00 58") + std::string(88, (char)0xA6) + hex("51 E0 FF FE 74 48 04");
static void test_cells_decoder() {
    printf("\ntest_cells_decoder\n");
    std::string more;
    int dids = 0;
    for (int b = 0; b < VWEGOLF_BMS_BATCHES; b++) {
        VWeGolfBmsBatchRequest(b, more);
        dids += 1 + (int)more.size() / 2;
    }
    CHECK(dids == 88 + 27, "15 requests cover 88 cells and 27 modules");
    CHECK(VWeGolfBmsBatchRequest(0, more) == 0x1E40 && more == hex("1E 41 1E 42 1E 43 1E 44 1E 45 1E 46 1E 47"),
          "first request: 1E40-1E47");
    CHECK(VWeGolfBmsBatchRequest(10, more) == 0x1E90 && more.substr(12) == hex("1E 97"), "last cells: 1E90-1E97");
    CHECK(VWeGolfBmsBatchRequest(11, more) == 0x1EAE && VWeGolfBmsBatchRequest(12, more) == 0x1EB6 &&
              more.substr(12) == hex("1E BD"), "modules 1-16: 1EAE-1EBD");
    CHECK(VWeGolfBmsBatchRequest(13, more) == 0x7425 && more.substr(12) == hex("74 2C"), "modules 17-24: 7425-742C");
    CHECK(VWeGolfBmsBatchRequest(14, more) == 0x742D && more == hex("74 2E 74 2F"), "modules 25-27: 742D-742F");
    CHECK(VWeGolfBmsBatchName(1) == "cells 9-16" && VWeGolfBmsBatchName(14) == "modules 25-27", "names");

    VWeGolfBmsCells c;
    auto batch = [&c](int b, const std::string& s) {
        return VWeGolfBmsParseBatch(b, (const uint8_t*)s.data(), s.size(), c);
    };
    const std::string cells = hex("0B BD 1E 41 0B BC 1E 42 0B BD 1E 43 0B BD 1E 44 0B BD 1E 45 0B BD 1E 46 0B BD 1E 47 0B B0");
    CHECK(batch(0, cells) && near(c.volt[0], 4.005) && near(c.volt[1], 4.004) && near(c.volt[7], 3.992),
          "cells: 0BBD = 4.005 V");
    CHECK(batch(14, hex("6B 74 2E 50 74 2F 51")) && near(c.temp[24], 13.5) && near(c.temp[25], 0) && near(c.temp[26], 0.5),
          "modules: 6B = 13.5 °C, 50 = 0 °C");
    CHECK(!batch(1, cells) && !batch(0, cells.substr(0, 29)) && !batch(0, ""), "other batch / cut off / empty: no");
    CHECK(batch(14, hex("00 74 2E 01 74 2F D0")) && near(c.temp[24], -40) && near(c.temp[25], -39.5) &&
              near(c.temp[26], 64), "-40 °C (00) and -39.5 °C are values");
    std::string bad = cells;
    bad[4] = (char)0xFF;
    bad[5] = (char)0xFF;
    CHECK(!batch(0, bad) && !batch(14, hex("6B 74 2E FF 74 2F 51")), "fill pattern in one value: no");

    const float v[] = {3.9f, 3.8f, 4.0f, 3.8f, 4.0f};
    const VWeGolfBmsExtremes e = VWeGolfBmsFindExtremes(v, 5);
    CHECK(e.max_num == 3 && e.min_num == 2 && near(e.max, 4.0) && near(e.min, 3.8), "first one on a tie");
}

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    BmsSim sim;
    bool cells_answer = true;
    bool health_answer = true;
    bool gateway = true;

    Rig() {
        g_metrics = MetricStore{};
        g_tick_count = 100000;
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
    void sec(const CAN_frame_t& kcan, int n = 1) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            vwegolf_test_wall_time++;
            CAN_frame_t f = kcan;
            v->IncomingFrameCan3(&f);
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) {
                f = kGateway;
                v->IncomingFrameCan1(&f);
            }
            base()->Ticker1(1);
            if (base()->m_can1) v->PollerStateTicker(base()->m_can1);
            auto it = base()->m_test_poll_requests.find("!v.xvg.health");
            if (health_answer && it != base()->m_test_poll_requests.end()) {
                auto q = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
                base()->m_test_poll_requests.erase(it);
                q->Succeed(kHealth);
            }
            sim.answer(base(), cells_answer);
        }
    }
    // Charging up to the battery health read, then `more` seconds.
    void charge(int more = 5) { sec(kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS + more); }
    int queued() { return base()->m_test_poll_request_names["!v.xvg.cells.00"]; }  // cell reads so far
    int sets() { return base()->m_test_bms_v.sets; }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
};
}  // namespace

static void test_cells_while_charging() {
    printf("\ntest_cells_while_charging\n");
    Rig r;
    CHECK(num("xvg.b.cell.delta") == -999 && num("xvg.b.cell.max.num") == -999, "undefined until read");
    CHECK(r.status().find("Cells:           not read since the module started") != std::string::npos, "status: not read");
    r.charge(-5);
    CHECK(r.queued() == 0, "nothing in the first minutes of a charge");
    r.sec(kChgOn, 10);
    CHECK(r.queued() == 1 && r.sets() == 1 && r.base()->m_test_bms_t.sets == 1, "after 5 min: all cells and modules");
    CHECK(near(num("ms_v_bat_cac"), 98.5), "... with the battery health");
    CHECK(r.sim.asked.size() == 15 && r.sim.asked[0].rfind("1e40 1e41", 0) == 0, "15 requests");
    const auto& volt = g_metrics.vectors["ms_v_bat_cell_voltage"];
    const auto& temp = g_metrics.vectors["ms_v_bat_cell_temp"];
    CHECK(volt.size() == 88 && near(volt[8], 3.863) && near(volt[76], 3.870) && near(volt[0], 3.866), "88 voltages");
    CHECK(temp.size() == 27 && near(temp[2], 13.5) && near(temp[22], 10.5) && near(temp[26], 12.0), "27 temperatures");
    CHECK(near(num("xvg.b.cell.delta"), 0.007) && num("xvg.b.cell.min.num") == 9 && num("xvg.b.cell.max.num") == 77 &&
              num("xvg.b.module.min.num") == 23 && num("xvg.b.module.max.num") == 3, "spread and numbers");
    CHECK(r.status().find("Cells:           3.863-3.870 V, spread 7 mV (lowest 9, highest 77), modules 10.5-13.5 C, "
                          "0 min ago") != std::string::npos, "status line");

    r.sim.volt[50] = 3.840f;
    r.sec(kChgOn, VWEGOLF_CELLS_SECS - 15);
    CHECK(r.queued() == 1, "not before 10 min");
    r.sec(kChgOn, 20);
    CHECK(r.queued() == 2 && r.sets() == 2 && near(num("xvg.b.cell.delta"), 0.030) && num("xvg.b.cell.min.num") == 51,
          "10 min later: read again");
    r.sec(kChgOn, 20 * 3600);
    CHECK(r.queued() == 2 + 120 && r.sets() == r.queued(), "every 10 min, also after more than 18 h");
    r.sec(kChgOff, 60);
    const int before = r.queued();
    r.sec(kChgOff, 3600);
    CHECK(r.queued() == before, "charge ended: no more reads");

    // The battery health is read at most every 12 h, the cells in every charge.
    const int health = r.base()->m_test_poll_request_names["!v.xvg.health"];
    vwegolf_test_wall_time -= 20 * 3600;  // the last health read was just now
    r.charge(5);
    CHECK(r.base()->m_test_poll_request_names["!v.xvg.health"] == health && r.queued() == before + 1,
          "next charge, battery health not due: cells after 5 min all the same");
}

static void test_cells_freezing() {
    printf("\ntest_cells_freezing\n");
    Rig r;
    for (float& t : r.sim.temp) t = 1.0f;
    r.sim.temp[0] = 0.0f;
    r.sim.temp[5] = 1.5f;
    r.charge(10);
    CHECK(r.base()->m_test_bms_t.sets == 1 && near(num("ms_v_bat_pack_tmin"), 0.0) &&
              near(num("ms_v_bat_pack_tmax"), 1.5) && num("xvg.b.module.min.num") == 1,
          "a module at exactly 0.0 °C is the coldest (not skipped)");
    CHECK(r.status().find("modules 0.0-1.5 C") != std::string::npos, "status the same");
    for (float& t : r.sim.temp) t = -38.0f;
    r.sim.temp[9] = -40.0f;
    r.sec(kChgOn, VWEGOLF_CELLS_SECS);
    CHECK(r.base()->m_test_bms_t.sets == 2 && near(num("ms_v_bat_pack_tmin"), -40.0) && num("xvg.b.module.min.num") == 10,
          "-40 °C: the set is used");
}

static void test_cells_disabled() {
    printf("\ntest_cells_disabled\n");
    Rig r;
    MyConfig.SetParamValue("xvg", "obd.enable", "no");
    OvmsConfigParam p{"xvg"};
    r.v->ConfigChanged(&p);
    r.charge(1300);
    CHECK(r.queued() == 0 && r.can1.start_count == 0, "obd.enable off: no cells read");
}

static void test_cells_not_while_driving() {
    printf("\ntest_cells_not_while_driving\n");
    Rig r;
    r.sec(kKl15On, VWEGOLF_STATE_ENTRY_SECS + 3600);
    CHECK(r.v->test_car_state() == VWEGOLF_ON && r.can1.start_count == 0 && r.base()->m_test_poll_request_count == 0 &&
              r.base()->m_test_poll_list == nullptr, "an hour of driving: can1 never started, nothing asked");
    OvmsWriter w;
    r.v->test_obd_read_cmd(&w);
    r.sec(kKl15On, 12);
    CHECK(r.queued() == 1 && r.sets() == 1 && r.v->test_read_phase() == 0, "by command: read while on");
    CHECK(r.can1.m_mode == CAN_MODE_OFF, "... and can1 off again");
}

static void test_cells_failures() {
    printf("\ntest_cells_failures\n");
    {
        Rig r;
        r.sim.no_reply = "!v.xvg.cells.03";
        r.charge(10);
        CHECK(r.v->test_cells_inflight() && r.sets() == 0, "one request open: set not used");
        auto q = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(r.base()->m_test_poll_requests["!v.xvg.cells.03"]);
        r.base()->m_test_poll_requests.erase("!v.xvg.cells.03");
        q->Fail(0x31);
        r.sec(kChgOn, 2);
        CHECK(!r.v->test_cells_inflight() && r.sets() == 0 && num("xvg.b.cell.delta") == -999, "refused: nothing used");
        CHECK(r.status().find("Last cell read failed: cells 25-32: negative response 0x31") != std::string::npos,
              "status names the request and the reason");
        CHECK(near(num("ms_v_bat_cac"), 98.5), "battery health not affected");
    }
    {
        Rig r;
        r.charge(5);
        r.sim.volt[40] = 7.0f;  // impossible
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        r.sec(kChgOn, 8);
        CHECK(r.sets() == 1 && near(g_metrics.vectors["ms_v_bat_cell_voltage"][40], 3.866), "implausible: old set kept");
        CHECK(r.status().find("Last cell read failed: cells 41-48: value missing or implausible") != std::string::npos &&
                  r.status().find("98.50 Ah, SOH 88.7 % (estimate); cells failed: cells 41-48") != std::string::npos,
              "status: reason, and the read session's result");
        r.sim.volt[40] = 3.866f;
        r.v->test_obd_read_cmd(&w);
        r.sec(kChgOn, 8);
        CHECK(r.sets() == 2 && r.status().find("Last cell read failed") == std::string::npos, "next read: fine again");
    }
    {
        // The gateway goes quiet while requests are open: all of them are cancelled.
        Rig r;
        r.cells_answer = false;
        r.charge(5);
        CHECK(r.v->test_cells_inflight() && r.base()->m_test_poll_requests.size() == 15, "15 requests open");
        r.gateway = false;
        r.sec(kChgOn, 3);
        CHECK(!r.v->test_cells_inflight() && r.base()->m_test_poll_requests.empty(), "gate closed: cancelled");
        CHECK(r.status().find("Last cell read failed: interrupted: no gateway frame") != std::string::npos, "reason");
        r.gateway = true;
        r.cells_answer = true;
        r.sec(kChgOn, 120);
        CHECK(r.queued() == 1 && r.sets() == 0, "no retry of its own");
        r.sec(kChgOn, VWEGOLF_CELLS_SECS);
        CHECK(r.queued() == 2 && r.sets() == 1, "read again at the next interval");
    }
    {
        // Never answered: given up, and a late reply changes nothing.
        Rig r;
        r.cells_answer = false;
        r.charge(5);
        auto late = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(r.base()->m_test_poll_requests["!v.xvg.cells.00"]);
        r.base()->m_test_remove_fails = true;
        r.sec(kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 1);
        CHECK(!r.v->test_cells_inflight() &&
                  r.status().find("Last cell read failed: no result within 30 s") != std::string::npos, "given up after 30 s");
        late->Fail(0x31);
        r.sec(kChgOn, 2);
        CHECK(r.status().find("no result within 30 s") != std::string::npos &&
                  r.status().find("negative 0\n") != std::string::npos, "late result ignored (not counted either)");
    }
    {
        // Vehicle unload with requests open.
        Rig r;
        r.cells_answer = false;
        r.charge(5);
        auto q = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(r.base()->m_test_poll_requests["!v.xvg.cells.14"]);
        delete r.v;
        r.v = nullptr;
        CHECK(q->done, "vehicle unload: open requests removed while the vehicle still exists");
    }
}

static void test_cells_session() {
    printf("\ntest_cells_session\n");
    {
        // Battery health fails: the cells are read all the same.
        Rig r;
        r.health_answer = false;
        r.sec(kKcan, 3);
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        r.sec(kKcan, 8);
        auto q = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(r.base()->m_test_poll_requests["!v.xvg.health"]);
        r.base()->m_test_poll_requests.erase("!v.xvg.health");
        q->Fail(0x13);
        r.sec(kKcan, 5);
        CHECK(r.sets() == 1 && r.v->test_read_phase() == 0 &&
                  r.status().find("battery health failed: negative response 0x13; cells 3.863-3.870 V") != std::string::npos,
              "health refused: cells still read, both in the result");
    }
    {
        // The session ends between the two parts.
        Rig r;
        r.cells_answer = false;
        r.sec(kKcan, 3);
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        r.sec(kKcan, 12);
        CHECK(r.v->test_cells_inflight() && r.v->test_read_phase() != 0, "waiting for the cells");
        r.v->test_obd_pause_cmd();
        r.sec(kKcan, 3);
        CHECK(r.v->test_read_phase() == 0 && r.base()->m_test_poll_requests.empty() &&
                  r.status().find("98.50 Ah, SOH 88.7 % (estimate); history 29 quarters; insulation 4660 kOhm; "
                                  "cells not read: paused") != std::string::npos,
              "paused: requests cancelled, the first part stays in the result");
    }
    {
        // An automatic set is stuck when the command starts: the session waits for its own one.
        Rig r;
        r.sim.no_reply = "!v.xvg.cells.07";
        r.charge(5);
        CHECK(r.v->test_cells_inflight(), "automatic set stuck");
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        r.sec(kChgOn, 8);
        CHECK(r.v->test_read_phase() != 0, "battery health done, session waits");
        r.sim.no_reply = "";
        r.base()->m_test_poll_requests.clear();  // lost for good: given up after 30 s
        r.sec(kChgOn, 35);
        CHECK(r.v->test_read_phase() == 0 && r.queued() == 2 && r.sets() == 1 &&
                  r.status().find("(estimate); cells 3.863-3.870 V") != std::string::npos,
              "the session's result is its own set, not the failed one");
    }
    {
        // Another tester shows up right after the battery health read and the charge ends: the
        // cells are not read later.
        Rig r;
        for (int i = 0; i < 400 && r.base()->m_test_poll_request_names["!v.xvg.health"] == 0; i++) r.sec(kChgOn);
        CAN_frame_t tester = frame(0x744, {0x03, 0x22, 0xF1, 0x87});
        r.v->IncomingFrameCan1(&tester);
        r.sec(kChgOn, 3);
        CHECK(near(num("ms_v_bat_cac"), 98.5) && r.queued() == 0, "battery health read, cells still waiting");
        r.sec(kChgOff, VWEGOLF_OBD_FOREIGN_HOLD_MS / 1000);
        r.sec(kChgOn, VWEGOLF_STATE_ENTRY_SECS + 60);
        CHECK(r.base()->m_test_poll_list != nullptr, "next charge, requests running again");
        CHECK(r.queued() == 0, "charge ended: not read at the start of the next one");
    }
}

// xvg obd.enable.alarm_armed = no: the car is locked while the cell requests are queued.
static void test_cells_alarm() {
    printf("\ntest_cells_alarm\n");
    const CAN_frame_t unlocked = frame(0x583, {0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x43, 0x40});
    const CAN_frame_t arming   = frame(0x583, {0x00, 0x00, 0x08, 0x00, 0x00, 0x08, 0x43, 0x80});
    auto open = [](Rig& r) {
        int n = 0;
        for (auto& q : r.base()->m_test_poll_requests) n += q.first.rfind("!v.xvg.cells.", 0) == 0;
        return n;
    };
    for (const bool allowed : {false, true}) {
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable.alarm_armed", allowed ? "yes" : "no");
        r.v->ConfigChanged(nullptr);
        r.sec(unlocked);
        r.cells_answer = false;
        for (int i = 0; i < 400 && open(r) == 0; i++) r.sec(kChgOn);
        CHECK(open(r) > 1, "cell requests queued");
        CAN_frame_t f = arming;
        r.v->IncomingFrameCan3(&f);
        if (allowed)
            CHECK(open(r) > 1, "setting yes: locking changes nothing");
        else
            CHECK(open(r) == 0, "setting no: all cancelled by the lock frame itself");
    }
}

void test_cells_all() {
    test_cells_decoder();
    test_cells_while_charging();
    test_cells_freezing();
    test_cells_disabled();
    test_cells_not_while_driving();
    test_cells_failures();
    test_cells_session();
    test_cells_alarm();
}
