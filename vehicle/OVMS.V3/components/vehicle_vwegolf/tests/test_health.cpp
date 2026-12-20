// test_health.cpp — battery health: the 74CB / 51E0 decoder (egolf/bms.*) with the reference vector from
// a real car, and the read schedule in vehicle_vwegolf_obd.cpp: after 5 min of charging, at most every 12 h,
// one retry after a failure, never automatically in ON, the clock rule, `xvg obd read`, the gate cancelling a
// request in flight, the metrics, the stored precise value and the variant proven by capacity.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "bms_sim.hpp"
#include "../src/egolf/bms.h"

#include <cmath>
#include <cstdio>
#include <ctime>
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
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);

static const time_t kWall = 1765000000;  // 2025-12-06, a set clock

// "26 7A ..." -> bytes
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

// 74CB reply of a real 300: 98.50 Ah, 88 cell groups.
static const std::string k74cb = hex(
    "26 7A 00 58 "
    "A6 A6 A6 A6 A6 A7 A5 A5 A4 A6 A7 A6 A6 A7 A6 A5 A8 A7 A7 A6 A5 A5 A5 A4 A6 A6 A7 A6 "
    "A6 A6 A7 A5 A5 A7 A5 A6 A7 A7 A8 A7 A6 A6 A6 A6 A8 A6 A8 A7 A8 A9 A8 A6 A5 A6 A6 A6 A6 A6 A7 A8 "
    "A7 A8 A7 A7 A7 A8 A6 A7 A6 A7 A7 A8 A8 A7 A8 A8 A8 A7 A6 A7 A7 A7 A7 A7 A8 A8 A7 A7");
static const std::string kNoPrecise = k74cb + hex("51 E0 FF FE");  // as the car answers today
static const std::string kPrecise   = k74cb + hex("51 E0 3A 34");  // 14900 -> 93.7 %

// Lifetime counters from the same car and day.
static const std::string k1e32 = hex("1E 32 01 90 66 17 FE 6F 82 C8 08 5D 5F AC F7 DC BF 33");
static const std::string k74ce = hex("74 CE 06 2C 80 00 00 00 00 00 39 00 02 00 00");
static const std::string k74cf = hex("74 CF 08 00 70 F6 7E 00 26 8B 7D 02 D6 B4 F3 00 F1 D4 14 02 50 F3 F7 00 CB 05 C6 "
                                     "00 16 EF B0 00 07 DD A0");
static const std::string k74d0 = hex("74 D0 07 00 78 A2 D7 00 4C D3 8D 00 09 F8 F0 00 20 32 99 00 00 17 70 00 01 82 83 "
                                     "00 00 09 CE");
static const std::string kAll = kNoPrecise + hex("74 48 04") + k1e32 + k74ce + k74cf + k74d0;

static bool near(double a, double b, double eps = 0.05) { return fabs(a - b) < eps; }

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    BmsSim sim;
    bool cells_answer = true;

    // stored_variant: config xvg variant.detected before the vehicle starts ("" = none).
    explicit Rig(const char* stored_variant = "300 VIN", bool keep_config = false) {
        g_metrics = MetricStore{};
        g_tick_count = 100000;
        if (!keep_config) MyConfig = OvmsConfig{};
        MyEvents = OvmsEvents{};
        MyPollers = OvmsPollers{};
        MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        if (stored_variant && *stored_variant) MyConfig.SetParamValue("xvg", "variant.detected", stored_variant);
        MyPcpApp.devices.clear();
        MyPcpApp.devices["can1"] = &can1;
        vwegolf_test_wall_time = kWall;
        v = new OvmsVehicleVWeGolf();
    }
    ~Rig() {
        delete v;
        MyPcpApp.devices.clear();
        vwegolf_test_wall_time = 0;
    }
    OvmsVehicle* base() { return static_cast<OvmsVehicle*>(v); }

    // n seconds: KCAN frame, gateway frame on can1 while it runs, Ticker1, one poll round; the clock moves too.
    void sec(const CAN_frame_t* kcan, int n = 1, bool gateway = true) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            if (vwegolf_test_wall_time > 1000) vwegolf_test_wall_time++;
            if (kcan) { CAN_frame_t f = *kcan; v->IncomingFrameCan3(&f); }
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) {
                CAN_frame_t f = kGateway;
                v->IncomingFrameCan1(&f);
            }
            base()->Ticker1(1);
            if (base()->m_can1) v->PollerStateTicker(base()->m_can1);
            if (cells_answer) sim.answer(base());
        }
    }
    std::shared_ptr<OvmsPoller::OnceOffPoll> request() {
        auto it = base()->m_test_poll_requests.find("!v.xvg.health");
        if (it == base()->m_test_poll_requests.end()) return nullptr;
        return std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
    }
    int requests() const { return const_cast<Rig*>(this)->base()->m_test_poll_request_names["!v.xvg.health"]; }
    // The poller finishes the request (and removes it), then the next second applies the result.
    void answer(const std::string& data) {
        auto q = request();
        base()->m_test_poll_requests.erase("!v.xvg.health");
        if (q) q->Succeed(data);
        sec(&kChgOn);
    }
    void fail(int code, const CAN_frame_t* kcan = &kChgOn) {
        auto q = request();
        base()->m_test_poll_requests.erase("!v.xvg.health");
        if (q) q->Fail(code);
        sec(kcan);
    }
    // Plug in: CHARGING after the 30 s entry delay, then `secs` more seconds of charging.
    void charge(int secs) { sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + secs); }
    // Charge stops: the car leaves CHARGING at once (KCAN still awake).
    void unplug(int secs = 5) { sec(&kChgOff, secs); }
};

std::string cfg(const char* name) { return MyConfig.GetParamValue("xvg", name, ""); }
}  // namespace

