// `xvg obd ident [wake]`: the identification decoder and the command's read session (four control units, results,
// cut off, replies not taken for another tester).

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"
#include "../src/egolf/ident.h"
#include "bms_sim.hpp"
#include <cstdio>
#include <map>
#include <set>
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

static const CAN_frame_t kChgOn   = frame(0x594, {0x00, 0xF0, 0x21, 0xA3, 0x06, 0x34, 0x30, 0x0D});
static const CAN_frame_t kKcan    = frame(0x3C0, {0x00, 0x00, 0x00, 0x00});
static const CAN_frame_t kGateway = frame(VWEGOLF_OBD_GATEWAY_ID, {0x20, 0x10, 0, 0, 0, 0, 0, 0}, true);
static const size_t npos = std::string::npos;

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

// Replies as read from a car (data after the first DID F187); the BMS and the charger leave out F191 here.
static std::string Reply(const char* sw, const char* ver, const char* hw) {
    std::string r = sw;
    r += hex("F1 89");
    r += ver;
    if (hw) r += hex("F1 91") + hw;
    return r;
}
static const std::string kBms = Reply("5GE915225B ", "0400", nullptr);
static const std::string kChgMgr = Reply("5QE915022BP", "1100", "12E915022H ");
static const std::string kCharger = Reply("5QE915681N ", "1750", nullptr);
static const std::string kGw = Reply("3Q0907530AD", "6383", "3Q0907530D ");

static bool parse(const std::string& s, std::string& out) {
    return VWeGolfIdentParse((const uint8_t*)s.data(), s.size(), out);
}

static void test_ident_decoder() {
    printf("\ntest_ident_decoder\n");
    std::string more, out;
    CHECK(VWeGolfIdentRequest(more) == 0xF187 && more == hex("F1 89 F1 91"), "request: 22 F187 F189 F191");
    CHECK(parse(kChgMgr, out) && out == "5QE915022BP 1100, HW 12E915022H", "part, version, hardware");
    CHECK(parse(kBms, out) && out == "5GE915225B 0400", "hardware left out: not shown, trailing space trimmed");
    CHECK(parse(Reply("5GE915225B ", "0400.12", "5GE915225C"), out) && out == "5GE915225B 0400.12, HW 5GE915225C",
          "a longer version: no fixed length");
    CHECK(parse(std::string("5GE915225B") + std::string(3, '\0') + hex("F1 89") + " 04 " + hex("F1 91 00 00"), out) &&
              out == "5GE915225B 04", "spaces and zero bytes trimmed, an empty value left out");
    CHECK(parse(std::string("5GE91") + hex("0A 3F") + hex("F1 89") + "0400", out) &&
              out == "[35 47 45 39 31 0a 3f] 0400",
          "other than text: hex");
    CHECK(parse("5GE915225B", out) && out == "5GE915225B", "only the part number");
    CHECK(parse(hex("F1 89") + "0400", out) && out == "0400", "an empty first value");
    CHECK(!parse("", out) && out.empty(), "empty reply: not understood");
}

namespace {
struct Rig {
    canbus can1;
    OvmsVehicleVWeGolf* v = nullptr;
    std::map<std::string, std::string> replies = {{"!v.xvg.ident.bms", kBms},
                                                  {"!v.xvg.ident.chgmgr", kChgMgr},
                                                  {"!v.xvg.ident.charger", kCharger},
                                                  {"!v.xvg.ident.gateway", kGw}};
    std::set<std::string> silent;  // requests that get no reply
    bool gateway = true;
    BmsSim* sim = nullptr;         // answers the battery requests (history, insulation, cells) if set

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
    std::shared_ptr<OvmsPoller::OnceOffPoll> request(const std::string& name) {
        auto it = base()->m_test_poll_requests.find(name);
        if (it == base()->m_test_poll_requests.end()) return nullptr;
        return std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
    }
    void refuse(const std::string& name, int code) {
        auto q = request(name);
        base()->m_test_poll_requests.erase(name);
        if (q) q->Fail(code);
    }
    void sec(const CAN_frame_t* kcan, int n = 1) {
        for (int i = 0; i < n; i++) {
            g_tick_count += 1000;
            vwegolf_test_wall_time++;
            if (kcan) {
                CAN_frame_t f = *kcan;
                v->IncomingFrameCan3(&f);
            }
            if (gateway && base()->m_can1 && can1.m_mode == CAN_MODE_ACTIVE) {
                CAN_frame_t f = kGateway;
                v->IncomingFrameCan1(&f);
            }
            base()->Ticker1(1);
            if (base()->m_can1) v->PollerStateTicker(base()->m_can1);
            for (auto& r : replies) {
                auto q = request(r.first);
                if (!q || silent.count(r.first)) continue;
                base()->m_test_poll_requests.erase(r.first);
                q->Succeed(r.second);
            }
            if (sim) sim->answer(base());
        }
    }
    int sent(const char* name) { return base()->m_test_poll_request_names[name]; }
    std::string cmd(bool wake = false) {
        OvmsWriter w;
        v->test_obd_ident_cmd(&w, wake);
        return w.out;
    }
    std::string status() {
        OvmsWriter w;
        v->test_obd_status_cmd(&w);
        return w.out;
    }
};
}  // namespace

