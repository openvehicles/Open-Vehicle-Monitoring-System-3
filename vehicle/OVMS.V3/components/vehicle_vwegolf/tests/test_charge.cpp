// test_charge.cpp — AC charging values: the decoders (egolf/charger.*) with replies from a real car, and the polling
// in vehicle_vwegolf_obd.cpp: requests only during AC charging, v.c.* on the mains side while readings come in and on
// the battery side otherwise, efficiency, temperatures, energy sums, silent control units, DC charging, and that the
// charger's replies do not count as another tester.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "../src/egolf/charger.h"

#include <algorithm>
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

static const CAN_frame_t kChgOn   = frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
static const CAN_frame_t kChgOff  = frame(0x594, {0x00, 0x00, 0x20, 0x03, 0x00, 0x00, 0x10, 0x0D});
static const CAN_frame_t kPack5A  = frame(0x191, {0x00, 0x40, 0x80, 0x5D, 0x05, 0x00, 0x00, 0x00});  // 343.25 V, 5 A in
static const CAN_frame_t kModeAc  = frame(0x17332510, {0x49, 0x51, 0x12, 0x4B}, true);  // ChargeState: AC, running
static const CAN_frame_t kModeDc  = frame(0x17332510, {0x49, 0x51, 0x22, 0x4B}, true);  // ChargeState: DC, running
static const CAN_frame_t kModeCond   = frame(0x17332510, {0x49, 0x51, 0x32, 0x4B}, true);  // conditioning only
static const CAN_frame_t kModeAcCond = frame(0x17332510, {0x49, 0x51, 0x42, 0x4B}, true);  // AC + conditioning
static const CAN_frame_t kModeDcCond = frame(0x17332510, {0x49, 0x51, 0x52, 0x4B}, true);  // DC + conditioning
static const CAN_frame_t kModeOff = frame(0x17332510, {0x49, 0x51, 0x01, 0x4B}, true);  // ChargeState: off, idle
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);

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

// Replies of the car, after the response id and the first DID.
static const std::string kCharger = hex("49 00 FE 41 FC 00 F0 00 00 01 FE 15 E2 49");  // 240 V, 7.3 A, 33 °C
static const std::string kPack    = hex("05 5D 1E 3D 08 0E 74 48 04");                 // 343.25 V, 4.5 A, mode 4
static const std::string kChgMgr  = hex("01 01 1D DA 03 3F 02 98 02 96");              // AC, 11.4 / 11.2 °C

static bool near(double a, double b, double eps = 0.005) { return fabs(a - b) < eps; }
static bool charger(const std::string& s, VWeGolfChargerReading& r) {
    return VWeGolfParseCharger((const uint8_t*)s.data(), s.size(), r);
}
static double num(const char* name) { return g_metrics.numbers.count(name) ? g_metrics.numbers[name] : -999; }
static bool defined(const char* name) { return g_metrics.numbers.count(name) != 0; }

// ---------------------------------------------------------------------------
// Decoders
// ---------------------------------------------------------------------------

static void test_charge_decode_charger() {
    printf("\ntest_charge_decode_charger\n");
    VWeGolfChargerReading r;
    CHECK(charger(kCharger, r) && r.ac_valid, "single phase, one stage: understood");
    CHECK(near(r.voltage, 240) && near(r.current, 7.3) && near(r.power_kw, 1.752), "240 V x 7.3 A = 1.752 kW");
    CHECK(near(r.u1, 240) && r.u2 == 0 && near(r.i1, 7.3) && r.i2 == 0, "phase 2 not connected, stage 2 idle");
    CHECK(r.has_coolant && near(r.coolant, 33), "coolant 33 °C");

    CHECK(charger(hex("94 94 FE 41 FC 00 ED 00 00 01 FE"), r) && r.ac_valid, "single phase, both stages: understood");
    CHECK(near(r.voltage, 237) && near(r.current, 29.6) && near(r.power_kw, 7.015),
          "stage 2 uses phase 1's voltage: 237 V x 29.6 A = 7.0 kW, not half of it");
    CHECK(!r.has_coolant, "no 15E2 in the reply: no coolant temperature");

    charger(hex("00 37 FE 41 FC 00 F4 00 00 01 FE"), r);
    CHECK(near(r.current, 5.5) && near(r.power_kw, 1.342), "only stage 2 runs, on phase 1: 244 V x 5.5 A");

    charger(hex("A0 9E FE 41 FC 00 E6 00 E8 01 FE"), r);
    CHECK(near(r.voltage, 231) && near(r.current, 31.8) && near(r.power_kw, 7.3456),
          "two phases: mean voltage, sum of the currents, each stage with its own phase");

    charger(hex("49 00 FE 41 FC 00 F0 01 FF 01 FE"), r);
    CHECK(r.ac_valid && near(r.voltage, 240) && r.u2 == 0, "voltage 511 = no value: phase not connected");
    charger(hex("49 FE FE 41 FC 00 F0 00 00 01 FE"), r);
    CHECK(r.ac_valid && near(r.current, 7.3), "current 0xFE = stage not present");

    CHECK(charger(hex("49 00 FE 41 FC 00 00 00 00 01 FE"), r) && !r.ac_valid, "no mains voltage at all: not plausible");
    CHECK(charger(hex("49 00 FE 41 FC 01 90 00 00 01 FE"), r) && !r.ac_valid, "400 V: not plausible");
    CHECK(charger(hex("FF FF FF 41 FC FF FF FF FF FF FF 15 E2 FF"), r) && !r.ac_valid && !r.has_coolant,
          "fill pattern: no values");
    CHECK(!charger(hex("49 00 FE"), r), "no voltage in the reply: not understood");
    CHECK(!charger(hex("49 00"), r) && !VWeGolfParseCharger(nullptr, 0, r), "short / empty reply: not understood");
}