static void test_health_decoder() {
    printf("\ntest_health_decoder\n");
    VWeGolfBmsHealth h;
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)kNoPrecise.data(), kNoPrecise.size(), h), "reference reply parsed");
    CHECK(near(h.capacity_ah, 98.50f, 0.001), "capacity 0x267A = 98.50 Ah");
    CHECK(h.weakest == 9 && near(h.cell_ah[8], 98.4f), "weakest cell group 9: 0xA4 = 98.4 Ah (first of two)");
    CHECK(h.strongest == 50 && near(h.cell_ah[49], 101.4f), "strongest cell group 50: 0xA9 = 101.4 Ah");
    CHECK(near(VWeGolfBmsSoh(h.capacity_ah, 111.0f), 88.7f, 0.001), "estimate SOH 98.50 / 111 = 88.7 %");
    CHECK(h.has_precise && h.precise_raw == 0xFFFE && !h.precise_valid, "51E0 FF FE: present, no value");

    CHECK(VWeGolfBmsParseHealth((const uint8_t*)kPrecise.data(), kPrecise.size(), h) && h.precise_valid &&
          near(h.precise_soh, 93.7f, 0.001), "51E0 14900 -> 93.7 %");
    float soh = -1;
    CHECK(VWeGolfBmsPreciseSoh(14162, soh) && soh == 0.0f, "14162 -> 0 %");
    CHECK(VWeGolfBmsPreciseSoh(14949, soh) && near(soh, 99.9f, 0.001), "14949 -> 99.9 %");
    CHECK(!VWeGolfBmsPreciseSoh(14161, soh) && !VWeGolfBmsPreciseSoh(14950, soh), "outside 14162..14949: no value");

    CHECK(VWeGolfBmsParseHealth((const uint8_t*)k74cb.data(), k74cb.size(), h) && !h.has_precise,
          "51E0 left out of the reply: 74CB still used");
    const std::string other = k74cb + hex("12 34 56 78");
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)other.data(), other.size(), h) && !h.has_precise,
          "another DID after 74CB: not taken for 51E0");
    CHECK(!VWeGolfBmsParseHealth((const uint8_t*)k74cb.data(), k74cb.size() - 1, h), "one byte short: rejected");
    std::string wrong = k74cb;
    wrong[3] = 0x57;
    CHECK(!VWeGolfBmsParseHealth((const uint8_t*)wrong.data(), wrong.size(), h), "cell-group count 87: rejected");
    CHECK(!VWeGolfBmsParseHealth(nullptr, 0, h), "no data: rejected");
    CHECK(VWeGolfBmsSoh(98.5f, 0) == 0, "unknown nominal: no SOH");

    CHECK(VWeGolfBmsParseHealth((const uint8_t*)kNoPrecise.data(), kNoPrecise.size(), h) && VWeGolfBmsPlausible(h),
          "reference reply: plausible");
    std::string fill = kNoPrecise;
    fill[0] = (char)0xFF;
    fill[1] = (char)0xFF;
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)fill.data(), fill.size(), h) && !VWeGolfBmsPlausible(h),
          "pack FF FF (655.35 Ah): implausible");
    std::string zero = kNoPrecise;
    zero[0] = 0;
    zero[1] = 0;
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)zero.data(), zero.size(), h) && !VWeGolfBmsPlausible(h),
          "pack 0 Ah: implausible");
    std::string cell = kNoPrecise;
    cell[4 + 20] = (char)0xFF;  // 153 Ah
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)cell.data(), cell.size(), h) && !VWeGolfBmsPlausible(h),
          "one cell group FF (153 Ah): implausible");
    cell[4 + 20] = 0;
    CHECK(VWeGolfBmsParseHealth((const uint8_t*)cell.data(), cell.size(), h) && !VWeGolfBmsPlausible(h),
          "one cell group 0 Ah: implausible");
}

static bool parse(const std::string& s, VWeGolfBmsHealth& h) {
    return VWeGolfBmsParseHealth((const uint8_t*)s.data(), s.size(), h);
}

static void test_counters_decoder() {
    printf("\ntest_counters_decoder\n");
    VWeGolfBmsHealth h;
    CHECK(kAll.size() == 198 && parse(kAll, h), "full reply: 198 bytes, understood");
    CHECK(near(h.energy.kwh_in, 16350.45, 0.01) && near(h.energy.kwh_out, 15906.67, 0.01), "16350.45 / 15906.67 kWh");
    CHECK(near(h.energy.ah_in, 47769.4) && near(h.energy.ah_out, 47780.2), "47769.4 / 47780.2 Ah");
    CHECK(h.energy.kwh_in_steps == 0x085D5FAC, "raw energy counter");
    CHECK(h.contactor_hv == 11392 && h.contactor_ccs == 57, "contactors 11392 / 57");
    CHECK(near(h.share_regen, 15.5, 0.001) && near(h.share_ac, 81.4, 0.001) && near(h.share_ccs, 3.2, 0.001),
          "energy from recuperation 15.5 %, AC 81.4 %, CCS 3.2 %");
    CHECK(near(h.hours_ac, 5861.4, 0.001) && near(h.hours_dc, 16.7, 0.001), "charged 5861.4 h AC, 16.7 h DC");
    CHECK(h.has_mode && h.mode == 4 && h.has_precise, "the other values are still found");

    float c = -1;
    CHECK(near(VWeGolfBmsCycles(15906.67f, 35.8f), 444.3, 0.001) && VWeGolfBmsCycles(15906.67f, 0) == 0,
          "444.3 cycles of 35.8 kWh; none without a capacity");
    CHECK(VWeGolfBmsConsumption(h.energy.kwh_out, h.share_regen, 79595, c) && near(c, 16.9, 0.001),
          "average 16.9 kWh/100 km at 79595 km");
    CHECK(!VWeGolfBmsConsumption(-1, 15.5f, 79595, c) && !VWeGolfBmsConsumption(15906, -1, 79595, c) &&
              !VWeGolfBmsConsumption(15906, 15.5f, 0, c) && !VWeGolfBmsConsumption(15906, 15.5f, 1045874, c),
          "no average without the energy, the share or the odometer (1045874 = no value)");

    parse(kNoPrecise + k74cf, h);
    CHECK(near(h.share_ac, 81.4, 0.001) && h.energy.kwh_in < 0 && h.contactor_hv < 0 && h.hours_ac < 0,
          "DIDs left out of the reply: no value, the rest is used");
    CHECK(parse(kAll.substr(0, kAll.size() - 1), h) && h.hours_ac < 0 && h.share_regen > 0,
          "cut off inside 74D0: only that one is missing");
    CHECK(parse(kNoPrecise + hex("12 34 56") + k1e32, h) && h.energy.kwh_in < 0, "unknown DID: stops there");

    parse(kNoPrecise + hex("1E 32") + std::string(16, (char)0xFF) + hex("74 CE") + std::string(13, (char)0xFF) +
              hex("74 CF") + std::string(33, (char)0xFF) + hex("74 D0") + std::string(29, (char)0xFF), h);
    CHECK(h.energy.kwh_in < 0 && h.energy.kwh_out < 0 && h.energy.ah_in < 0 && h.energy.ah_out < 0, "1E32 FF: no values");
    CHECK(h.contactor_hv < 0 && h.contactor_ccs < 0 && h.share_regen < 0 && h.share_ac < 0 && h.share_ccs < 0 &&
              h.hours_ac < 0 && h.hours_dc < 0, "74CE / 74CF / 74D0 FF: no values");
    parse(kNoPrecise + hex("1E 32 7F FF FF FF 80 00 00 00 7F FF FF FF 80 00 00 00"), h);
    CHECK(h.energy.kwh_in < 0 && h.energy.kwh_out < 0 && h.energy.ah_in < 0 && h.energy.ah_out < 0,
          "largest / smallest number: no values");
    parse(kNoPrecise + hex("1E 32 00 00 00 00 01 90 66 17 08 5D 5F AC 00 00 00 00"), h);
    CHECK(h.energy.ah_in < 0 && h.energy.ah_out < 0 && h.energy.kwh_out < 0 && near(h.energy.kwh_in, 16350.45, 0.01),
          "zero or wrong sign: dropped one by one");
    std::string no_ccs = k74cf;
    for (int i = 0; i < 4; i++) no_ccs[2 + 29 + i] = (char)0xFF;
    parse(kNoPrecise + no_ccs, h);
    CHECK(near(h.share_regen, 16.0, 0.001) && near(h.share_ac, 84.0, 0.001) && h.share_ccs < 0,
          "no CCS counter: the other shares without it");
    std::string no_ac = k74cf;
    for (int i = 0; i < 4; i++) no_ac[2 + 21 + i] = (char)0xFF;
    parse(kNoPrecise + no_ac, h);
    CHECK(h.share_regen < 0 && h.share_ac < 0 && h.share_ccs < 0, "no AC counter: no shares (they would be wrong)");
    parse(kNoPrecise + hex("74 CF") + std::string(33, 0), h);
    CHECK(h.share_regen < 0, "no energy at all: no shares");
}