static void test_ident_command() {
    printf("\ntest_ident_command\n");
    {
        Rig r;
        r.sec(nullptr, 3);
        CHECK(r.cmd().find("Not read: the car is asleep (to wake it: xvg obd ident wake)") != npos &&
                  r.can1.start_count == 0, "asleep: refused with the hint, nothing sent");
        CHECK(r.status().find("Control units:   not read since the module started (xvg obd ident)") != npos,
              "status before a read");
    }
    {
        Rig r;
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        CHECK(r.cmd().find("Reading the control unit identification: result in a few seconds") != npos,
              "while charging: accepted");
        r.sec(&kChgOn, 12);
        CHECK(r.sent("!v.xvg.ident.bms") == 1 && r.sent("!v.xvg.ident.chgmgr") == 1 &&
                  r.sent("!v.xvg.ident.charger") == 1 && r.sent("!v.xvg.ident.gateway") == 1, "one request per unit");
        CHECK(r.sent("!v.xvg.health") == 0 && r.sent("!v.xvg.cells.00") == 0, "no battery requests");
        CHECK(r.v->test_read_phase() == 0 &&
                  r.status().find("Control units:   read 0 min ago\n"
                                  "  BMS (J840):            5GE915225B 0400\n"
                                  "  charge manager (J966): 5QE915022BP 1100, HW 12E915022H\n"
                                  "  charger (J1050):       5QE915681N 1750\n"
                                  "  gateway (J533):        3Q0907530AD 6383, HW 3Q0907530D\n") != npos,
              "status block");
        CHECK(r.status().find("Read (command):  last 0 min ago, ident, car charging: 4 of 4 control units "
                              "answered\n") != npos, "read line: kind and result");
        CAN_frame_t late = frame(VWEGOLF_GATEWAY_RX, {0x03, 0x7F, 0x22, 0x78});
        r.sec(&kChgOn, 10);
        r.v->IncomingFrameCan1(&late);
        r.sec(&kChgOn, 1);
        CHECK(r.status().find("Pause:           none") != npos, "a late reply 10 s after: not another tester");
        r.sec(&kChgOn, 120);
        CHECK(r.sent("!v.xvg.ident.bms") == 1, "nothing more afterwards");
        // A second run that sends nothing: no values of the first one.
        r.gateway = false;
        r.sec(&kChgOn, 3);  // send gate closed: no gateway frame
        r.cmd();
        r.sec(&kChgOn, VWEGOLF_READ_SEND_SECS + 2);
        CHECK(r.v->test_read_phase() == 0 && r.status().find("  BMS (J840):            not read\n") != npos &&
                  r.status().find("0 of 4 control units answered; 4 not read: not sent within") != npos,
              "nothing sent: all not read");
        r.gateway = true;
        r.sec(&kChgOn, VWEGOLF_IDENT_REPLY_MS / 1000 + 2);
        CHECK(r.sent("!v.xvg.ident.bms") == 1, "the requests not sent are dropped, not sent once the gate opens");
        // can1 keeps running while charging: a gateway reply long after the session is another tester again.
        CAN_frame_t f = frame(VWEGOLF_GATEWAY_RX, {0x03, 0x7F, 0x22, 0x78});
        r.v->IncomingFrameCan1(&f);
        r.sec(&kChgOn, 1);
        CHECK(r.status().find("Pause:           another tester on can1") != npos, "later: another tester again");
    }
}

