// Capacity history (74CC): decoder, the read after the battery health while charging and by command, failures.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "bms_sim.hpp"
#include "../src/egolf/bms.h"
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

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
static const std::vector<double>* vec(const char* name) {
    auto it = g_metrics.vectors.find(name);
    return it == g_metrics.vectors.end() ? nullptr : &it->second;
}
static const size_t npos = std::string::npos;

// 98.50 Ah; and 70.00 Ah, which proves no battery variant.
static const std::string kHealth = hex("26 7A 00 58") + std::string(88, (char)0xA6) + hex("51 E0 FF FE 74 48 04");
static const std::string kHealth70 = hex("1B 58 00 58") + std::string(88, (char)0x75) + hex("74 48 04");

static bool parse(const std::string& s, VWeGolfBmsHistory& h, std::string& why) {
    return VWeGolfBmsParseHistory((const uint8_t*)s.data(), s.size(), h, why);
}

static void test_history_decoder() {
    printf("\ntest_history_decoder\n");
    VWeGolfBmsHistory h;
    std::string why;
    const std::string car = BmsSimHistory();
    CHECK(car.size() == 1084 && parse(car, h, why), "reply like the car's (1084 bytes): understood");
    bool all = true;
    for (const auto& c : h.cap) all &= c.size() == 29;
    CHECK(h.size == 40 && h.steps == 29 && all, "room for 40 steps, 29 filled in every module");
    CHECK(near(h.cap[0][0], 110.4) && near(h.cap[0][1], 110.4) && h.cap[0][2] == 0 && near(h.cap[26][4], 110.4),
          "the first steps as read, the 0 stays 0");
    CHECK(near(h.cap[0][5], 108.6) && near(h.cap[1][5], 109.2), "x 0.6 Ah");
    CHECK(h.min.size() == 29 && h.max.size() == 29 && h.min[2] == 0 && h.max[2] == 0 && near(h.min[5], 108.6) &&
              near(h.max[5], 109.2), "lowest and highest module per step, the 0 too");
    CHECK(h.first == 5, "modules differ from step 5");
    CHECK(near(h.last.min, 99.0) && h.last.min_num == 11 && near(h.last.max, 100.8) && h.last.max_num == 4,
          "last step: lowest module 11, highest 4");

    std::string s = car;
    s[4 + 10] = (char)0xFF;  // module 1, step 10: not filled
    CHECK(parse(s, h, why) && h.cap[0].size() == 10 && h.cap[1].size() == 29 && h.steps == 29 && h.min.size() == 29,
          "0xFF ends a list (the values after it are not used)");
    s = car;
    for (int m = 0; m < 27; m++)
        for (int step = 0; step < 29; step++) s[4 + m * 40 + step] = (char)0xB0;
    CHECK(parse(s, h, why) && h.first == -1 && h.last.min_num == 1 && h.last.max_num == 1,
          "modules the same in every step: no hint");
    s = car.substr(0, 4) + std::string(1080, (char)0xFF);
    CHECK(parse(s, h, why) && h.steps == 0 && h.min.empty() && h.first == -1 && h.last.min_num == 0,
          "nothing filled yet: 0 steps");
    s = hex("1B 29 04 53") + std::string(27 * 41, (char)0x90);
    CHECK(parse(s, h, why) && h.size == 41 && h.steps == 41 && near(h.cap[26][40], 86.4),
          "more steps per module: read as they come");
    CHECK(parse(car + hex("01 02"), h, why) && h.steps == 29, "longer reply: the rest is not used");

    s = car;
    s[0] = 17;
    CHECK(!parse(s, h, why) && why == "17 modules, 27 expected" && h.steps == 0, "module count checked");
    s = car;
    s[3] = 0x37;
    CHECK(!parse(s, h, why) && why == "total 1079, 27 x 40 expected", "total checked");
    CHECK(!parse(car.substr(0, 1000), h, why) && why == "cut off (1000 of 1084 bytes)", "cut off");
    CHECK(!parse(car.substr(0, 3), h, why) && why == "too short (3 bytes)" && !parse("", h, why), "too short");
}

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    BmsSim sim;
    std::string health = kHealth;
    bool health_answer = true;
    bool cells_answer = true;
    bool gateway = true;

    explicit Rig(const char* variant = "300 VIN") {
        g_metrics = MetricStore{};
        g_tick_count = 100000;
        MyConfig = OvmsConfig{};
        MyEvents = OvmsEvents{};
        MyPollers = OvmsPollers{};
        MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        if (variant[0]) MyConfig.SetParamValue("xvg", "variant.detected", variant);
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
    std::shared_ptr<OvmsPoller::OnceOffPoll> request(const char* name) {
        auto it = base()->m_test_poll_requests.find(name);
        if (it == base()->m_test_poll_requests.end()) return nullptr;
        return std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
    }
    // The control unit refuses a request that is open.
    void refuse(const char* name, int code) {
        auto q = request(name);
        base()->m_test_poll_requests.erase(name);
        if (q) q->Fail(code);
    }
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
            auto q = request("!v.xvg.health");
            if (health_answer && q) {
                base()->m_test_poll_requests.erase("!v.xvg.health");
                q->Succeed(health);
            }
            sim.answer(base(), cells_answer);
        }
    }
    // Charging up to the battery health read, then `more` seconds.
    void charge(int more = 5) { sec(kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS + more); }
    void unplug() { sec(kChgOff, 60); }
    // Module restart: the vehicle and the metrics are new, the config stays.
    void restart() {
        delete v;
        g_metrics = MetricStore{};
        v = new OvmsVehicleVWeGolf();
    }
    int reads() { return base()->m_test_poll_request_names["!v.xvg.hist"]; }
    int health_reads() { return base()->m_test_poll_request_names["!v.xvg.health"]; }
    int cell_reads() { return base()->m_test_poll_request_names["!v.xvg.cells.00"]; }
    void read_cmd() {
        OvmsWriter w;
        v->test_obd_read_cmd(&w);
    }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
};
}  // namespace