static void test_charge_decode_others() {
    printf("\ntest_charge_decode_others\n");
    VWeGolfPackReading p;
    CHECK(VWeGolfParsePack((const uint8_t*)kPack.data(), kPack.size(), p) && p.valid, "pack: understood");
    CHECK(near(p.voltage, 343.25) && near(p.current, 4.5) && near(p.power_kw, 1.5446), "343.25 V x 4.5 A = 1.545 kW");
    CHECK(p.has_mode && p.mode == 4, "BMS mode 4");
    std::string s = hex("05 5D 1E 3D 07 F9");
    VWeGolfParsePack((const uint8_t*)s.data(), s.size(), p);
    CHECK(p.valid && near(p.current, -0.75) && !p.has_mode, "discharging: -0.75 A, no mode in the reply");
    s = hex("FF FF 1E 3D FF FF 74 48 04");
    CHECK(VWeGolfParsePack((const uint8_t*)s.data(), s.size(), p) && !p.valid && p.has_mode,
          "fill pattern: not plausible, the mode still counts");
    s = hex("05 5D");
    CHECK(!VWeGolfParsePack((const uint8_t*)s.data(), s.size(), p), "no current in the reply: not understood");

    VWeGolfChgMgrReading m;
    CHECK(VWeGolfParseChgMgr((const uint8_t*)kChgMgr.data(), kChgMgr.size(), m) && m.mode == 1, "charge mode 1 = AC");
    CHECK(m.has_temp_ac && near(m.temp_ac, 11.4, 0.01) && m.has_temp_dc && near(m.temp_dc, 11.2, 0.01),
          "sockets 11.4 / 11.2 °C");
    s = hex("04 00 1D DA 03 3F FF FE FF FE");
    VWeGolfParseChgMgr((const uint8_t*)s.data(), s.size(), m);
    CHECK(m.mode == VWEGOLF_CHGMGR_MODE_DC && !m.has_temp_ac && !m.has_temp_dc, "DC, temperatures without a value");

    float e = -1;
    CHECK(VWeGolfChargeEfficiency(1.5446f, 1.752f, e) && near(e, 88.2, 0.01), "1.545 / 1.752 kW = 88.2 %");
    CHECK(!VWeGolfChargeEfficiency(0.3f, 0.49f, e), "below 0.5 kW: no value");
    CHECK(!VWeGolfChargeEfficiency(1.8f, 1.7f, e), "above 100 %: no value");
    CHECK(!VWeGolfChargeEfficiency(-0.2f, 1.7f, e), "battery discharging: no value");
}