static void test_counters_apply() {
    printf("\ntest_counters_apply\n");
    auto status = [](Rig& r) {
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        return w.out;
    };
    auto num = [](const char* name) { return g_metrics.numbers.count(name) ? g_metrics.numbers[name] : -999; };
    {
        Rig r;
        CHECK(num("xvg.b.cycles") == -999 && num("xvg.b.contactor.hv") == -999 &&
                  num("xvg.b.energy.share.ac") == -999, "undefined until read");
        CHECK(status(r).find("Counters:        not read yet") != std::string::npos, "status: not read yet");
        g_metrics.numbers["ms_v_pos_odometer"] = 79595;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kAll);
        CHECK(near(num("ms_v_bat_energy_recd_total"), 16350.45) && near(num("ms_v_bat_energy_used_total"), 15906.67) &&
                  near(num("ms_v_bat_coulomb_recd_total"), 47769.4) && near(num("ms_v_bat_coulomb_used_total"), 47780.2),
              "v.b.energy / coulomb totals, all positive");
        CHECK(near(num("xvg.b.cycles"), 444.3, 0.01) && near(num("xvg.b.consumption.avg"), 16.9, 0.01),
              "444.3 cycles, 16.9 kWh/100 km");
        CHECK(near(num("xvg.b.energy.share.regen"), 15.5, 0.01) && near(num("xvg.b.energy.share.ac"), 81.4, 0.01) &&
                  near(num("xvg.b.energy.share.ccs"), 3.2, 0.01), "shares");
        CHECK(near(num("xvg.b.time.charged.ac"), 5861.4, 0.01) && near(num("xvg.b.time.charged.dc"), 16.7, 0.01) &&
                  num("xvg.b.contactor.hv") == 11392 && num("xvg.b.contactor.ccs") == 57, "hours and contactors");
        CHECK(near(num("ms_v_bat_cac"), 98.5) && near(num("xvg.b.soh.vw"), 88.7), "battery health as before");
        CHECK(status(r).find("Counters:        16350 kWh in, 15907 kWh out, 444 cycles") != std::string::npos,
              "status line");

        // Later read without the counters: the values stay.
        r.unplug();
        vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(near(num("xvg.b.energy.share.ac"), 81.4, 0.01) && near(num("xvg.b.cycles"), 444.3, 0.01) &&
                  status(r).find("Last read failed") == std::string::npos,
              "a reply without the counters is no failure and changes none of them");
    }
    {
        Rig r;  // no odometer yet
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kAll);
        CHECK(num("xvg.b.consumption.avg") == -999 && near(num("xvg.b.cycles"), 444.3, 0.01),
              "odometer not known: no average consumption");
    }
    {
        Rig r("");  // variant unknown and a capacity that proves nothing
        std::string worn = kAll;
        worn[0] = 0x1C;  // 72.90 Ah
        worn[1] = 0x7A;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(worn);
        CHECK(num("xvg.b.cycles") == -999 && near(num("ms_v_bat_energy_used_total"), 15906.67),
              "battery variant unknown: no cycles");
        CHECK(status(r).find("Counters:        16350 kWh in, 15907 kWh out\n") != std::string::npos, "status without them");
        MyConfig.SetParamValue("xvg", "variant", "300");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        r.sec(&kChgOn, 2);
        CHECK(near(num("xvg.b.cycles"), 444.3, 0.01), "variant set later: cycles follow");
    }
}

static void test_health_implausible() {
    printf("\ntest_health_implausible\n");
    Rig r("");  // variant unknown: an implausible read must not prove a 300
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    std::string fill = kNoPrecise;
    fill[0] = (char)0xFF;
    fill[1] = (char)0xFF;
    r.answer(fill);
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Last read failed: implausible capacity (pack 655.35 Ah)") != std::string::npos,
          "FF FF: read failed, implausible");
    CHECK(g_metrics.numbers.count("ms_v_bat_cac") == 0 && g_metrics.numbers.count("ms_v_bat_soh") == 0 &&
          g_metrics.vectors.count("xvg.b.c.cap") == 0, "... no values set");
    CHECK(cfg("variant.detected").empty() && g_metrics.numbers["xvg.b.variant"] == 0,
          "... and not taken as proof of a 300");
    CHECK(cfg("health.last").empty(), "... and not counted as a read for the 12 h rule");
}

static void test_health_timeout() {
    printf("\ntest_health_timeout\n");
    {
        Rig r;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        auto q = r.request();
        CHECK(q != nullptr, "request queued");
        r.sec(&kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 - 2);
        CHECK(r.v->test_health_inflight(), "no result yet: still in flight");
        r.sec(&kChgOn, 3);
        CHECK(!r.v->test_health_inflight() && r.request() == nullptr && q->done,
              "30 s without a result: removed from the poller (its fail callback ran)");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        CHECK(w.out.find("Last read failed: no result within 30 s") != std::string::npos, "failure named");
        r.sec(&kChgOn, VWEGOLF_HEALTH_RETRY_SECS);
        CHECK(r.requests() == 2, "retried 10 min later (not stuck)");
    }
    {
        Rig r;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.base()->m_test_poll_requests.clear();  // the poller lost it: no callback will ever come
        r.sec(&kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 1);
        CHECK(!r.v->test_health_inflight(), "lost request: given up after 30 s");
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        CHECK(w.out.find("Reading") != std::string::npos, "a new read can be requested again");
    }
}