static void test_history_while_charging() {
    printf("\ntest_history_while_charging\n");
    Rig r;
    CHECK(vec("xvg.b.hist.cap.mod.01") == nullptr && vec("xvg.b.hist.soh.mod.27") == nullptr &&
              vec("xvg.b.hist.cap.min") == nullptr && num("xvg.b.hist.steps") == -999 &&
              num("xvg.b.hist.first") == -999, "undefined until read");
    CHECK(r.status().find("History:         not read since the module started") != npos, "status: not read");
    r.charge(-5);
    CHECK(r.reads() == 0, "nothing in the first minutes of a charge");
    r.sec(kChgOn, 10);
    CHECK(r.reads() == 1 && r.sim.hist_answers == 1, "after 5 min: read");
    const auto& order = r.base()->m_test_poll_request_order;
    CHECK(order.size() >= 3 && order[0] == "!v.xvg.health" && order[1] == "!v.xvg.hist" &&
              order[2] == "!v.xvg.cells.00",
          "queued after the battery health request, before the cells");

    const auto* cap1 = vec("xvg.b.hist.cap.mod.01");
    const auto* cap4 = vec("xvg.b.hist.cap.mod.04");
    const auto* cap27 = vec("xvg.b.hist.cap.mod.27");
    CHECK(cap1 && cap4 && cap27 && cap1->size() == 29 && cap27->size() == 29 && near((*cap1)[0], 110.4) &&
              (*cap1)[2] == 0 && near((*cap4)[28], 100.8), "27 lists in Ah, from step 0");
    const auto* soh1 = vec("xvg.b.hist.soh.mod.01");
    const auto* soh11 = vec("xvg.b.hist.soh.mod.11");
    CHECK(soh1 && soh11 && soh1->size() == 29 && near((*soh1)[0], 99.5, 0.001) && (*soh1)[2] == 0 &&
              near((*soh1)[5], 97.8, 0.001) && near((*soh11)[28], 89.2, 0.001), "and in % of 111 Ah (300)");
    const auto* low = vec("xvg.b.hist.cap.min");
    const auto* high = vec("xvg.b.hist.cap.max");
    CHECK(low && high && low->size() == 29 && (*low)[2] == 0 && near((*low)[28], 99.0) && near((*high)[28], 100.8),
          "lowest and highest module per step");
    CHECK(num("xvg.b.hist.steps") == 29 && num("xvg.b.hist.first") == 5, "steps and hint");
    CHECK(r.status().find("History:         29 quarters (the first 5 the same in every module), last 99.0-100.8 Ah, read 0 "
                          "min ago\n") != npos, "status line");

    r.sec(kChgOn, 2 * 3600);
    CHECK(r.reads() == 1 && r.cell_reads() > 10, "once per charge session (the cells go on)");
    r.unplug();
    r.charge(5);
    CHECK(r.reads() == 1 && r.health_reads() == 1 && r.cell_reads() > 12,
          "next charge, battery health not due: not read either");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(5);
    CHECK(r.reads() == 2 && r.health_reads() == 2, "battery health due again: read with it");
}