// ---------------------------------------------------------------------------
// Polling
// ---------------------------------------------------------------------------

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    std::string charger_reply = kCharger, pack_reply = kPack, mgr_reply = kChgMgr;  // "" = no reply
    std::vector<uint32_t> sent;        // request ids sent so far
    const OvmsPoller::poll_pid_t* list_seen = nullptr;
    int sets_seen = 0;
    uint32_t next_poll = 0;
    int round = 0;
    bool gateway = true;
    // The BMS's energy counter (1E32): runs with the real battery power, whatever the single readings show.
    double counter_kwh = 16439.5771;
    double counter_kw = 1.5446;        // kPack
    bool counter_answers = true;

    explicit Rig(bool enable = true, bool keep_metrics = false) {
        if (!keep_metrics) g_metrics = MetricStore{};
        g_tick_count = 100000;
        MyConfig = OvmsConfig{};
        MyEvents = OvmsEvents{};
        MyPollers = OvmsPollers{};
        if (enable) MyConfig.SetParamValue("xvg", "obd.enable", "yes");
        MyConfig.SetParamValue("xvg", "variant.detected", "300 VIN");
        MyPcpApp.devices.clear();
        MyPcpApp.devices["can1"] = &can1;
        v = new OvmsVehicleVWeGolf();
    }
    ~Rig() {
        delete v;
        MyPcpApp.devices.clear();
    }
    OvmsVehicle* base() { return static_cast<OvmsVehicle*>(v); }
    const OvmsPoller::poll_pid_t* list() { return base()->m_test_poll_list; }
    int entries() {
        int n = 0;
        while (list() && list()[n].txmoduleid != 0) n++;
        return n;
    }
    bool polls(uint32_t tx) {
        for (int i = 0; i < entries(); i++)
            if (list()[i].txmoduleid == tx) return true;
        return false;
    }
    int count(uint32_t tx) const {
        int n = 0;
        for (uint32_t s : sent) n += s == tx;
        return n;
    }
    void kcan(const CAN_frame_t& f) { CAN_frame_t c = f; v->IncomingFrameCan3(&c); }
    void fcan(const CAN_frame_t& f) { CAN_frame_t c = f; v->IncomingFrameCan2(&c); }
    void can1_rx(const CAN_frame_t& f) { CAN_frame_t c = f; v->IncomingFrameCan1(&c); }

    static std::string counter_data(double kwh_in) {
        const uint32_t v[4] = {26385423, (uint32_t)-26393811, (uint32_t)(kwh_in * VWEGOLF_BMS_STEPS_PER_KWH),
                               (uint32_t)-137285192};  // 48033.2 / 48048.5 Ah, 15994.9 kWh out
        std::string s;
        for (uint32_t x : v)
            for (int shift = 24; shift >= 0; shift -= 8) s.push_back((char)(x >> shift));
        return s;
    }
    void counter_reply() { reply(0x1E32, 0x7ED, counter_data(counter_kwh)); }

    // The reply data in frames, as the poller hands it over: 3 bytes in the first frame, then 7 per frame.
    void reply(uint16_t pid, uint32_t rx, const std::string& data) {
        size_t pos = 0;
        uint16_t n = 0;
        while (pos < data.size()) {
            const size_t len = std::min(data.size() - pos, (size_t)(n == 0 && data.size() > 4 ? 3 : 7));
            can1_rx(frame(rx, {0x21}));  // the frame itself is also seen by IncomingFrameCan1
            OvmsPoller::poll_job_t job;
            job.type = 0x22;
            job.pid = pid;
            job.mlframe = n++;
            job.mlremain = (uint16_t)(data.size() - pos - len);
            v->IncomingPollReply(job, (uint8_t*)data.data() + pos, (uint8_t)len);
            pos += len;
        }
    }
    // The poller: a new list sends every entry at once, then each at its interval.
    void poll_round() {
        if (base()->m_test_poll_list_sets != sets_seen) {
            sets_seen = base()->m_test_poll_list_sets;
            next_poll = g_tick_count;
            round = 0;
        }
        if (!list() || (int32_t)(g_tick_count - next_poll) < 0) return;
        next_poll = g_tick_count + 60000;
        const int secs = 60 * round++;  // since the list was installed
        for (int i = 0; i < entries(); i++) {
            const OvmsPoller::poll_pid_t e = list()[i];
            const int interval = e.polltime[v->test_car_state()];
            if (interval == 0 || secs % interval != 0) continue;
            sent.push_back(e.txmoduleid);
            OvmsPoller::poll_job_t job;
            job.type = e.type;
            job.pid = e.pid;
            v->IncomingPollTxCallback(job, true);
            if (e.pid == 0x7448) reply(0x7448, 0x7ED, hex("04"));
            if (e.pid == 0x1E3B) reply(0x1E3B, 0x7ED, pack_reply);
            if (e.pid == 0x1E32 && counter_answers) counter_reply();
            if (e.pid == 0x41FB) reply(0x41FB, 0x7AE, charger_reply);
            if (e.pid == 0x1DD6) reply(0x1DD6, 0x7CF, mgr_reply);
        }
    }
    // n seconds: 0x594, 0x191, the gateway frame while can1 runs, Ticker1, one poll round.
    void sec(int n = 1, const CAN_frame_t& chg = kChgOn) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            if (chg.data.u8[1] == 0xF0) counter_kwh += counter_kw / 3600;  // charging
            fcan(kPack5A);
            kcan(chg);
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) can1_rx(kGateway);
            base()->Ticker1(1);
            if (base()->m_can1) {
                v->PollerStateTicker(base()->m_can1);
                poll_round();
            }
        }
    }
    // Plug in; the first readings arrive ~36 s later (30 s car state entry, can1 settle, gate).
    void charge(int secs, const CAN_frame_t& mode = kModeAc) {
        sec(2, kChgOff);
        kcan(mode);
        sec(secs);
    }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
};
}  // namespace