static void test_health_late_reply() {
    printf("\ntest_health_late_reply\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    auto old = r.request();
    r.base()->m_test_remove_fails = true;  // the poller is busy: the timeout can't remove the request
    r.sec(&kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 1);
    CHECK(!r.v->test_health_inflight() && r.request() == old, "timed out, but the request is still in the poller");
    r.base()->m_test_remove_fails = false;
    r.sec(&kChgOn, VWEGOLF_HEALTH_RETRY_SECS);
    auto retry = r.request();
    CHECK(r.requests() == 2 && retry != old, "retry queued");
    old->Succeed(kNoPrecise);  // the old request answers late
    r.sec(&kChgOn);
    CHECK(g_metrics.numbers.count("ms_v_bat_cac") == 0 && r.v->test_health_inflight(),
          "late reply of the given-up request ignored; the retry is still in flight");
    r.answer(kNoPrecise);
    CHECK(near(g_metrics.numbers["ms_v_bat_cac"], 98.5), "the retry's own reply is applied");
}

static void test_health_unload() {
    printf("\ntest_health_unload\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    auto q = r.request();
    CHECK(q != nullptr && !q->done, "request in flight");
    delete r.v;  // vehicle unload
    r.v = nullptr;
    CHECK(q->done, "vehicle unload removed the request (its callbacks ran while the vehicle still existed)");
    MyPcpApp.devices.clear();
}

static void test_health_auto_read() {
    printf("\ntest_health_auto_read\n");
    Rig r;
    CHECK(r.base()->m_test_septime == 1, "multi-frame replies at 1 ms separation");
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS - 3);
    CHECK(r.request() == nullptr && r.requests() == 0, "CHARGING just under 5 min: no read yet");
    r.sec(&kChgOn, 3);
    auto q = r.request();
    CHECK(q != nullptr && r.requests() == 1, "CHARGING 5 min: one request queued");
    CHECK(q && q->txid == 0x7E5 && q->rxid == 0x7ED && q->type == 0x22 && q->pid == 0x74CB &&
          q->request == hex("51 E0 74 48 1E 32 74 CE 74 CF 74 D0 74 BE") && q->pollbus == 1 && q->retry_fail == 0,
          "request: BMS 0x7E5 -> 0x7ED, 22 74CB 51E0 7448 1E32 74CE 74CF 74D0 74BE, can1, no poller retries");
    r.sec(&kChgOn, 5);
    CHECK(r.requests() == 1, "nothing more while it is in flight");

    r.answer(kNoPrecise);
    CHECK(near(g_metrics.numbers["ms_v_bat_cac"], 98.5), "v.b.cac 98.50 Ah");
    CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 88.7), "xvg.b.soh.vw 88.7 %");
    CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 88.7), "v.b.soh = the estimate");
    CHECK(g_metrics.strings["xvg.b.soh.source"] == "estimate (74CB)", "source: estimate (74CB)");
    const auto& cap = g_metrics.vectors["xvg.b.c.cap"];
    const auto& csoh = g_metrics.vectors["xvg.b.c.soh"];
    CHECK(cap.size() == 88 && near(cap[8], 98.4) && near(cap[49], 101.4), "xvg.b.c.cap: 88 cell groups in Ah");
    CHECK(csoh.size() == 88 && near(csoh[49], 91.4), "xvg.b.c.soh: 88 values, 101.4 / 111 = 91.4 %");
    CHECK(g_metrics.numbers.count("xvg.b.soh.precise") == 0, "no precise value (51E0 FF FE)");
    CHECK(cfg("health.last") == std::to_string((unsigned long)vwegolf_test_wall_time),
          "time of the read stored (config xvg health.last)");
    CHECK(cfg("variant.detected") == "300 capacity", "98.5 Ah > 80 Ah: 300 proven by capacity");

    r.charge(3600);
    CHECK(r.requests() == 1, "same charge session: no second read");

    // A slow charge lasting more than 12 h: still one read per session, and the status does not call it failed.
    r.sec(&kChgOn, VWEGOLF_HEALTH_INTERVAL_S);
    CHECK(r.requests() == 1, "same session after 12 h: still no second read");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Next health read: next charge session (one read per charge session)") != std::string::npos,
          "status after a successful read in a long session: not 'attempts failed'");
}

static void test_health_interval() {
    printf("\ntest_health_interval\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kNoPrecise);
    r.unplug();
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS + 60);
    CHECK(r.requests() == 1, "new charge session within 12 h: no read");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    CHECK(r.requests() == 2, "12 h later: read again");
    r.answer(kNoPrecise);

    // Across a module restart: the time of the last read comes from the config.
    delete r.v;
    g_metrics = MetricStore{};
    r.v = new OvmsVehicleVWeGolf();
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS + 60);
    CHECK(r.requests() == 0, "after a restart within 12 h: no read");
}

static void test_health_session_rules() {
    printf("\ntest_health_session_rules\n");
    {
        Rig r;
        r.sec(&kKl15On, VWEGOLF_STATE_ENTRY_SECS + 900);
        CHECK(r.v->test_car_state() == VWEGOLF_ON && r.requests() == 0, "15 min ON (driving): no automatic read");
    }
    {
        Rig r;
        r.charge(200);
        r.unplug();
        r.charge(200);
        CHECK(r.requests() == 0, "a break in charging restarts the 5 min");
        r.sec(&kChgOn, 100);
        CHECK(r.requests() == 1, "5 min without a break: read");
    }
    {
        Rig r;
        vwegolf_test_wall_time = 1000;  // after a power loss, clock not set yet
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS + 120);
        CHECK(r.requests() == 0, "clock not set: the automatic read waits");
        vwegolf_test_wall_time = kWall;
        r.sec(&kChgOn);
        CHECK(r.requests() == 1, "clock set: read");
    }
    {
        Rig r;
        r.base()->m_test_poll_request_count = 0;
        MyConfig.SetParamValue("xvg", "obd.enable", "no");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS + 60);
        CHECK(r.requests() == 0, "obd.enable no: no read");
    }
}

