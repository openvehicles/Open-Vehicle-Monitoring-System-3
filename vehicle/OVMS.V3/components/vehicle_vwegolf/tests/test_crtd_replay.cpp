// test_crtd_replay.cpp — Feed a real CRTD capture through the decode pipeline.
//
// Replays the committed synthetic KCAN fixture (candumps/kcan-synthetic.crtd,
// relative to the tests/ directory) by default, building CAN_frame_t objects from
// each data line and dispatching them to the vehicle module exactly as the OVMS
// runtime would.  After the replay we check that the metrics hold the expected
// values. Set VWEGOLF_CRTD=<path> to replay a real capture during local dev.

#include "mock/mock_ovms.hpp"
#include "../src/vehicle_vwegolf.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Declared in test_can_decode.cpp
extern int tests_run;
extern int tests_passed;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s\n", msg); } \
} while(0)

static bool near_f(float a, float b, float tol = 0.1f) {
    return std::fabs(a - b) < tol;
}

// ---------------------------------------------------------------------------
// CRTD parser
// ---------------------------------------------------------------------------

// Returns the number of frames dispatched, or -1 on file-open failure.
static int replay_crtd(OvmsVehicleVWeGolf* v, const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;

    char line[512];
    int dispatched = 0;

    while (fgets(line, sizeof(line), f)) {
        // Strip trailing newline
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
            line[--len] = '\0';

        // Fields: <timestamp> <type> [<id> <b0> <b1> ...]
        char ts[32], rtype[16];
        if (sscanf(line, "%31s %15s", ts, rtype) < 2) continue;

        // Only handle standard and extended receive frames.
        // Bus number is the first character of the type field (1=can1, 2=can2, 3=can3).
        int bus = rtype[0] - '0';
        bool is_11bit = (rtype[1] == 'R' && rtype[2] == '1' && rtype[3] == '1');
        bool is_29bit = (rtype[1] == 'R' && rtype[2] == '2' && rtype[3] == '9');
        if (!is_11bit && !is_29bit) continue;

        // Parse the rest of the line: <id_hex> <b0> <b1> ...
        const char* p = line;
        // skip timestamp
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        // skip type
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;

        // parse ID
        char id_str[16];
        if (sscanf(p, "%15s", id_str) < 1) continue;
        uint32_t msg_id = (uint32_t)strtoul(id_str, nullptr, 16);

        // advance past ID field
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;

        // parse up to 8 data bytes
        CAN_frame_t frame{};
        frame.MsgID = msg_id;
        frame.FIR.B.FF = is_29bit ? CAN_frame_ext : CAN_frame_std;
        uint8_t dlc = 0;
        while (dlc < 8 && *p) {
            char byte_str[4];
            if (sscanf(p, "%3s", byte_str) < 1) break;
            frame.data.u8[dlc++] = (uint8_t)strtoul(byte_str, nullptr, 16);
            while (*p && *p != ' ') p++;
            while (*p == ' ') p++;
        }
        frame.FIR.B.DLC = dlc;

        if (bus == 3) {
            // KCAN: everything the module reads (incl. gear 0x187 and VIN 0x6B4) is gatewayed onto
            // KCAN while it is awake, so IncomingFrameCan3 decodes all of it except 0x191.
            frame.origin = v->m_can3;
            v->IncomingFrameCan3(&frame);
        } else if (bus == 2) {
            // FCAN: 0x191 always, the other charging frames while KCAN is idle (IncomingFrameCan2).
            frame.origin = v->m_can2;
            v->IncomingFrameCan2(&frame);
        } else {
            continue;
        }
        dispatched++;
    }

    fclose(f);
    return dispatched;
}

// ---------------------------------------------------------------------------
// Test
// ---------------------------------------------------------------------------

void test_crtd_replay() {
    printf("\ntest_crtd_replay (real KCAN capture)\n");

    g_metrics = MetricStore{};
    auto* v = new OvmsVehicleVWeGolf();

    // Deterministic by default: the push-gate hook and CI replay the committed
    // synthetic fixture, never a developer-local capture. Set VWEGOLF_CRTD=<path>
    // to replay a real capture during local development (falls back to the
    // synthetic fixture if the path can't be read).
    const char* env_path = getenv("VWEGOLF_CRTD");
    const char* candidates[] = {
        env_path ? env_path : "candumps/kcan-synthetic.crtd",
        "candumps/kcan-synthetic.crtd",
    };
    const char* used_path = nullptr;
    int n = -1;
    for (const char* p : candidates) {
        n = replay_crtd(v, p);
        if (n >= 0) { used_path = p; break; }
    }

    if (n < 0) {
        printf("  SKIP: no CRTD fixture found\n");
        delete v;
        return;
    }
    printf("  replayed %d frames from %s\n", n, used_path);

    // --- Speed: capture taken while car was parked, expect 0 km/h ---
    float speed = StandardMetrics.ms_v_pos_speed->AsFloat();
    CHECK(near_f(speed, 0.0f, 1.0f), "Speed ~0 km/h (car parked during capture)");

    // --- SoC: kcan-capture.crtd has d[3]=0x79 → 60.5%. The 0xFE sentinel is
    //     filtered in the decoder, so the metric should hold the real value. ---
    float soc = StandardMetrics.ms_v_bat_soc->AsFloat();
    CHECK(near_f(soc, 60.5f, 1.0f), "SoC ~60.5% (d[3]=0x79 from kcan-capture)");

    // --- Gear: 0x187 byte2=0x12, nibble=2 → Park → gear=0 ---
    int gear = StandardMetrics.ms_v_env_gear->AsValue();
    CHECK(gear == 0, "Gear = 0 (Park)");

    // --- GPS: only the committed fixture has a known position ---
    if (strcmp(used_path, candidates[1]) == 0) {
        // The GPS values are published once a second, as soon as the GPS time has advanced.
        static_cast<OvmsVehicle*>(v)->Ticker1(1);
        CAN_frame_t f = {};
        f.MsgID = 0x485;
        f.FIR.B.DLC = 8;
        f.data.u32[1] = 1705316401;  // UTC time of the fixture + 1 s
        v->IncomingFrameCan3(&f);
        static_cast<OvmsVehicle*>(v)->Ticker1(2);
        CHECK(near_f(StandardMetrics.ms_v_pos_latitude->AsFloat(), 52.5163f, 0.0001f) &&
                  near_f(StandardMetrics.ms_v_pos_longitude->AsFloat(), 13.3777f, 0.0001f),
              "GPS position of the fixture");
        CHECK(StandardMetrics.ms_v_pos_gpslock->AsBool() && StandardMetrics.ms_v_pos_gpssq->AsInt() == 77,
              "GPS lock and quality of the fixture");
    }

    // VIN (0x6B4) is decoded in IncomingFrameCan3 (KCAN). The synthetic fixture has no VIN
    // frames, so VIN is not exercised here; see test_vin_0x6B4() for that path.

    delete v;
}