static void test_history_after_restart() {
    printf("\ntest_history_after_restart\n");
    Rig r;
    r.charge(5);
    CHECK(r.reads() == 1, "read with the battery health");
    r.unplug();
    r.restart();
    r.sim.no_reply = "!v.xvg.hist";
    r.charge(5);
    CHECK(r.health_reads() == 0 && r.reads() == 1, "after a restart: battery health not due, history empty: read");
    r.refuse("!v.xvg.hist", 0x22);
    r.sec(kChgOn, 2);
    CHECK(r.status().find("History:         not read since the module started\nLast history read failed: negative "
                          "response 0x22\n") != npos && vec("xvg.b.hist.cap.mod.01") == nullptr, "refused: status");
    r.sim.no_reply = "";
    r.sec(kChgOn, 3600);
    CHECK(r.reads() == 1, "no retry of its own in the same charge");
    r.unplug();
    r.charge(5);
    CHECK(r.reads() == 2 && num("xvg.b.hist.steps") == 29 && r.status().find("Last history read failed") == npos,
          "next charge, still empty: read again");
    r.unplug();
    r.charge(5);
    CHECK(r.reads() == 2, "then only with the battery health");
}

static void test_history_variant() {
    printf("\ntest_history_variant\n");
    Rig r("");
    r.health = kHealth70;  // proves no variant
    r.charge(5);
    const auto* cap1 = vec("xvg.b.hist.cap.mod.01");
    CHECK(cap1 && cap1->size() == 29 && vec("xvg.b.hist.soh.mod.01") == nullptr &&
              vec("xvg.b.hist.soh.mod.27") == nullptr,
          "battery variant unknown: Ah only, no %");
    MyConfig.SetParamValue("xvg", "variant", "300");
    OvmsConfigParam p{"xvg"};
    r.v->ConfigChanged(&p);
    r.sec(kChgOn, 2);
    const auto* soh1 = vec("xvg.b.hist.soh.mod.01");
    CHECK(soh1 && soh1->size() == 29 && near((*soh1)[0], 99.5, 0.001) && vec("xvg.b.hist.soh.mod.27") != nullptr,
          "variant set: % of 111 Ah without a new read");
    MyConfig.SetParamValue("xvg", "variant", "190");
    r.v->ConfigChanged(&p);
    r.sec(kChgOn, 2);
    soh1 = vec("xvg.b.hist.soh.mod.01");
    CHECK(soh1 && near((*soh1)[0], 147.2, 0.001) && r.reads() == 1, "variant changed: % of 75 Ah");
    MyConfig.SetParamValue("xvg", "variant", "auto");
    r.v->ConfigChanged(&p);
    r.sec(kChgOn, 2);
    CHECK(vec("xvg.b.hist.soh.mod.01") == nullptr && vec("xvg.b.hist.cap.mod.01") != nullptr,
          "unknown again: % empty, Ah stay");
}