static void test_health_failure_retry() {
    printf("\ntest_health_failure_retry\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.fail(0x31);
    CHECK(g_metrics.numbers.count("ms_v_bat_cac") == 0, "negative response: no values");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Last read failed: negative response 0x31") != std::string::npos, "status names the failure");
    CHECK(w.out.find("Next health read: retry in 10 min") != std::string::npos, "status: retry in 10 min");
    r.sec(&kChgOn, VWEGOLF_HEALTH_RETRY_SECS - 2);
    CHECK(r.requests() == 1, "no retry before 10 min");
    r.sec(&kChgOn, 2);
    CHECK(r.requests() == 2, "retried once 10 min later");
    r.fail(POLLSINGLE_TIMEOUT);
    r.sec(&kChgOn, 3 * VWEGOLF_HEALTH_RETRY_SECS);
    CHECK(r.requests() == 2, "second failure: no more attempts this session");
    OvmsWriter w1;
    r.v->test_obd_status_cmd(&w1);
    CHECK(w1.out.find("Next health read: next charge session") != std::string::npos,
          "status: next charge session (not 'after 5 min of charging')");

    r.unplug();
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    CHECK(r.requests() == 3, "next charge session: tried again (no success in 12 h)");
    r.answer(hex("26 7A 00 58 A6 A6"));
    OvmsWriter w2;
    r.v->test_obd_status_cmd(&w2);
    CHECK(w2.out.find("reply not understood (6 bytes)") != std::string::npos, "short reply: not understood");
    CHECK(g_metrics.numbers.count("ms_v_bat_cac") == 0, "... and no values");
}

static void test_health_gate_cancel() {
    printf("\ntest_health_gate_cancel\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    CHECK(r.request() != nullptr, "request queued");
    r.sec(&kChgOn, 2, false);  // no gateway frame for 2 s: the gate closes
    CHECK(r.request() == nullptr && !r.v->test_health_inflight(), "gate closed: request cancelled");
    r.sec(&kChgOn);
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Last read failed: interrupted: no gateway frame") != std::string::npos,
          "failure: interrupted, with the gate's reason");
}

static void test_health_paused() {
    printf("\ntest_health_paused\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS - 5);
    r.v->test_obd_pause_cmd(nullptr);
    r.sec(&kChgOn, 10);  // the automatic read becomes due during the pause
    CHECK(r.requests() == 0 && r.v->test_health_want() != 0, "paused: the due read waits, nothing sent");
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Battery health:  waiting (paused (xvg obd pause))") != std::string::npos,
          "status: waiting, with the reason (not 'reading')");
    OvmsWriter w2;
    r.v->test_obd_read_cmd(&w2);
    CHECK(w2.out.find("Not read: paused (xvg obd resume)") != std::string::npos,
          "command: refused with the pause as the reason (not 'already in progress')");
    r.v->test_obd_resume_cmd(nullptr);
    r.sec(&kChgOn, 90);  // can1 restarts, settles, requests resume
    CHECK(r.requests() == 1, "after the resume, still charging: the waiting read goes out");
}

static void test_health_command() {
    printf("\ntest_health_command\n");
    {
        Rig r;
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        CHECK(w.out.find("Not read: the car is asleep (to wake it: xvg obd read wake)") != std::string::npos, "car off, no wake: refused");
        CHECK(r.v->test_health_want() == 0, "... nothing requested");
    }
    {
        Rig r;
        r.sec(&kKl15On, VWEGOLF_STATE_ENTRY_SECS + 4);
        CHECK(r.can1.start_count == 0, "car ON: can1 off until a read is asked for");
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        CHECK(w.out.find("Reading") != std::string::npos, "car ON: accepted");
        r.sec(&kKl15On, 5);  // can1 start, settle, gate
        CHECK(r.requests() == 1, "request queued");
        OvmsWriter w2;
        r.v->test_obd_read_cmd(&w2);
        CHECK(w2.out.find("already in progress") != std::string::npos, "second command while in flight: refused");
        auto q = r.request();
        r.base()->m_test_poll_requests.erase("!v.xvg.health");
        q->Succeed(kNoPrecise);
        r.sec(&kKl15On);
        CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 88.7), "values set");
        CHECK(!cfg("health.last").empty(), "a read by command counts for the 12 h rule");
        r.sec(nullptr, 15);  // KCAN asleep, car off
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS + 60);
        CHECK(r.requests() == 1, "charging within 12 h of the command: no automatic read");
    }
    {
        Rig r;
        MyConfig.SetParamValue("xvg", "obd.enable", "no");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        OvmsWriter w;
        r.v->test_obd_read_cmd(&w);
        CHECK(w.out.find("disabled") != std::string::npos, "obd.enable no: refused");
    }
}

static void test_health_precise() {
    printf("\ntest_health_precise\n");
    char date[16];
    {
        Rig r;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        const time_t when = vwegolf_test_wall_time;
        struct tm tm;
        localtime_r(&when, &tm);
        strftime(date, sizeof(date), "%Y-%m-%d", &tm);
        r.answer(kPrecise);
        CHECK(near(g_metrics.numbers["xvg.b.soh.precise"], 93.7), "xvg.b.soh.precise 93.7 %");
        CHECK(g_metrics.strings["xvg.b.soh.precise.date"] == date, "xvg.b.soh.precise.date = day of the read");
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7), "v.b.soh = the precise value");
        CHECK(g_metrics.strings["xvg.b.soh.source"] == std::string("precise (51E0), ") + date, "source: precise");
        CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 88.7), "estimate still shown on its own");
        CHECK(cfg("soh.precise") == std::string("93.7 ") + date, "precise value + date stored");
    }
    {
        // Restart: the precise value comes back from the config before any read; a later read without one
        // (the BMS dropped it) keeps it.
        Rig r("300 VIN", true);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7) &&
              g_metrics.strings["xvg.b.soh.source"] == std::string("precise (51E0), ") + date,
              "after a restart: v.b.soh = the stored precise value");
        vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7), "next read without a precise value: kept");
    }
    {
        Rig r;
        vwegolf_test_wall_time = 1000;  // no clock: manual read
        r.sec(&kKl15On, VWEGOLF_STATE_ENTRY_SECS + 4);
        r.v->test_obd_read_cmd(nullptr);
        r.sec(&kKl15On, 5);
        auto q = r.request();
        r.base()->m_test_poll_requests.erase("!v.xvg.health");
        if (q) q->Succeed(kPrecise);
        r.sec(&kKl15On);
        CHECK(g_metrics.strings["xvg.b.soh.precise.date"] == "unknown", "no clock: precise value dated unknown");
        CHECK(cfg("health.last").empty(), "no clock: time of the read not stored");
    }
    MyConfig = OvmsConfig{};
}