static void test_charge_mains_values() {
    printf("\ntest_charge_mains_values\n");
    Rig r;
    r.charge(20);
    CHECK(near(num("ms_v_charge_current"), 5) && near(num("ms_v_charge_voltage"), 343.25), "start: battery side");
    CHECK(g_metrics.strings["xvg.c.source"] == "pack", "source pack");
    CHECK(r.status().find("Mains:           no current reading") != std::string::npos, "status: no reading yet");
    r.sec(20);
    CHECK(r.entries() == 4, "four requests in the list");
    if (r.entries() != 4) return;  // the checks below read it
    const OvmsPoller::poll_pid_t* p = r.list();
    CHECK(p[0].txmoduleid == 0x7E5 && p[0].pid == 0x1E3B && p[0].args.datalen == 4 && p[0].args.data[0] == 0x1E &&
              p[0].args.data[1] == 0x3D && p[0].args.data[2] == 0x74 && p[0].args.data[3] == 0x48,
          "BMS first: 22 1E3B 1E3D 7448");
    CHECK(p[1].txmoduleid == 0x744 && p[1].rxmoduleid == 0x7AE && p[1].pid == 0x41FB && p[1].args.datalen == 4 &&
              p[1].args.data[0] == 0x41 && p[1].args.data[1] == 0xFC && p[1].args.data[2] == 0x15 &&
              p[1].args.data[3] == 0xE2,
          "charger: 22 41FB 41FC 15E2");
    CHECK(p[2].txmoduleid == 0x765 && p[2].rxmoduleid == 0x7CF && p[2].pid == 0x1DD6 && p[2].args.datalen == 2 &&
              p[2].args.data[0] == 0x1D && p[2].args.data[1] == 0xDA,
          "charge manager: 22 1DD6 1DDA");
    CHECK(p[1].polltime[2] == 60 && p[1].polltime[0] == 0 && p[1].polltime[1] == 0 && p[1].polltime[3] == 0,
          "charger only while charging, every 60 s");
    CHECK(p[3].txmoduleid == 0x7E5 && p[3].rxmoduleid == 0x7ED && p[3].pid == 0x1E32 && p[3].args.datalen == 0 &&
              p[3].polltime[2] == 60 && p[3].polltime[3] == 0,
          "energy counter: 22 1E32, every 60 s while charging");

    CHECK(near(num("ms_v_charge_voltage"), 240) && near(num("ms_v_charge_current"), 7.3) &&
              near(num("ms_v_charge_power"), 1.752),
          "v.c.* on the mains side, 0x191 / 0x594 do not overwrite it");
    CHECK(near(num("ms_v_bat_current"), -5), "v.b.current stays on 0x191");
    CHECK(g_metrics.strings["xvg.c.source"] == "mains", "source mains");
    CHECK(near(num("ms_v_charge_efficiency"), 88.2), "efficiency 88.2 %");
    CHECK(near(num("ms_v_charge_temp"), 33) && near(num("xvg.c.temp.socket.ac"), 11.4, 0.01) &&
              near(num("xvg.c.temp.socket.dc"), 11.2, 0.01),
          "coolant and socket temperatures");
    CHECK(near(num("xvg.c.ac.u1"), 240) && near(num("xvg.c.ac.i1"), 7.3) && num("xvg.c.ac.u2") == 0 &&
              near(num("xvg.c.ac.p"), 1.752),
          "xvg.c.ac.*");
    CHECK(num("xvg.b.bms.mode") == 4, "BMS mode from the combined request");
    const std::string st = r.status();
    CHECK(st.find("Mains:           240 V, 7.3 A, 1.75 kW, efficiency 88.2 %") != std::string::npos, "status line");
    CHECK(st.find("Pause:           none") != std::string::npos, "the replies are no other tester");

    r.sec(120);
    CHECK(r.count(0x744) == 3 && r.count(0x7E5) == 6 && r.count(0x765) == 3, "one request each per minute");

    r.kcan(kModeOff);
    r.sec(1, kChgOff);
    CHECK(num("ms_v_charge_current") == 0 && num("ms_v_charge_power") == 0 && num("xvg.c.ac.p") == 0, "end: zero");
    CHECK(g_metrics.strings["xvg.c.source"].empty() && !defined("ms_v_charge_efficiency"), "no source, no efficiency");
    r.reply(0x41FB, 0x7AE, kCharger);
    CHECK(num("ms_v_charge_current") == 0 && g_metrics.strings["xvg.c.source"].empty(), "late reply changes nothing");
    CHECK(r.status().find("Mains:           not charging") != std::string::npos, "status: not charging");
}