static void test_history_session() {
    printf("\ntest_history_session\n");
    {
        Rig r;
        r.sec(kKcan, 3);
        r.read_cmd();
        r.sec(kKcan, 15);
        CHECK(r.reads() == 1 && r.v->test_read_phase() == 0 &&
                  r.status().find("car awake: 98.50 Ah, SOH 88.7 % (estimate); cells 3.863-3.870 V, modules "
                                  "10.5-13.5 C; history 29 quarters\n") != npos, "xvg obd read: history in the result");
        for (int m = 0; m < 27; m++)
            for (int step = 0; step < 12; step++) r.sim.hist[4 + m * 40 + step] = (char)0xB0;
        for (int m = 0; m < 27; m++)
            for (int step = 12; step < 40; step++) r.sim.hist[4 + m * 40 + step] = (char)0xFF;
        r.read_cmd();
        r.sec(kKcan, 10);
        CHECK(r.reads() == 2 && num("xvg.b.hist.steps") == 12 && num("xvg.b.hist.first") == -999 &&
                  vec("xvg.b.hist.cap.mod.01")->size() == 12 &&
                  r.status().find("History:         12 quarters (all the same in every module), last "
                                  "105.6-105.6 Ah, read 0 min ago\n") != npos,
              "next read without a difference: hint gone");
        r.sim.hist[4] = (char)0xA0;  // module 1, step 0
        r.read_cmd();
        r.sec(kKcan, 10);
        CHECK(num("xvg.b.hist.first") == 0 &&
                  r.status().find("History:         12 quarters (modules differ from the first), last 105.6-105.6 Ah")
                      != npos, "modules differ from the first quarter");
        for (int m = 0; m < 27; m++) r.sim.hist[4 + m * 40] = (char)0xFF;
        r.read_cmd();
        r.sec(kKcan, 12);
        CHECK(num("xvg.b.hist.steps") == 0 && vec("xvg.b.hist.cap.mod.01")->empty() &&
                  vec("xvg.b.hist.cap.min")->empty() &&
                  r.status().find("History:         no quarter filled yet, read 0 min ago\n") != npos &&
                  r.status().find("; history 0 quarters\n") != npos, "nothing filled: 0 quarters");
    }
    {
        // The battery health is refused: the history is read all the same.
        Rig r;
        r.health_answer = false;
        r.sec(kKcan, 3);
        r.read_cmd();
        r.sec(kKcan, 8);
        r.refuse("!v.xvg.health", 0x13);
        r.sec(kKcan, 5);
        CHECK(r.reads() == 1 && num("xvg.b.hist.steps") == 29 &&
                  r.status().find("battery health failed: negative response 0x13; cells 3.863-3.870 V, modules "
                                  "10.5-13.5 C; history 29 quarters\n") != npos, "health refused: history read");
    }
    {
        // The history is refused: the session reports it, the values of the last read stay.
        Rig r;
        r.sec(kKcan, 3);
        r.read_cmd();
        r.sec(kKcan, 15);
        r.sim.no_reply = "!v.xvg.hist";
        r.read_cmd();
        r.sec(kKcan, 8);
        r.refuse("!v.xvg.hist", 0x31);
        r.sec(kKcan, 3);
        CHECK(r.reads() == 2 && r.v->test_read_phase() == 0 &&
                  r.status().find("(estimate); cells 3.863-3.870 V, modules 10.5-13.5 C; history failed: negative "
                                  "response 0x31\n") != npos, "result: history failed");
        CHECK(num("xvg.b.hist.steps") == 29 && vec("xvg.b.hist.cap.mod.01") &&
                  r.status().find("History:         29 quarters") != npos &&
                  r.status().find("Last history read failed: negative response 0x31") != npos,
              "last read's values stay");
    }
    {
        // The session ends before the history is in.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.sec(kKcan, 3);
        r.read_cmd();
        r.sec(kKcan, 12);
        CHECK(r.v->test_hist_inflight() && r.v->test_read_phase() != 0, "waiting for the history");
        r.v->test_obd_pause_cmd();
        r.sec(kKcan, 3);
        CHECK(r.v->test_read_phase() == 0 && !r.v->test_hist_inflight() && r.base()->m_test_poll_requests.empty() &&
                  r.status().find("(estimate); cells 3.863-3.870 V, modules 10.5-13.5 C; history not read: paused (xvg "
                                  "obd pause)\n") != npos, "paused: request cancelled, the rest stays in the result");
    }
    {
        // Neither cells nor history in.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.cells_answer = false;
        r.sec(kKcan, 3);
        r.read_cmd();
        r.sec(kKcan, 12);
        r.v->test_obd_pause_cmd();
        r.sec(kKcan, 3);
        CHECK(r.status().find("98.50 Ah, SOH 88.7 % (estimate); cells and history not read: paused (xvg obd "
                              "pause)\n") != npos, "both missing: one reason");
    }
    {
        // An automatic read is stuck when the command starts: the session waits for its own one.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.charge(5);
        CHECK(r.v->test_hist_inflight() && r.reads() == 1, "automatic read stuck");
        r.read_cmd();
        r.sec(kChgOn, 8);
        CHECK(r.v->test_read_phase() != 0, "battery health and cells done, session waits");
        r.sim.no_reply = "";
        r.base()->m_test_poll_requests.erase("!v.xvg.hist");  // lost for good: given up after 30 s
        r.sec(kChgOn, 30);
        CHECK(r.v->test_read_phase() == 0 && r.reads() == 2 && num("xvg.b.hist.steps") == 29 &&
                  r.status().find("modules 10.5-13.5 C; history 29 quarters\n") != npos,
              "the session's result is its own read, not the failed one");
    }
    {
        Rig r;
        r.sec(kKl15On, VWEGOLF_STATE_ENTRY_SECS + 3600);
        CHECK(r.v->test_car_state() == VWEGOLF_ON && r.reads() == 0, "an hour of driving: not read");
        r.read_cmd();
        r.sec(kKl15On, 12);
        CHECK(r.reads() == 1 && num("xvg.b.hist.steps") == 29 && r.v->test_read_phase() == 0,
              "by command: read while on");
    }
}