static void test_health_precise_age() {
    printf("\ntest_health_precise_age\n");
    {
        Rig r;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7), "fresh precise value: used for v.b.soh");
        vwegolf_test_wall_time += 150 * 24 * 3600;  // 5 months later
        r.unplug();
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7), "5 months old: still used");
        vwegolf_test_wall_time += 40 * 24 * 3600;  // 6.3 months after the measurement
        r.unplug();
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 88.7), "older than 6 months: v.b.soh = the estimate");
        CHECK(g_metrics.strings["xvg.b.soh.source"].find("estimate (74CB); precise from ") == 0 &&
              g_metrics.strings["xvg.b.soh.source"].find("older than 6 months") != std::string::npos,
              "source says why");
        CHECK(near(g_metrics.numbers["xvg.b.soh.precise"], 93.7), "the precise value stays visible");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        CHECK(w.out.find("older than 6 months: v.b.soh uses the estimate") != std::string::npos, "status says so");
        r.unplug();
        vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7), "a new precise reading takes over again");
    }
    {
        // Stored without a date (read before the clock was set): counts as old.
        MyConfig = OvmsConfig{};
        MyConfig.SetParamValue("xvg", "soh.precise", "95.0 unknown");
        Rig r("300 VIN", true);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 95.0), "no estimate yet: the undated precise value is shown");
        CHECK(g_metrics.strings["xvg.b.soh.source"] == "precise (51E0), date unknown",
              "source: date unknown (not 'older than 6 months')");
        OvmsWriter w1;
        r.v->test_obd_status_cmd(&w1);
        CHECK(w1.out.find("Precise SOH:     95.0 % (date unknown, still used for v.b.soh (no estimate yet))") !=
              std::string::npos, "status: date unknown, still used");
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 88.7), "undated precise value: the estimate wins");
        CHECK(g_metrics.strings["xvg.b.soh.source"] == "estimate (74CB); precise value without a date",
              "source: precise value without a date");
        OvmsWriter w2;
        r.v->test_obd_status_cmd(&w2);
        CHECK(w2.out.find("Precise SOH:     95.0 % (date unknown: v.b.soh uses the estimate)") != std::string::npos,
              "status: date unknown, estimate used");
    }
    {
        // Old precise value and no estimate (variant unknown): it is still used, and the texts say so.
        MyConfig = OvmsConfig{};
        MyConfig.SetParamValue("xvg", "soh.precise", "93.7 2025-01-01");
        Rig r("", true);
        CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 93.7) &&
              g_metrics.strings["xvg.b.soh.source"] == "precise (51E0), 2025-01-01, older than 6 months",
              "old precise value, no estimate: still v.b.soh");
        OvmsWriter w;
        r.v->test_obd_status_cmd(&w);
        CHECK(w.out.find("(2025-01-01, older than 6 months, still used for v.b.soh (no estimate yet))") !=
              std::string::npos, "status: still used (not 'v.b.soh uses the estimate')");
    }
    MyConfig = OvmsConfig{};
}

// The VIN as the three 0x6B4 frames; the next Ticker1 evaluates it.
static void feed_vin(Rig& r, const char* vin) {
    CAN_frame_t f{};
    f.MsgID = 0x6B4;
    f.FIR.B.DLC = 8;
    f.data.u8[0] = 0;
    for (int i = 0; i < 3; i++) f.data.u8[5 + i] = (uint8_t)vin[i];
    r.v->IncomingFrameCan3(&f);
    f.data.u8[0] = 1;
    for (int i = 0; i < 7; i++) f.data.u8[1 + i] = (uint8_t)vin[3 + i];
    r.v->IncomingFrameCan3(&f);
    f.data.u8[0] = 2;
    for (int i = 0; i < 7; i++) f.data.u8[1 + i] = (uint8_t)vin[10 + i];
    r.v->IncomingFrameCan3(&f);
    r.sec(&kChgOn);
}

static void test_health_car_change() {
    printf("\ntest_health_car_change\n");
    {
        // Values stored before this check existed (no car.id): kept, and taken as this car's.
        MyConfig = OvmsConfig{};
        MyConfig.SetParamValue("xvg", "soh.precise", "93.7 2025-12-01");
        MyConfig.SetParamValue("xvg", "health.last", "1764900000");
        Rig r("300 capacity", true);
        feed_vin(r, "WVWPR7AU0LW900001");
        CHECK(cfg("car.id") == "900001", "first VIN: last 6 characters stored (config xvg car.id)");
        CHECK(cfg("variant.detected") == "300 capacity" && cfg("soh.precise") == "93.7 2025-12-01" &&
              cfg("health.last") == "1764900000", "first VIN: existing values kept");
    }
    {
        // Same car after a restart: nothing changes.
        Rig r("300 capacity", true);
        feed_vin(r, "WVWPR7AU0LW900001");
        CHECK(cfg("soh.precise") == "93.7 2025-12-01" && near(g_metrics.numbers["ms_v_bat_soh"], 93.7),
              "same VIN: values kept");
    }
    {
        // Module moved to a 190 (VIN PP7AU, another serial): the old car's values go, user settings stay.
        MyConfig.SetParamValue("xvg", "variant", "auto");
        Rig r("300 capacity", true);
        feed_vin(r, "WVWPP7AU0FW912345");
        CHECK(cfg("car.id") == "912345", "different VIN: the new car is stored");
        CHECK(cfg("soh.precise").empty() && cfg("health.last").empty(), "the old car's precise SOH and read time cleared");
        CHECK(g_metrics.numbers["xvg.b.variant"] == 190 && g_metrics.strings["xvg.b.variant.source"] == "VIN" &&
              cfg("variant.detected") == "190 VIN", "the old car's capacity proof cleared: 190 from the VIN");
        CHECK(g_metrics.numbers.count("xvg.b.soh.precise") == 0 && g_metrics.numbers.count("ms_v_bat_soh") == 0,
              "no SOH from the old car shown");
        CHECK(cfg("obd.enable") == "yes" && cfg("variant") == "auto", "user settings kept");
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        CHECK(r.requests() == 1, "the new car is read without waiting for the old car's 12 h");
    }
    MyConfig = OvmsConfig{};
}

static void test_health_restart_variant() {
    printf("\ntest_health_restart_variant\n");
    Rig r;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kNoPrecise);
    CHECK(near(g_metrics.numbers["ms_v_bat_soh"], 88.7), "300: 98.5 / 111 = 88.7 %");

    // Restart (persistent metrics like v.b.cac survive) with the variant set to 190 meanwhile.
    delete r.v;
    MyConfig.SetParamValue("xvg", "variant", "190");
    r.v = new OvmsVehicleVWeGolf();
    CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 131.3) && near(g_metrics.numbers["ms_v_bat_soh"], 131.3),
          "after the restart: recomputed from v.b.cac with the current variant (98.5 / 75)");

    // Restart with no variant known at all: no estimate.
    delete r.v;
    MyConfig.SetParamValue("xvg", "variant", "auto");
    MyConfig.DeleteInstance("xvg", "variant.detected");
    r.v = new OvmsVehicleVWeGolf();
    CHECK(g_metrics.numbers.count("xvg.b.soh.vw") == 0 && g_metrics.numbers.count("ms_v_bat_soh") == 0 &&
          g_metrics.strings["xvg.b.soh.source"] == "none (battery variant unknown)",
          "variant unknown after the restart: no estimate");
}