static void test_charge_fallback() {
    printf("\ntest_charge_fallback\n");
    Rig r;
    r.charge(40);
    CHECK(near(num("ms_v_charge_current"), 7.3), "mains side");
    const std::string ok = r.charger_reply;
    r.charger_reply = "";
    r.sec(70);  // one reading missed
    r.charger_reply = ok;
    CHECK(near(num("ms_v_charge_current"), 7.3) && g_metrics.strings["xvg.c.source"] == "mains",
          "one missed reading: still the mains side");
    r.sec(60);
    r.v->test_obd_pause_cmd();
    r.sec(90);
    CHECK(near(num("ms_v_charge_current"), 7.3), "paused, last reading not too old: mains side");
    r.sec(70);
    CHECK(near(num("ms_v_charge_current"), 5) && near(num("ms_v_charge_voltage"), 343.25) &&
              near(num("ms_v_charge_power"), 1.716, 0.001),
          "no reading for 150 s: battery side");
    CHECK(g_metrics.strings["xvg.c.source"] == "pack" && !defined("ms_v_charge_efficiency"), "source pack, no efficiency");
    r.v->test_obd_resume_cmd();
    r.sec(10);
    CHECK(near(num("ms_v_charge_current"), 7.3) && g_metrics.strings["xvg.c.source"] == "mains", "resumed: mains side");
    CHECK(defined("ms_v_charge_efficiency"), "... with an efficiency");

    r.pack_reply = "";
    r.sec(60);
    CHECK(near(num("ms_v_charge_current"), 7.3) && !defined("ms_v_charge_efficiency"),
          "BMS did not answer in this round: no efficiency from its last reading");
    r.pack_reply = kPack;

    r.charger_reply = hex("49 00 FE 41 FC 00 00 00 00 01 FE 15 E2 49");  // no mains voltage
    r.sec(250);
    CHECK(near(num("ms_v_charge_current"), 5), "implausible readings are not used");
    CHECK(r.v->test_charge_silent() == 0, "... but the charger answers, so it is still asked");
}

static void test_charge_energy() {
    printf("\ntest_charge_energy\n");
    Rig r;
    g_metrics.numbers["ms_v_charge_kwh_grid"] = 3;  // an earlier charge, kept by the metrics
    g_metrics.numbers["ms_v_charge_kwh"] = 2;
    g_metrics.numbers["ms_v_charge_kwh_grid_total"] = 1000;
    r.charge(5);
    CHECK(num("ms_v_charge_kwh") == 0, "a new charge starts at zero");
    CHECK(!defined("ms_v_charge_kwh_grid"), "mains energy undefined until the first reading");
    CHECK(near(num("ms_v_charge_kwh_grid_total"), 1000), "total kept");
    r.sec(3595);
    r.sec(1, kChgOff);
    CHECK(near(num("ms_v_charge_kwh_grid"), 1.752, 0.003), "1 h at 1.752 kW: 1.752 kWh from the mains");
    CHECK(near(num("ms_v_charge_kwh"), 1.546, 0.004), "1.545 kWh into the battery (the BMS's 4.5 A, not 5 A)");
    CHECK(near(num("ms_v_charge_kwh_grid_total"), 1001.752, 0.003), "total 1001.75 kWh");
    r.sec(30, kChgOff);
    CHECK(near(num("ms_v_charge_kwh_grid"), 1.752, 0.003), "kept after the charge");

    r.charge(1800);
    CHECK(near(num("ms_v_charge_kwh_grid"), 0.876, 0.03), "next charge from zero");
    CHECK(near(num("ms_v_charge_kwh_grid_total"), 1001.752 + num("ms_v_charge_kwh_grid"), 0.003), "total goes on");

    // Another tester for 10 minutes: the mains part is missing, the battery part comes from 0x191 meanwhile.
    const double grid = num("ms_v_charge_kwh_grid"), batt = num("ms_v_charge_kwh");
    r.v->test_obd_pause_cmd();
    r.sec(600);
    CHECK(near(num("ms_v_charge_kwh_grid"), grid, 0.0001), "paused: no mains energy counted");
    CHECK(near(num("ms_v_charge_kwh") - batt, 1.716 / 6, 0.03), "battery energy goes on with 0x191");
}