static void test_ident_failures() {
    printf("\ntest_ident_failures\n");
    {
        Rig r;
        r.silent = {"!v.xvg.ident.charger", "!v.xvg.ident.gateway"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 10);
        r.refuse("!v.xvg.ident.charger", 0x31);
        r.sec(&kChgOn, 2);
        CHECK(r.v->test_read_phase() != 0, "waits for the gateway");
        r.base()->m_test_poll_requests.erase("!v.xvg.ident.gateway");  // lost: given up after 30 s
        r.sec(&kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 + 2);
        CHECK(r.v->test_read_phase() == 0 &&
                  r.status().find("  charger (J1050):       negative response 0x31\n"
                                  "  gateway (J533):        no result within 30 s\n") != npos &&
                  r.status().find("ident, car charging: 2 of 4 control units answered\n") != npos,
              "refused and no result: per unit, the others used");
    }
    {
        Rig r;
        r.replies["!v.xvg.ident.bms"] = "";
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 12);
        CHECK(r.status().find("  BMS (J840):            not understood (0 bytes)\n") != npos &&
                  r.status().find("3 of 4 control units answered") != npos, "empty reply: not understood");
    }
    {
        // Cut off: the units that answered stay, the rest is "not read"; nothing is sent after the session.
        Rig r;
        r.silent = {"!v.xvg.ident.gateway"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 10);
        r.v->test_obd_pause_cmd();
        r.sec(&kChgOn, 3);
        CHECK(r.v->test_read_phase() == 0 &&
                  r.status().find("ident, car charging: 3 of 4 control units answered; 1 not read: paused (xvg obd "
                                  "pause)\n") != npos &&
                  r.status().find("  gateway (J533):        interrupted: paused (xvg obd pause)\n") != npos,
              "paused: the result says so, the open request was cancelled");
        r.silent.clear();
        r.v->test_obd_resume_cmd();
        r.sec(&kChgOn, 60);
        CHECK(r.sent("!v.xvg.ident.gateway") == 1, "after the session: not sent again");
    }
    {
        // The cancelled request of a run is handed over while the next run starts: it doesn't count for that one.
        Rig r;
        r.silent = {"!v.xvg.ident.gateway"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 10);
        r.v->test_obd_pause_cmd();
        r.sec(&kChgOn, 1);  // session over; the poller cancels the gateway request (its failure not taken yet)
        r.silent.clear();
        r.v->test_obd_resume_cmd();
        r.cmd();
        r.sec(&kChgOn, 20);
        CHECK(r.v->test_read_phase() == 0 && r.sent("!v.xvg.ident.gateway") == 2 &&
                  r.status().find("ident, car charging: 4 of 4 control units answered\n") != npos,
              "the next run counts its own results");
    }
    {
        // The automatic battery health read comes due while an ident session runs: it doesn't count for the session.
        Rig r;
        BmsSim sim;
        r.sim = &sim;
        r.replies["!v.xvg.health"] = hex("26 7A 00 58") + std::string(88, (char)0xA6) + hex("51 E0 FF FE 74 48 04");
        r.silent = {"!v.xvg.ident.gateway"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + VWEGOLF_HEALTH_CHARGING_SECS - 2);
        r.cmd();
        r.sec(&kChgOn, 15);
        CHECK(r.sent("!v.xvg.health") == 1 && r.sent("!v.xvg.cells.00") == 1 && r.v->test_read_phase() != 0,
              "battery health, history, insulation and cells read meanwhile; the session still waits for the gateway");
        r.silent.clear();
        r.sec(&kChgOn, 3);
        CHECK(r.v->test_read_phase() == 0 &&
                  r.status().find("ident, car charging: 4 of 4 control units answered\n") != npos,
              "the session's result is the control units");
    }
    {
        // A late result of the previous run (cancelled by a pause) is handed over as the next run starts, and that run
        // sends nothing: its status shows "not read", not the old text.
        Rig r;
        r.silent = {"!v.xvg.ident.gateway"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 10);
        r.v->test_obd_pause_cmd();
        r.sec(&kChgOn, 1);  // session over; the poller cancels the gateway request (its failure not taken yet)
        r.gateway = false;  // the next run can't send
        r.v->test_obd_resume_cmd();
        r.cmd();
        r.sec(&kChgOn, VWEGOLF_READ_SEND_SECS + 2);
        CHECK(r.v->test_read_phase() == 0 && r.status().find("  gateway (J533):        not read\n") != npos &&
                  r.status().find("0 of 4 control units answered; 4 not read") != npos,
              "the old text is not shown for the new run");
    }
    {
        // The BMS request of an earlier run is still open: the others go out at once, the BMS once that one is given
        // up; the session doesn't end as "not sent".
        Rig r;
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.v->test_ident_busy(0);
        r.cmd();
        r.sec(&kChgOn, VWEGOLF_READ_SEND_SECS + 5);
        CHECK(r.v->test_read_phase() != 0 && r.sent("!v.xvg.ident.bms") == 0 && r.sent("!v.xvg.ident.gateway") == 1,
              "three sent and answered, the BMS waits: the session goes on");
        r.sec(&kChgOn, VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000 - VWEGOLF_READ_SEND_SECS);
        CHECK(r.v->test_read_phase() == 0 && r.sent("!v.xvg.ident.bms") == 1 &&
                  r.status().find("ident, car charging: 4 of 4 control units answered\n") != npos,
              "the BMS goes out once the old request is given up: 4 of 4");
    }
    {
        Rig r;
        r.silent = {"!v.xvg.ident.bms"};
        r.sec(&kChgOn, VWEGOLF_STATE_ENTRY_SECS + 5);
        r.cmd();
        r.sec(&kChgOn, 10);
        auto q = r.request("!v.xvg.ident.bms");
        delete r.v;
        r.v = nullptr;
        CHECK(q && q->done, "vehicle unload: open request removed while the vehicle still exists");
    }
}