static void test_health_variant() {
    printf("\ntest_health_variant\n");
    {
        Rig r("");  // variant unknown
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        std::string low = kNoPrecise;
        low[0] = 0x1D;  // 0x1D7A = 75.46 Ah: proves nothing
        r.answer(low);
        CHECK(near(g_metrics.numbers["ms_v_bat_cac"], 75.46), "variant unknown: v.b.cac set");
        CHECK(g_metrics.numbers.count("xvg.b.soh.vw") == 0 && g_metrics.vectors.count("xvg.b.c.soh") == 0 &&
              g_metrics.numbers.count("ms_v_bat_soh") == 0, "... no SOH values");
        CHECK(g_metrics.vectors["xvg.b.c.cap"].size() == 88, "... cell capacities in Ah still set");
        CHECK(g_metrics.strings["xvg.b.soh.source"] == "none (battery variant unknown)", "source says why");
        MyConfig.SetParamValue("xvg", "variant", "190");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 100.6) && near(g_metrics.numbers["ms_v_bat_soh"], 100.6),
              "variant set to 190 later: SOH from the last read (75.46 / 75)");
    }
    {
        Rig r("190 VIN model year");
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(g_metrics.numbers["xvg.b.variant"] == 300 && g_metrics.strings["xvg.b.variant.source"] == "capacity",
              "98.5 Ah on a car taken for a 190: 300 (capacity)");
        CHECK(near(g_metrics.numbers["xvg.b.soh.vw"], 88.7), "SOH against 111 Ah");
        MyConfig.SetParamValue("xvg", "variant", "190");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        CHECK(g_metrics.numbers["xvg.b.variant"] == 190, "an explicit setting still wins");
    }
    {
        // Set to 190 by hand, then a read of 98.5 Ah: the setting wins, with a warning in the log.
        Rig r("");
        MyConfig.SetParamValue("xvg", "variant", "190");
        OvmsConfigParam p{"xvg"};
        r.v->ConfigChanged(&p);
        r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
        r.answer(kNoPrecise);
        CHECK(g_metrics.numbers["xvg.b.variant"] == 190 && near(g_metrics.numbers["ms_v_bat_soh"], 131.3),
              "explicit 190 kept (warning logged: the setting contradicts 98.5 Ah)");
    }
    MyConfig = OvmsConfig{};
}