static void test_charge_energy_counter() {
    printf("\ntest_charge_energy_counter\n");
    {
        // The load changes between the readings (climate on): the battery gets less than the readings show.
        Rig r;
        r.charge(45);
        const double start = num("ms_v_charge_kwh"), counter = r.counter_kwh;
        r.counter_kw = 1.0;
        r.sec(1800);
        CHECK(near(num("ms_v_charge_kwh") - start, r.counter_kwh - counter, 0.03),
              "energy follows the BMS's counter, not the single power readings");
        CHECK(near(num("ms_v_bat_energy_recd_total"), r.counter_kwh, 0.03) &&
                  near(num("ms_v_bat_energy_used_total"), 15994.9, 0.1) &&
                  near(num("ms_v_bat_coulomb_recd_total"), 48033.2, 0.1) &&
                  near(num("ms_v_bat_coulomb_used_total"), 48048.5, 0.1),
              "the totals are kept up to date");
        const double before = num("ms_v_charge_kwh");
        r.sec(60);
        CHECK(near(num("ms_v_charge_kwh") - before, 1.0 / 60, 0.0005), "one minute at 1.0 kW");
        r.counter_kw = 0;  // the car takes more than it gets: the "in" counter stands still
        r.sec(60);
        const double still = num("ms_v_charge_kwh");
        r.sec(120);
        CHECK(near(num("ms_v_charge_kwh"), still, 0.0001), "counter stands still: nothing added");
        r.counter_answers = false;
        r.sec(90);
        CHECK(near(num("ms_v_charge_kwh"), still, 0.0001),
              "one counter reading missed: waits for the next one, no power readings added meanwhile");
    }
    {
        // Requests paused for 10 minutes: 0x191 (1.716 kW) stands in, the next reading corrects it.
        Rig r;
        r.charge(45);
        const double start = num("ms_v_charge_kwh"), counter = r.counter_kwh;
        r.counter_kw = 1.0;
        r.sec(120);
        r.v->test_obd_pause_cmd();
        r.sec(100);
        const double held = num("ms_v_charge_kwh");
        r.sec(80);
        CHECK(num("ms_v_charge_kwh") > held + 0.05, "counter too old: 0x191 takes over, also for the time since it");
        r.sec(420);
        CHECK(num("ms_v_charge_kwh") - start > (r.counter_kwh - counter) + 0.08, "0x191 alone is too high here");
        r.v->test_obd_resume_cmd();
        r.sec(20);
        CHECK(near(num("ms_v_charge_kwh") - start, r.counter_kwh - counter, 0.03), "the next reading corrects it");
    }
    {
        // A jump of the counter is no energy.
        Rig r;
        r.charge(100);
        const double before = num("ms_v_charge_kwh");
        r.counter_kwh = 100;
        r.sec(60);
        CHECK(near(num("ms_v_charge_kwh") - before, 1.5446 / 60, 0.005), "counter jumps back: estimate for that minute");
        r.counter_kwh = 20000;
        r.sec(60);
        CHECK(near(num("ms_v_charge_kwh") - before, 1.5446 / 30, 0.005), "counter jumps ahead: the same");
        r.sec(60);
        CHECK(near(num("ms_v_charge_kwh") - before, 1.5446 / 20, 0.005), "then it counts again");
    }
    {
        // No usable counter: the BMS's current is the next best.
        Rig r;
        r.counter_answers = false;
        r.charge(3600);
        r.sec(1, kChgOff);
        CHECK(near(num("ms_v_charge_kwh"), 1.546, 0.004), "no counter: the BMS's power readings");
        int asked = 0;
        for (int i = 0; i < r.entries(); i++) asked += r.list()[i].pid == 0x1E32;
        CHECK(asked == 0, "... and it is not asked again in this charge");
    }
    {
        // Fast DC charging with a power far from the 0x191 frames of this test.
        Rig r;
        r.counter_kw = 38;
        r.charge(45, kModeDc);
        const double start = num("ms_v_charge_kwh"), counter = r.counter_kwh;
        r.sec(1200);
        CHECK(near(num("ms_v_charge_kwh") - start, r.counter_kwh - counter, 0.7), "DC charging at 38 kW counted");
    }
    {
        // Charge end: the time since the last reading is added, a late reply changes only the totals.
        Rig r;
        r.charge(45);
        const double start = num("ms_v_charge_kwh"), counter = r.counter_kwh;
        r.counter_kw = 6.6;
        r.sec(640);
        r.sec(1, kChgOff);
        const double end = num("ms_v_charge_kwh");
        CHECK(near(end - start, r.counter_kwh - counter, 0.02), "up to the end of the charge");
        r.counter_kwh += 1;
        r.counter_reply();
        CHECK(num("ms_v_charge_kwh") == end && near(num("ms_v_bat_energy_recd_total"), r.counter_kwh, 0.01),
              "late reply: totals only");
        r.counter_kwh += 0.5;  // recuperation while driving
        r.sec(900, kChgOff);
        r.charge(60);
        CHECK(num("ms_v_charge_kwh") < 0.12, "the next charge starts from zero, not from the last reading");
    }
}

static void test_charge_totals_two_readers() {
    printf("\ntest_charge_totals_two_readers\n");
    Rig r;
    r.charge(VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS + 2);
    auto it = r.base()->m_test_poll_requests.find("!v.xvg.health");
    CHECK(it != r.base()->m_test_poll_requests.end(), "battery health read during the charge");
    if (it == r.base()->m_test_poll_requests.end()) return;
    auto q = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
    r.base()->m_test_poll_requests.erase(it);
    const double total = num("ms_v_bat_energy_recd_total");
    const std::string older = hex("26 7A 00 58") + std::string(88, (char)0xA6) + hex("1E 32") + r.counter_data(16000);
    q->Succeed(older);
    r.sec();
    CHECK(near(num("ms_v_bat_cac"), 98.5), "its values are used");
    CHECK(num("ms_v_bat_energy_recd_total") >= total, "... but the totals never go back to its older reading");
}