static void test_ident_awake() {
    printf("\ntest_ident_awake\n");
    Rig r;
    r.silent = {"!v.xvg.ident.gateway"};
    r.sec(&kKcan, 3);
    CHECK(r.cmd(true).find("Reading the control unit identification") != npos, "awake: ident wake (hold)");
    r.sec(&kKcan, 10);
    CHECK(r.v->test_read_phase() != 0 && r.v->test_wake_session() &&
              r.status().find("Control units:   reading\n") != npos &&
              r.status().find("Read (command):  running (ident, car awake, held, ") != npos, "held while it reads");
    // Replies of the charger, charge manager and gateway outside AC charging: not another tester.
    for (uint32_t id : {VWEGOLF_CHARGER_RX, VWEGOLF_CHGMGR_RX, VWEGOLF_GATEWAY_RX}) {
        CAN_frame_t f = frame(id, {0x10, 0x14, 0x62, 0xF1, 0x87, 0x35, 0x51, 0x45});
        r.v->IncomingFrameCan1(&f);
    }
    r.sec(&kKcan, 1);
    CHECK(r.status().find("Pause:           none") != npos, "replies to ident: no pause");
    CAN_frame_t other = frame(0x7E8, {0x03, 0x7F, 0x22, 0x31});
    r.v->IncomingFrameCan1(&other);
    CHECK(r.status().find("Pause:           another tester on can1") != npos, "another id meanwhile: another tester");
    r.v->test_obd_resume_cmd();
    r.silent.clear();
    r.sec(&kKcan, 3);
    CHECK(r.v->test_read_phase() == 0 &&
              r.status().find("ident, car awake, held: 4 of 4 control units answered") != npos,
          "all four, hold released");
    CAN_frame_t late = frame(VWEGOLF_GATEWAY_RX, {0x03, 0x7F, 0x22, 0x78});
    r.v->IncomingFrameCan1(&late);
    r.sec(&kKcan, 1);
    CHECK(r.status().find("Pause:           none") != npos, "a late reply right after: no pause");
    OvmsWriter w;
    r.v->test_obd_read_cmd(&w, true);
    CHECK(w.out.find("the last read that woke the car was less than 15 min ago") != npos,
          "the 15 min gap is shared with xvg obd read wake");
}

void test_ident_all() {
    test_ident_decoder();
    test_ident_command();
    test_ident_failures();
    test_ident_awake();
}