// 74BE reply of a real 300: parked 2282.97 days, 543.53 full (23.8 %), 0 empty, cold 396.27, hot 26.28.
static const std::string k74be = hex(
    "74 BE 06 08 30 "
    "00 00 00 00 00 00 00 00 00 00 28 F0 00 00 00 00 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 08 33 3D 00 02 04 52 00 02 09 A8 00 14 E9 72 "
    "00 00 00 00 00 01 3C 1C 00 38 E9 FF 00 54 4B DD 00 6C E0 80 00 ED C7 E3 "
    "00 00 00 00 00 00 6C 59 00 2C 48 F1 00 D4 89 C8 02 B8 4D DB 00 F8 A8 53 "
    "00 00 00 00 00 02 9A 3C 00 54 71 4D 01 06 63 88 02 B8 5A F0 00 CC B5 26 "
    "00 00 00 00 00 00 38 07 00 02 B3 40 00 05 F6 FC 00 15 3E E6 00 04 84 1F "
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 ");

static void test_parked_decoder() {
    printf("\ntest_parked_decoder\n");
    VWeGolfBmsHealth h;
    CHECK(k74be.size() == 197 && parse(kAll + k74be, h) && h.parked.has && h.parked.valid, "reply with 74BE last");
    const VWeGolfBmsParked& p = h.parked;
    CHECK(near(p.total, 2282.97, 0.001) && near(p.full, 543.53, 0.001) && near(p.full_share, 23.8, 0.001) &&
              p.empty == 0 && near(p.cold, 396.27, 0.001) && near(p.hot, 26.28, 0.001),
          "2282.97 days, full 543.53 (23.8 %), empty 0, cold 396.27, hot 26.28");
    CHECK(near(p.days[2], 10480 / 86400.0, 0.0001) && near(p.days[22], 528.16, 0.001) && p.days[47] == 0,
          "counters in days: temperature band 0 / charge level 2, band 3 / level 4");
    CHECK(near(h.energy.kwh_in, 16350.45, 0.01) && near(h.hours_ac, 5861.4, 0.001), "the other DIDs as before");

    CHECK(parse(kAll, h) && !h.parked.has, "without 74BE: nothing");
    std::string s = kAll + k74be;
    s[kAll.size() + 2] = 5;
    CHECK(parse(s, h) && h.parked.has && !h.parked.valid &&
              std::string(h.parked.why) == "5 x 8 bands, 48 counters; 6 x 8 / 48 expected" &&
              near(h.energy.kwh_in, 16350.45, 0.01), "other band count: not used, the rest is");
    s = kAll + k74be;
    s[kAll.size() + 4] = 0x2F;
    CHECK(parse(s, h) && !h.parked.valid &&
              std::string(h.parked.why) == "6 x 8 bands, 47 counters; 6 x 8 / 48 expected",
          "other counter count: not used, named");
    CHECK(parse(kAll + k74be.substr(0, 100), h) && !h.parked.valid &&
              std::string(h.parked.why) == "cut off (98 of 195 bytes)" && near(h.hours_ac, 5861.4, 0.001), "cut off");
    s = kAll + k74be;
    for (int i = 0; i < 4; i++) s[kAll.size() + 5 + 16 * 4 + i] = (char)0xFF;
    CHECK(parse(s, h) && !h.parked.valid && std::string(h.parked.why) == "fill pattern in counter 17",
          "fill pattern in one counter: not used");
    s = kAll + k74be;
    for (int i = 0; i < 4; i++) s[kAll.size() + 5 + 16 * 4 + i] = (char)(i < 3 ? 0xFF : 0xFE);
    CHECK(parse(s, h) && !h.parked.valid && std::string(h.parked.why) == "fill pattern in counter 17",
          "FF FF FF FE: fill pattern too");
    s[kAll.size() + 5 + 16 * 4 + 3] = (char)0xFD;
    CHECK(parse(s, h) && !h.parked.valid && std::string(h.parked.why) == "implausible counter 17 (49710 days)",
          "FF FF FF FD: implausible (over 30 years)");
    for (const char* fill : {"7F FF FF FF", "80 00 00 00"}) {
        const std::string f = hex(fill);
        s = kAll + k74be;
        s.replace(kAll.size() + 5 + 16 * 4, 4, f);
        CHECK(parse(s, h) && !h.parked.valid && std::string(h.parked.why).rfind("implausible counter 17", 0) == 0,
              "fill pattern 7F FF FF FF / 80 00 00 00: not used");
    }
    s = kAll + hex("74 BE 06 08 30") + std::string(192, '\0');
    s.replace(kAll.size() + 5 + 16 * 4, 4, hex("38 64 09 00"));  // 946080000 s = 30 years: still a value
    CHECK(parse(s, h) && h.parked.valid && near(h.parked.total, 10950, 0.001), "one counter of 30 years: a value");
    s.replace(kAll.size() + 5 + 15 * 4, 4, hex("00 00 00 01"));  // + 1 s elsewhere: the total is over 30 years
    CHECK(parse(s, h) && !h.parked.valid && std::string(h.parked.why) == "implausible total (10950 days)",
          "total over 30 years: not used");
    VWeGolfBmsParked z;
    const std::string zero = hex("06 08 30") + std::string(192, '\0');
    CHECK(!VWeGolfBmsParseParked((const uint8_t*)zero.data(), zero.size(), z) && std::string(z.why) == "all counters 0",
          "all zero: not used");
}

static void test_parked_apply() {
    printf("\ntest_parked_apply\n");
    Rig r;
    auto status = [](Rig& rig) {
        OvmsWriter w;
        rig.v->test_obd_status_cmd(&w);
        return w.out;
    };
    auto num = [](const char* n) { return g_metrics.numbers.count(n) ? g_metrics.numbers[n] : -999.0; };
    CHECK(num("xvg.b.time.parked") == -999 && status(r).find("Parked:          not read since the module started") !=
                                                  std::string::npos, "undefined until read");
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    auto q = r.request();
    CHECK(q && q->request == hex("51 E0 74 48 1E 32 74 CE 74 CF 74 D0 74 BE"),
          "74BE last in the battery health request");
    r.answer(kAll + k74be);
    CHECK(near(num("xvg.b.time.parked"), 2282.97, 0.001) && near(num("xvg.b.time.parked.full"), 543.53, 0.001) &&
              near(num("xvg.b.time.parked.full.share"), 23.8, 0.001) && num("xvg.b.time.parked.empty") == 0 &&
              near(num("xvg.b.time.parked.cold"), 396.27, 0.001) && near(num("xvg.b.time.parked.hot"), 26.28, 0.001),
          "metrics");
    const auto& state = g_metrics.vectors["xvg.b.time.parked.state"];
    CHECK(state.size() == 48 && near(state[22], 528.16, 0.001) && state[2] == 0.12f, "48 counters in days, 2 decimals");
    CHECK(status(r).find("Parked:          2283.0 days, full 543.5 (23.8 %), empty 0.0, cold 396.3, hot 26.3, read 0 "
                         "min ago\n") != std::string::npos, "status line");

    // A 74BE that can't be used: the parked values stay, the battery health is still used.
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    std::string bad = kAll + k74be;
    bad[kAll.size() + 3] = 9;
    std::string worn = bad;
    worn[0] = 0x26;
    worn[1] = 0x66;  // 98.30 Ah
    r.answer(worn);
    CHECK(near(num("ms_v_bat_cac"), 98.30, 0.001) && near(num("xvg.b.time.parked"), 2282.97, 0.001) &&
              status(r).find("Last parked-time read failed: 6 x 9 bands, 48 counters; 6 x 8 / 48 expected") !=
                  std::string::npos,
          "bad 74BE: battery health used, parked values kept, status says why");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kAll);
    CHECK(near(num("xvg.b.time.parked"), 2282.97, 0.001) &&
              status(r).find("Last parked-time read failed") != std::string::npos, "reply without 74BE: no change");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kAll + hex("74 BE 06 08 30") + std::string(192, '\0'));
    CHECK(status(r).find("Last parked-time read failed: all counters 0") != std::string::npos &&
              near(num("xvg.b.time.parked"), 2282.97, 0.001), "all zero (BMS not ready?): not used, values kept");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    std::string reset = kAll + hex("74 BE 06 08 30") + std::string(192, '\0');
    reset.replace(kAll.size() + 5 + 22 * 4, 4, hex("00 01 51 80"));  // one day, charge-level band 4
    r.answer(reset);
    CHECK(near(num("xvg.b.time.parked"), 1.0, 0.001) && num("xvg.b.time.parked.full.share") == 0 &&
              status(r).find("Last parked-time read failed") == std::string::npos,
          "lower total (reset BMS): used (logged), error gone");
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kAll + k74be);
    CHECK(near(num("xvg.b.time.parked.full.share"), 23.8, 0.001), "share back");

    // Implausible battery health: nothing of the reply is used, the parked time neither.
    r.unplug();
    vwegolf_test_wall_time += VWEGOLF_HEALTH_INTERVAL_S;
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    std::string zero = kAll + k74be;
    zero[0] = 0;
    zero[1] = 0;
    zero[kAll.size() + 5 + 22 * 4] = 0x7F;  // band 3 / level 4 much larger
    r.answer(zero);
    CHECK(near(num("xvg.b.time.parked"), 2282.97, 0.001), "implausible battery health: parked time not used either");
}

static void test_health_status() {
    printf("\ntest_health_status\n");
    Rig r;
    OvmsWriter w;
    r.v->test_obd_status_cmd(&w);
    CHECK(w.out.find("Battery health:  not read since the module started") != std::string::npos &&
          w.out.find("Precise SOH:     no value read yet") != std::string::npos &&
          w.out.find("Next health read: after 5 min of charging") != std::string::npos, "status before a read");
    r.charge(VWEGOLF_HEALTH_CHARGING_SECS);
    r.answer(kNoPrecise);
    OvmsWriter w2;
    r.v->test_obd_status_cmd(&w2);
    CHECK(w2.out.find("Battery health:  98.50 Ah, SOH 88.7 % (estimate), read 0 min ago") != std::string::npos,
          "status after a read");
    CHECK(w2.out.find("Next health read: when charging, in 12 h 0 min at the earliest") != std::string::npos,
          "next read in ~12 h");
}

void test_health_all() {
    test_health_decoder();
    test_counters_decoder();
    test_counters_apply();
    test_health_auto_read();
    test_health_interval();
    test_health_session_rules();
    test_health_failure_retry();
    test_health_implausible();
    test_health_timeout();
    test_health_late_reply();
    test_health_unload();
    test_health_gate_cancel();
    test_health_paused();
    test_health_command();
    test_health_precise();
    test_health_precise_age();
    test_health_car_change();
    test_health_restart_variant();
    test_health_variant();
    test_health_status();
    test_parked_decoder();
    test_parked_apply();
}