static void test_charge_energy_restart() {
    printf("\ntest_charge_energy_restart\n");
    {
        Rig r;
        r.charge(600);
    }
    const double grid = num("ms_v_charge_kwh_grid"), total = num("ms_v_charge_kwh_grid_total");
    CHECK(grid > 0.25, "10 min of charging counted");
    CHECK(num("ms_v_charge_inprogress") == 1, "the charging flag is kept over the restart");
    Rig r(true, true);
    r.kcan(kModeAc);
    r.sec(5);
    CHECK(near(num("ms_v_charge_kwh_grid"), grid, 0.0001), "module restart during the charge: the sum is kept");
    r.sec(595);
    r.sec(1, kChgOff);
    CHECK(near(num("ms_v_charge_kwh_grid"), grid + 1.752 / 6, 0.002), "... and goes on from the first 0x594 frame");
    CHECK(near(num("ms_v_charge_kwh_grid_total") - total, num("ms_v_charge_kwh_grid") - grid, 0.001), "total too");
}

static void test_charge_dc() {
    printf("\ntest_charge_dc\n");
    {
        Rig r;
        r.charge(600, kModeDc);
        CHECK(r.entries() == 2 && r.list()[0].pid == 0x7448 && r.list()[1].pid == 0x1E32,
              "DC charging: only the BMS (mode, energy counter)");
        CHECK(r.count(0x744) == 0 && r.count(0x765) == 0, "no request to the charger units");
        CHECK(near(num("ms_v_charge_current"), 5) && g_metrics.strings["xvg.c.source"] == "pack", "battery side");
        CHECK(near(num("ms_v_charge_kwh"), 1.5446 / 6, 0.03) && !defined("ms_v_charge_kwh_grid"),
              "energy into the battery known, mains energy undefined (not 0)");
        CHECK(r.status().find("not available (DC charging)") != std::string::npos, "status: DC charging");
    }
    {
        Rig q;  // the BCU says AC, the charge manager DC
        q.mgr_reply = hex("04 00 1D DA 03 3F 02 98 02 96");
        q.charge(40);
        q.sec(2);
        CHECK(q.count(0x744) == 1 && q.list() == nullptr, "charge manager reports DC: list removed at once");
        q.sec(70);
        CHECK(q.entries() == 2 && q.list()[0].pid == 0x7448 && q.list()[1].pid == 0x1E32,
              "back to the BMS mode and its energy counter");
    }
}

static void test_charge_modes() {
    printf("\ntest_charge_modes\n");
    {
        Rig r;
        r.charge(40);
        r.kcan(kModeAcCond);
        r.sec(300);
        CHECK(r.entries() == 4 && r.count(0x744) == 6, "AC + conditioning: the charger is read on, without a gap");
        CHECK(g_metrics.strings["xvg.c.source"] == "mains" && near(num("ms_v_charge_current"), 7.3), "mains side");
    }
    {
        Rig r;
        r.charge(60, kModeDcCond);
        CHECK(r.entries() == 2 && r.count(0x744) == 0, "DC + conditioning: as DC");
        CHECK(r.status().find("not available (DC charging)") != std::string::npos, "status: DC charging");
    }
    {
        Rig r;
        r.charge(60, kModeCond);
        CHECK(r.entries() == 2 && r.count(0x744) == 0, "conditioning alone (from the battery): charger not read");
    }
}

static void test_charge_energy_disabled_later() {
    printf("\ntest_charge_energy_disabled_later\n");
    Rig r;
    r.charge(600);
    r.sec(5, kChgOff);
    const double total = num("ms_v_charge_kwh_grid_total");
    MyConfig.SetParamValue("xvg", "obd.enable", "no");
    OvmsConfigParam p{"xvg"};
    r.v->ConfigChanged(&p);
    r.sec(5, kChgOff);
    CHECK(defined("ms_v_charge_kwh") && defined("ms_v_charge_kwh_grid"), "diagnostics off: the last charge stays visible");
    r.charge(60);
    CHECK(!defined("ms_v_charge_kwh") && !defined("ms_v_charge_kwh_grid"), "next charge: its energy is not reported");
    CHECK(total > 0.25 && num("ms_v_charge_kwh_grid_total") == total, "total kept");
}

static void test_charge_silent_units() {
    printf("\ntest_charge_silent_units\n");
    {
        Rig r;
        r.charger_reply = "";
        r.charge(40);
        r.sec(125);
        CHECK(r.count(0x744) == 3, "charger asked 3 times without a reply");
        r.sec(300);
        CHECK(r.count(0x744) == 3 && !r.polls(0x744), "not asked again");
        CHECK(r.polls(0x7E5) && r.polls(0x765) && r.entries() == 3, "the others go on");
        CHECK(near(num("ms_v_charge_current"), 5) && g_metrics.strings["xvg.c.source"] == "pack", "battery side");
        CHECK(r.status().find("no reply from the charger") != std::string::npos, "status says why");
        r.kcan(kModeOff);
        r.sec(20, kChgOff);
        r.charger_reply = kCharger;
        r.charge(100);
        CHECK(r.polls(0x744) && near(num("ms_v_charge_current"), 7.3), "next charge: asked again");
    }
    {
        Rig q;
        q.pack_reply = "";
        q.charge(40);
        q.sec(300);
        CHECK(q.entries() == 4 && q.list()[0].pid == 0x7448, "BMS silent on the combined request: plain mode request");
        CHECK(near(num("ms_v_charge_current"), 7.3) && !defined("ms_v_charge_efficiency"), "mains side, no efficiency");
    }
}