static void test_history_failures() {
    printf("\ntest_history_failures\n");
    {
        Rig r;
        r.sim.hist[0] = 17;
        r.charge(5);
        CHECK(r.reads() == 1 && vec("xvg.b.hist.cap.mod.01") == nullptr && num("xvg.b.hist.steps") == -999 &&
                  r.status().find("History:         not read since the module started\nLast history read failed: reply "
                                  "not understood: 17 modules, 27 expected\n") != npos,
              "structure does not fit: not used, status says why");
    }
    {
        // The battery health gets no reply during a charge: the history is read once it is given up.
        Rig r;
        r.health_answer = false;
        r.charge(5);
        CHECK(r.reads() == 0, "waits while the battery health request is open");
        r.base()->m_test_poll_requests.erase("!v.xvg.health");
        r.sec(kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 2);
        CHECK(r.reads() == 1 && num("xvg.b.hist.steps") == 29 &&
                  r.status().find("Last read failed: no result within 30 s") != npos, "then read");
    }
    {
        // The gateway goes quiet while the request is open.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.charge(5);
        CHECK(r.v->test_hist_inflight(), "request open");
        r.gateway = false;
        r.sec(kChgOn, 3);
        CHECK(!r.v->test_hist_inflight() && r.request("!v.xvg.hist") == nullptr &&
                  r.status().find("Last history read failed: interrupted: no gateway frame") != npos,
              "gate closed: cancelled");
    }
    {
        // Never answered: given up, and a late reply changes nothing.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.charge(5);
        auto late = r.request("!v.xvg.hist");
        r.base()->m_test_remove_fails = true;
        r.sec(kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 1);
        CHECK(late && !r.v->test_hist_inflight() &&
                  r.status().find("Last history read failed: no result within 30 s") != npos, "given up after 30 s");
        if (late) late->Succeed(r.sim.hist);
        r.sec(kChgOn, 2);
        CHECK(vec("xvg.b.hist.cap.mod.01") == nullptr && r.status().find("no result within 30 s") != npos,
              "late reply ignored");
    }
    {
        // Vehicle unload with the request open.
        Rig r;
        r.sim.no_reply = "!v.xvg.hist";
        r.charge(5);
        auto q = r.request("!v.xvg.hist");
        delete r.v;
        r.v = nullptr;
        CHECK(q && q->done, "vehicle unload: open request removed while the vehicle still exists");
    }
    {
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable", "no");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        r.charge(1300);
        CHECK(r.reads() == 0, "obd.enable off: not read");
        MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        r.v->ConfigChanged(&p);
        r.sec(kChgOn, 30);
        CHECK(r.health_reads() == 1 && r.reads() == 1, "switched on during the charge: read with the battery health");
    }
    {
        // Another tester shows up right after the battery health read, and the charge ends: the history is not read at
        // the start of the next one (only after its 5 min).
        Rig r;
        for (int i = 0; i < 400 && r.health_reads() == 0; i++) r.sec(kChgOn);
        CAN_frame_t tester = frame(0x744, {0x03, 0x22, 0xF1, 0x87});
        r.v->IncomingFrameCan1(&tester);
        r.sec(kChgOn, 3);
        CHECK(near(num("ms_v_bat_cac"), 98.5) && r.reads() == 0, "battery health read, history still waiting");
        r.sec(kChgOff, VWEGOLF_OBD_FOREIGN_HOLD_MS / 1000);
        r.sec(kChgOn, VWEGOLF_STATE_ENTRY_SECS + 60);
        CHECK(r.base()->m_test_poll_list != nullptr && r.reads() == 0, "next charge: not read at its start");
        r.sec(kChgOn, VWEGOLF_HEALTH_CHARGING_SECS);
        CHECK(r.reads() == 1 && num("xvg.b.hist.steps") == 29, "after 5 min: read (no history yet)");
    }
}

void test_history_all() {
    test_history_decoder();
    test_history_while_charging();
    test_history_after_restart();
    test_history_variant();
    test_history_session();
    test_history_failures();
}