static void test_charge_gating() {
    printf("\ntest_charge_gating\n");
    {
        Rig r(false);
        r.charge(300);
        CHECK(r.sent.empty() && r.can1.start_count == 0, "obd.enable off: nothing sent");
        CHECK(near(num("ms_v_charge_current"), 5) && near(num("ms_v_charge_power"), 1.716, 0.001), "v.c.* as before");
        CHECK(!defined("ms_v_charge_kwh") && !defined("ms_v_charge_kwh_grid"), "energy metrics stay undefined");
    }
    {
        Rig r;
        r.sec(2, kChgOff);
        r.sec(60);  // no ChargeState heard yet
        CHECK(r.entries() == 2 && r.count(0x744) == 0, "charge mode unknown: only the BMS");
        r.kcan(kModeAc);
        r.sec(1);
        CHECK(r.list() == nullptr, "mode AC: old list removed");
        r.sec(60);
        CHECK(r.entries() == 4 && near(num("ms_v_charge_current"), 7.3), "new list within a minute");
    }
    {
        Rig r;
        r.charge(40);
        r.can1_rx(frame(0x744, {0x03, 0x22, 0x41, 0xFB}));  // a request OVMS did not send
        r.sec(2);
        CHECK(r.list() == nullptr && r.status().find("another tester on can1") != std::string::npos,
              "a tester asking the charger pauses the requests");
    }
    {
        Rig r;
        r.charge(60, kModeDc);
        r.can1_rx(frame(0x7AE, {0x03, 0x62, 0x41, 0xFB}));
        r.sec(1);
        CHECK(r.status().find("another tester on can1") != std::string::npos,
              "a charger reply while OVMS does not ask it: another tester");
    }
}

// xvg obd.enable.alarm_armed = no: can1 is off while the car is locked, so the mains energy would miss that time.
static void test_charge_alarm_setting() {
    printf("\ntest_charge_alarm_setting\n");
    const CAN_frame_t unlocked = frame(0x583, {0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x43, 0x40});
    const CAN_frame_t armed    = frame(0x583, {0x00, 0x00, 0x0A, 0x00, 0x00, 0x08, 0x57, 0x80});
    Rig r;
    auto alarm_armed = [&r](const char* value) {
        MyConfig.SetParamValue("xvg", "obd.enable.alarm_armed", value);
        r.v->ConfigChanged(nullptr);
    };
    alarm_armed("no");
    g_metrics.numbers["ms_v_charge_kwh_grid_total"] = 1000;
    r.kcan(unlocked);
    r.charge(VWEGOLF_STATE_ENTRY_SECS + 120);
    CHECK(near(num("ms_v_charge_power"), 1.752, 0.003), "unlocked: mains power read");
    CHECK(!defined("ms_v_charge_kwh_grid"), "mains energy not counted");
    r.kcan(armed);
    r.sec(3600);
    r.sec(5, kChgOff);
    CHECK(!defined("ms_v_charge_kwh_grid") && near(num("ms_v_charge_kwh_grid_total"), 1000),
          "locked for the rest of the charge: still undefined, total unchanged");
    CHECK(num("ms_v_charge_kwh") > 1.5, "energy into the battery counted for the whole charge");

    r.kcan(unlocked);
    alarm_armed("yes");
    r.charge(VWEGOLF_STATE_ENTRY_SECS + 600);
    CHECK(num("ms_v_charge_kwh_grid") > 0.25, "setting yes, next charge: counted");
    alarm_armed("no");
    r.kcan(armed);
    r.sec(VWEGOLF_CHARGE_MAX_AGE_MS / 1000 + 10);  // the battery side takes over from the last counter reading
    CHECK(r.can1.m_mode == CAN_MODE_OFF && !defined("ms_v_charge_kwh_grid"),
          "changed to no while locked: cleared without a new mains reading");
    alarm_armed("yes");
    r.sec(300);
    CHECK(near(num("ms_v_charge_power"), 1.752, 0.003) && !defined("ms_v_charge_kwh_grid"),
          "back to yes: mains power read, the energy stays undefined in this charge");
    r.charge(VWEGOLF_STATE_ENTRY_SECS + 600);
    CHECK(num("ms_v_charge_kwh_grid") > 0.25, "next charge: counted again");
}

void test_charge_all() {
    test_charge_decode_charger();
    test_charge_decode_others();
    test_charge_mains_values();
    test_charge_fallback();
    test_charge_energy();
    test_charge_energy_counter();
    test_charge_totals_two_readers();
    test_charge_energy_restart();
    test_charge_dc();
    test_charge_modes();
    test_charge_energy_disabled_later();
    test_charge_silent_units();
    test_charge_gating();
    test_charge_alarm_setting();
}
