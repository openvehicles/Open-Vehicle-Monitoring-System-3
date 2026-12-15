/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — OBD diagnostics on can1
;
;    (C) 2026  nickb24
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

// OBD diagnostics: read-only UDS requests to the car's control units on the OBD (diagnostic) CAN, can1.
//
// The OBD CAN is reached through the gateway (J533) and is awake only while the car is. Rules:
//  - Opt-in: config `xvg obd.enable` (default no). Off = can1 is never started by this code.
//  - Read-only: UDS 0x22 ReadDataByIdentifier only.
//  - What is read, only while the car charges: the BMS mode and energy counter every 60 s, during AC charging also the
//    mains side of the charger (see "Charging values"), all cells and modules every 10 min, and once per charge
//    session the battery health, the lifetime counters and the capacity history. `xvg obd read` reads the last four on
//    request. Nothing is read automatically while driving.
//  - can1 runs only while the car is CHARGING (car-state model, passive evidence) or for `xvg obd read`, and is
//    stopped again afterwards. It is never used to wake the car.
//  - Send gate, checked at the start of every poll round (PollerStateTicker): the poll list is installed
//    only while a KCAN or FCAN frame and a gateway frame arrived within VWEGOLF_OBD_GATE_MS. Removing the
//    list takes effect at once, so a closed gate stops the very round it is detected in.
//  - Another tester on the OBD CAN (diagnostic traffic OVMS did not send, see ObdIsDiagnosticId) pauses
//    requests until VWEGOLF_OBD_FOREIGN_HOLD_MS after its last frame; can1 error-passive pauses them until
//    the car was off.

#include <cmath>    // roundf
#include <cstdio>   // snprintf (status output)
#include <cstdlib>  // strtoul / strtof (stored values)
#include <cstring>  // strcmp, strcpy, memset
#include <initializer_list>
#include <memory>
#include <vector>
#include "vehicle_vwegolf.h"

#undef TAG
#define TAG "v-vwegolf"

// Name of the battery health one-off request. "!v." requests are removed by the framework on a vehicle unload.
#define VWEGOLF_HEALTH_REQUEST "!v.xvg.health"

#ifdef VWEGOLF_NATIVE_TEST
time_t vwegolf_test_wall_time = 0;
#endif

time_t VWeGolfWallTime() {
#ifdef VWEGOLF_NATIVE_TEST
    if (vwegolf_test_wall_time != 0) return vwegolf_test_wall_time;
#endif
    return time(nullptr);
}

// Names of the one-off requests of one read of all cells and modules.
static std::string CellsRequestName(int batch) {
    char name[24];
    snprintf(name, sizeof(name), "!v.xvg.cells.%02d", batch);
    return name;
}

static const char* BmsModeName(int mode) {
    switch (mode) {
        case 0: return "standby";
        case 1: return "HV active";
        case 2: return "balancing";
        case 3:
        case 4: return "external charging";
        case 5: return "error";
        case 6: return "DC charging";
        case 7: return "initializing";
        default: return "unknown";
    }
}

// Age in ms of a VWeGolfNowMs() time stamp (wrap-safe). The frame times are written by other tasks, so a
// stamp can be a little newer than `now`: up to VWEGOLF_OBD_CLOCK_SLACK_MS that counts as age 0. A stamp more
// than ~24.8 days old also gives a negative difference: anything beyond the slack counts as very old.
#define VWEGOLF_OBD_CLOCK_SLACK_MS 1000
static inline uint32_t ObdAge(uint32_t now, uint32_t then) {
    const int32_t diff = (int32_t)(now - then);
    if (diff >= 0) return (uint32_t)diff;
    return diff >= -VWEGOLF_OBD_CLOCK_SLACK_MS ? 0 : UINT32_MAX;
}

// Diagnostic traffic: 11-bit 0x700-0x7FF (OBD 0x7DF / 0x7E0-0x7EF and VW's 0x7xx addresses), and on 29 bits the
// ISO 15765-4 normal fixed addressing (0x18DA.... / 0x18DB....) and VW's diagnostic ids (0x17FC.... / 0x17FE....).
static bool ObdIsDiagnosticId(uint32_t id, bool ext) {
    if (!ext) return id >= 0x700 && id <= 0x7FF;
    const uint32_t hi = id & 0xFFFF0000;
    return hi == 0x18DA0000 || hi == 0x18DB0000 || hi == 0x17FC0000 || hi == 0x17FE0000;
}

// ---------------------------------------------------------------------------
// Setup / teardown
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdInit(OvmsCommand* cmd_xvg) {
    // BMS mode (7448), read every 60 s while CHARGING. -1 = not read yet.
    m_bms_mode = MyMetrics.InitInt("xvg.b.bms.mode", SM_STALE_MID, -1);

    OvmsCommand* cmd_obd = cmd_xvg->RegisterCommand("obd", "OBD diagnostics on can1 (config xvg obd.enable)");
    cmd_obd->RegisterCommand("status", "Show the OBD diagnostics state",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
                                 ObdCommandStatus(writer);
                             });
    cmd_obd->RegisterCommand("pause", "Stop OBD requests and can1 (until resume, a module restart or a vehicle module reload)",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
                                 ObdCommandPause(writer);
                             });
    cmd_obd->RegisterCommand("resume", "Resume OBD requests (also ends an automatic pause)",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
                                 ObdCommandResume(writer);
                             });
    cmd_obd->RegisterCommand("read", "Read the battery data now; 'wake' also wakes a sleeping car",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
                                 if (argc > 0 && strcmp(argv[0], "wake") != 0) {
                                     writer->puts("Usage: xvg obd read [wake]");
                                     return;
                                 }
                                 ObdCommandRead(writer, argc > 0);
                             },
                             "[wake]", 0, 1);
    cmd_obd->RegisterCommand("ident",
                             "Read the control units' software and hardware part numbers; 'wake' also wakes a "
                             "sleeping car",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
                                 if (argc > 0 && strcmp(argv[0], "wake") != 0) {
                                     writer->puts("Usage: xvg obd ident [wake]");
                                     return;
                                 }
                                 ObdCommandRead(writer, argc > 0, READ_KIND_IDENT);
                             },
                             "[wake]", 0, 1);

    // Multi-frame replies (battery health: 29 frames): 1 ms between the control unit's frames instead of the
    // framework's default 25 ms, as the e-Up does.
    PollSetResponseSeparationTime(1);

    ObdHealthInit();
    ObdHistInit();
    ObdExtrasInit();
    ObdIdentInit();
    ChargeInit();

    // Cell voltages and module temperatures: the framework keeps the statistics, checks the deviations (alerts) and
    // shows them (`bms status`, battery monitor page). The rows (8 cell groups, 3 modules) are only for display.
    BmsSetCellArrangementVoltage(VWEGOLF_BMS_CELL_GROUPS, 8);
    BmsSetCellArrangementTemperature(VWEGOLF_BMS_MODULES, 3);
    BmsSetCellLimitsVoltage(VWEGOLF_BMS_MIN_CELL_V, VWEGOLF_BMS_MAX_CELL_V);
    BmsSetCellLimitsTemperature(VWEGOLF_BMS_MIN_MODULE_C, VWEGOLF_BMS_MAX_MODULE_C);
    BmsSetCellDefaultThresholdsVoltage(0.020, 0.030);
    BmsSetCellDefaultThresholdsTemperature(2.0, 3.0);
#ifdef CONFIG_OVMS_COMP_WEBSERVER
    MyWebServer.RegisterPage("/xvg/battmon", "Battery Monitor", OvmsWebServer::HandleBmsCellMonitor, PageMenu_Vehicle,
                             PageAuth_Cookie);
#endif

    // The base class reads the config before this object exists, so read it here once.
    ObdConfigChanged();
}

void OvmsVehicleVWeGolf::ObdConfigChanged() {
    m_obd_enabled = MyConfig.GetParamValueBool("xvg", "obd.enable", false);
}

void OvmsVehicleVWeGolf::ObdShutdown() {
    m_obd_enabled = false;
    if (m_can1 == nullptr) return;  // never registered: can1 untouched
    // Always, not only if m_obd_list_set says so. IsShutdown() has waited for a PollerStateTicker call in
    // progress, and PollerStateTicker installs nothing after ShuttingDown(), so this removal comes last.
    PollSetPidList(m_can1, nullptr);
    m_obd_list_set = false;
    // The same for the battery health request: the framework removes "!v." requests early in the unload, before
    // a PollerStateTicker call that is still running may queue one. Its callbacks point at this object.
    RemovePollRequest(m_can1, VWEGOLF_HEALTH_REQUEST);
    RemovePollRequest(m_can1, m_hist_req.name);
    RemovePollRequest(m_can1, m_extras_req.name);
    for (ObdOneOff& r : m_ident_req) RemovePollRequest(m_can1, r.name);
    for (int batch = 0; batch < VWEGOLF_BMS_BATCHES; batch++) RemovePollRequest(m_can1, CellsRequestName(batch));
    if (ObdOwned()) {
        m_can1->Stop();
        m_can1->ClearStatus();
        m_obd_can1 = OBD_CAN1_OFF;
    } else if (m_obd_stopped_by_us && m_can1->m_mode == CAN_MODE_OFF) {
        m_can1->ClearStatus();
    }
}

// ---------------------------------------------------------------------------
// can1 start / stop (Ticker1)
// ---------------------------------------------------------------------------

canbus* OvmsVehicleVWeGolf::ObdCan1Device() {
    return m_can1 ? m_can1 : (canbus*)MyPcpApp.FindDeviceByName("can1");
}

void OvmsVehicleVWeGolf::ObdReleaseBusyIfStopped() {
    canbus* bus = ObdCan1Device();
    if (m_obd_can1_busy && bus != nullptr && bus->m_mode == CAN_MODE_OFF) m_obd_can1_busy = false;
}

void OvmsVehicleVWeGolf::ObdStartCan1() {
    canbus* bus = ObdCan1Device();
    if (bus == nullptr) {
        m_obd_start_failed = true;
        ESP_LOGW(TAG, "OBD: can1 not available, no diagnostics (retried after the car was off)");
        return;
    }
    if (bus->m_mode != CAN_MODE_OFF) {
        // Started from the shell or a script: leave it alone (no requests, never stopped by this code).
        m_obd_can1_busy = true;
        ESP_LOGW(TAG, "OBD: can1 is already running (not started by the e-Golf code): no diagnostics");
        return;
    }

    esp_err_t err;
    if (m_can1 == nullptr) {
        // First use: register can1 (starts it ACTIVE) and create its poller now, so PollerStateTicker runs
        // for can1 every round. The poll list is installed only when the send gate opens.
        // No automatic power-off on vehicle unload: ObdShutdown stops can1 only if this code still runs it,
        // so a can1 someone else took over is left alone.
        // MyPollers directly, as OvmsVehicle::RegisterCanBus() does, because only this call returns the
        // start result.
        canbus* reg = nullptr;
        err = MyPollers.RegisterCanBus(1, CAN_MODE_ACTIVE, CAN_SPEED_500KBPS, nullptr,
                                       OvmsPollers::BusPoweroff::None, reg, 0, nullptr);
        if (reg != nullptr) {
            m_can1 = reg;
            MyPollers.GetPoller(m_can1, true);
        }
    } else {
        err = m_can1->Start(CAN_MODE_ACTIVE, CAN_SPEED_500KBPS);
    }
    if (err != ESP_OK || m_can1 == nullptr || m_can1->m_mode != CAN_MODE_ACTIVE) {
        // esp32can keeps the new mode after a failed start: put can1 back to off.
        if (m_can1 != nullptr && m_can1->m_mode != CAN_MODE_OFF) {
            m_can1->Stop();
            m_can1->ClearStatus();
        }
        // No retry every second: try again once the car was off.
        m_obd_start_failed = true;
        ESP_LOGE(TAG, "OBD: can1 start failed (retried after the car was off)");
        return;
    }

    m_obd_gw_ms = 0;  // settling needs a gateway frame from this run
    m_obd_mode_lost_ticks = 0;
    m_obd_stopped_by_us = false;
    m_obd_can1 = OBD_CAN1_SETTLING;
    m_obd_start_ms = VWeGolfNowMs();
    m_obd_starts++;
    ESP_LOGI(TAG, "OBD: can1 started (car %s)", VWeGolfCarStateName(m_car_state));
}

void OvmsVehicleVWeGolf::ObdBeginStop(const char* why) {
    // PollerStateTicker removes the poll list at the next round (the gate needs OBD_CAN1_READY).
    m_obd_can1 = OBD_CAN1_STOPPING;
    m_obd_stop_secs = 0;
    ESP_LOGI(TAG, "OBD: stopping can1 (%s)", why);
}

void OvmsVehicleVWeGolf::ObdStopCan1() {
    m_can1->Stop();
    // Stop() keeps the error flags; left set, the esp32can bus-off check would restart the controller.
    m_can1->ClearStatus();
    m_obd_stopped_by_us = true;
    m_obd_can1 = OBD_CAN1_OFF;
    m_obd_gw_ms = 0;
    m_obd_stops++;
    ESP_LOGI(TAG, "OBD: can1 stopped");
}

bool OvmsVehicleVWeGolf::ObdForeignActive(uint32_t now) const {
    uint32_t last = m_obd_foreign_ms;
    return last != 0 && ObdAge(now, last) < VWEGOLF_OBD_FOREIGN_HOLD_MS;
}

void OvmsVehicleVWeGolf::ObdTicker1() {
    const uint32_t now = VWeGolfNowMs();

    ObdReadTicker();  // `xvg obd read`: before the can1 decision below (a read may need can1 in AWAKE)

    if (m_obd_foreign_ms != 0 && !ObdForeignActive(now)) {
        m_obd_foreign_ms = 0;  // expired: never compared again (see ObdAge on very old stamps)
        if (m_obd_foreign_logged)
            ESP_LOGI(TAG, "OBD: no other tester on can1 for %u min, requests resume",
                     (unsigned)(VWEGOLF_OBD_FOREIGN_HOLD_MS / 60000));
        m_obd_foreign_logged = false;
    }
    if (m_car_state == VWEGOLF_OFF) {
        if (m_obd_pause == OBD_PAUSE_ERROR) {
            m_obd_pause = OBD_PAUSE_NONE;
            ESP_LOGI(TAG, "OBD: car off, error pause ended");
        }
        // Asleep: no frame times carried into the next wake.
        m_obd_kcan_ms = 0;
        m_obd_fcan_ms = 0;
        m_obd_gw_ms = 0;
        m_obd_start_failed = false;  // a failed start is retried once per wake
        // can1 run by someone else: hands off until the car is off and can1 is stopped.
        ObdReleaseBusyIfStopped();
    }
    // Our can1 restarted or stopped from outside (e.g. `can can1 start listen`): release it, don't fight.
    // A bus Reset() (Stop + Start, e.g. by the CAN watchdog) passes through OFF for a moment: release only
    // when the mode stayed different for 2 ticks in a row.
    if (ObdOwned() && m_can1->m_mode != CAN_MODE_ACTIVE) {
        if (++m_obd_mode_lost_ticks >= 2) {
            ESP_LOGW(TAG, "OBD: can1 was changed outside the e-Golf code, diagnostics stopped");
            m_obd_can1 = OBD_CAN1_OFF;
            m_obd_can1_busy = true;
            m_obd_mode_lost_ticks = 0;
        }
    } else {
        m_obd_mode_lost_ticks = 0;
    }

    const bool want = m_obd_enabled && !m_obd_can1_busy && !m_obd_start_failed && m_obd_pause == OBD_PAUSE_NONE &&
                      (m_car_state == VWEGOLF_CHARGING || ObdReadAllowsCan1());

    switch (m_obd_can1) {
        case OBD_CAN1_OFF:
            if (want) ObdStartCan1();
            break;
        case OBD_CAN1_SETTLING:
        case OBD_CAN1_READY:
            if (!want) {
                ObdBeginStop(!m_obd_enabled ? "disabled" : m_obd_pause == OBD_PAUSE_MANUAL ? "paused"
                                                         : "car not charging");
                break;
            }
            // can1 error-passive or bus-off, outside the start-up window: pause until the car was off.
            if (ObdAge(now, m_obd_start_ms) >= VWEGOLF_OBD_ERROR_IGNORE_MS &&
                m_can1->GetErrorState() >= CAN_errorstate_passive) {
                m_obd_pause = OBD_PAUSE_ERROR;
                ESP_LOGW(TAG, "OBD: can1 error-passive (rx errors %u, tx errors %u): paused until the car is off",
                         (unsigned)m_can1->m_status.errors_rx, (unsigned)m_can1->m_status.errors_tx);
                ObdBeginStop("can1 errors");
                break;
            }
            if (m_obd_can1 == OBD_CAN1_SETTLING && ObdAge(now, m_obd_start_ms) >= VWEGOLF_OBD_SETTLE_MS &&
                m_obd_gw_ms != 0 && (int32_t)(m_obd_gw_ms - (m_obd_start_ms + VWEGOLF_OBD_SETTLE_MS)) >= 0) {
                m_obd_can1 = OBD_CAN1_READY;
                ESP_LOGI(TAG, "OBD: can1 ready");
            }
            break;
        case OBD_CAN1_STOPPING:
            // Stop only once the poller task has removed the poll list (so it never writes to a stopped bus).
            // If it is stuck or paused, stop can1 anyway after VWEGOLF_OBD_STOP_TIMEOUT_SECS: a request it
            // sends later fails on the stopped bus, and its next round removes the list (the gate needs can1
            // READY). The list is not touched from here: that takes the poller's mutexes, which a stuck poller
            // task may hold, and would block this (events) task.
            if (m_obd_stop_secs < 255) m_obd_stop_secs++;
            if (m_obd_list_set && m_obd_stop_secs == VWEGOLF_OBD_STOP_TIMEOUT_SECS) {
                ESP_LOGW(TAG, "OBD: poller has not removed the poll list after %u s, stopping can1 anyway",
                         (unsigned)m_obd_stop_secs);
            }
            if ((!m_obd_list_set && m_obd_stop_secs >= VWEGOLF_OBD_STOP_DELAY_SECS) ||
                m_obd_stop_secs >= VWEGOLF_OBD_STOP_TIMEOUT_SECS)
                ObdStopCan1();
            break;
    }

    ObdSyncPollState();

    // Backstop: error flags on a stopped can1 (the ESP32 errata allow its error counter to change in reset
    // mode) would make the esp32can bus-off check restart it. Only on a can1 this code stopped itself.
    if (m_obd_can1 == OBD_CAN1_OFF && m_can1 != nullptr && m_can1->m_mode != CAN_MODE_OFF)
        m_obd_stopped_by_us = false;  // started by someone else since: their can1 status, not ours to clear
    if (m_obd_stopped_by_us && !m_obd_can1_busy && m_obd_can1 == OBD_CAN1_OFF && m_can1->m_mode == CAN_MODE_OFF &&
        m_can1->m_status.error_flags != 0) {
        ESP_LOGW(TAG, "OBD: error flags 0x%08x on the stopped can1, cleared", (unsigned)m_can1->m_status.error_flags);
        m_can1->ClearStatus();
    }

    ObdHealthTicker();
    ObdHistTicker();
    ObdExtrasTicker();
    ObdIdentTicker();
    ObdCellsTicker();
}

// The poll state (= car state, set by UpdateCarState) selects the poll intervals. It is set from Ticker1 only,
// so the queued changes stay in order and the poller task never queues to itself. PollSetState() queues the
// change for the poller task and a full queue drops it: compare with the state the can1 poller really has and
// send it again if needed.
void OvmsVehicleVWeGolf::ObdSyncPollState() {
    if (m_can1 == nullptr) return;
    OvmsPoller* poller = MyPollers.GetPoller(m_can1);
    if (poller == nullptr || poller->PollState() == m_car_state) {
        m_obd_state_retry_secs = 0;
        return;
    }
    if (m_poll_state != m_car_state) {
        PollSetState(m_car_state);
        m_obd_state_retry_secs = 0;
    } else if (++m_obd_state_retry_secs >= VWEGOLF_OBD_STATE_RETRY_SECS) {
        ESP_LOGW(TAG, "OBD: poll state %u not applied, sending it again", (unsigned)m_car_state);
        PollSetState(m_car_state, m_can1);  // with the bus: queued even though m_poll_state already matches
        m_obd_state_retry_secs = 0;
    }
}

// ---------------------------------------------------------------------------
// Frames and the send gate
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::IncomingFrameCan1(CAN_frame_t* p_frame) {
    if (!ObdOwned()) return;  // someone else's can1
    const uint32_t now = VWeGolfNowMs();
    const bool ext = p_frame->FIR.B.FF == CAN_frame_ext;
    if (ext && p_frame->MsgID == VWEGOLF_OBD_GATEWAY_ID) {
        m_obd_gw_ms = now;
        return;
    }
    if (!ext && p_frame->MsgID == VWEGOLF_BMS_RX) return;  // reply to OVMS (the poller handles it)
    if (!ext && ObdIdentReplyExpected(p_frame->MsgID, now)) return;  // reply to `xvg obd ident`
    // The same for the requests to the charger units, while they are in the poll list (or just were: a reply still
    // under way). At any other time such a reply belongs to someone else's request.
    if (!ext && (p_frame->MsgID == VWEGOLF_CHARGER_RX || p_frame->MsgID == VWEGOLF_CHGMGR_RX) &&
        m_obd_charge_polls_ms != 0 && ObdAge(now, m_obd_charge_polls_ms) <= VWEGOLF_CHARGE_REPLY_MS)
        return;

    if (!ObdIsDiagnosticId(p_frame->MsgID, ext)) {
        // Not diagnostic traffic (e.g. a network frame of the gateway not seen so far): counted and logged
        // (each new id, up to 10), no pause.
        m_obd_other_frames++;
        m_obd_other_id = p_frame->MsgID;
        bool seen = false;
        for (uint8_t i = 0; i < m_obd_other_logs; i++) seen |= (m_obd_other_logged[i] == p_frame->MsgID);
        if (!seen && m_obd_other_logs < VWEGOLF_OBD_OTHER_LOG_IDS) {
            m_obd_other_logged[m_obd_other_logs++] = p_frame->MsgID;
            ESP_LOGI(TAG, "OBD: frame 0x%x on can1 (not diagnostic, ignored)", (unsigned)p_frame->MsgID);
        }
        return;
    }

    // Diagnostic traffic OVMS did not send: another tester (its requests show up here; OVMS's own don't).
    const bool new_episode = !ObdForeignActive(now);
    m_obd_foreign_id = p_frame->MsgID;
    m_obd_foreign_ms = now ? now : 1;
    if (new_episode) {
        ESP_LOGW(TAG, "OBD: frame 0x%x on can1 from another tester (or a manual request), requests paused", (unsigned)p_frame->MsgID);
        m_obd_foreign_logged = true;
    }
}

const char* OvmsVehicleVWeGolf::ObdGateClosedReason(uint32_t now) const {
    if (!m_obd_enabled) return "disabled (config xvg obd.enable)";
    if (m_obd_pause == OBD_PAUSE_MANUAL) return "paused (xvg obd pause)";
    if (m_obd_pause == OBD_PAUSE_ERROR) return "paused (can1 errors)";
    if (m_car_state != VWEGOLF_CHARGING && !ObdReadAllowsCan1()) return "car not charging";
    if (m_obd_can1 != OBD_CAN1_READY) return "can1 not ready";
    if (ObdForeignActive(now)) return "another tester on can1";
    const uint32_t kcan = m_obd_kcan_ms, fcan = m_obd_fcan_ms, gw = m_obd_gw_ms;
    const bool bus = (kcan != 0 && ObdAge(now, kcan) <= VWEGOLF_OBD_GATE_MS) ||
                     (fcan != 0 && ObdAge(now, fcan) <= VWEGOLF_OBD_GATE_MS);
    if (!bus) return "no KCAN / FCAN frame";
    if (gw == 0 || ObdAge(now, gw) > VWEGOLF_OBD_GATE_MS) return "no gateway frame";
    return nullptr;
}

bool OvmsVehicleVWeGolf::IsShutdown() {
    if (!OvmsVehicle::IsShutdown()) return false;
    // ShuttingDown() deregisters PollerStateTicker but does not wait for a call already running in the poller
    // task. Such a call may still install the poll list: the factory deletes this vehicle only once it ended.
    return !Atomic_Get(m_obd_ticker_busy);
}

void OvmsVehicleVWeGolf::PollerStateTicker(canbus* bus) {
    // Busy flag first, then the shutdown check (IsShutdown checks them the other way round): either this call
    // sees the shutdown and does nothing, or IsShutdown sees it running and waits.
    __atomic_store_n(&m_obd_ticker_busy, true, __ATOMIC_SEQ_CST);
    if (!Atomic_Get(m_is_shutdown)) ObdGateTicker(bus);
    __atomic_store_n(&m_obd_ticker_busy, false, __ATOMIC_SEQ_CST);
}

void OvmsVehicleVWeGolf::ObdGateTicker(canbus* bus) {
    if (m_can1 == nullptr || bus != m_can1) return;
    const uint32_t round_ms = VWeGolfNowMs();
    ChargeRequestsTicker(round_ms);
    const uint8_t charge_requests = ChargeRequestsWanted();
    const char* closed = ObdGateClosedReason(round_ms);
    if (closed) {
        m_obd_gate_open_rounds = 0;
        if (m_obd_list_set) {
            PollSetPidList(m_can1, nullptr);  // synchronous: nothing more is sent from this round on
            m_obd_list_set = false;
            m_obd_gate_closes++;
            ESP_LOGI(TAG, "OBD: requests stopped (%s)", closed);
        }
    } else {
        if (m_obd_gate_open_rounds < 255) m_obd_gate_open_rounds++;
        // Other requests wanted (charge mode known now, a control unit does not answer): remove the list at once;
        // the new one follows under the rate limit below, i.e. about when the next requests were due anyway.
        if (m_obd_list_set && charge_requests != m_obd_polls_charge) {
            PollSetPidList(m_can1, nullptr);
            m_obd_list_set = false;
        }
        // Installing the list restarts the poller's schedule, which sends every entry at once: reinstall only
        // once the shortest poll interval has passed since the last request attempt (or install), so a
        // flapping gate cannot raise the request rate, whether the requests get through or not.
        const uint32_t now = VWeGolfNowMs();
        const uint32_t last = m_obd_last_req_ms;
        if (!m_obd_list_set && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS &&
            (last == 0 || ObdAge(now, last) >= VWEGOLF_OBD_MIN_INTERVAL_MS)) {
            ObdBuildPolls(charge_requests);
            PollSetPidList(m_can1, m_obd_polls);
            m_obd_list_set = true;
            m_obd_last_req_ms = now ? now : 1;
            ESP_LOGI(TAG, "OBD: requests started (car %s%s)", VWeGolfCarStateName(m_car_state),
                     charge_requests & (1 << CHARGE_REQ_CHARGER) ? ", with the AC charging values" : "");
        }
    }
    if (m_obd_list_set && (m_obd_polls_charge & ((1 << CHARGE_REQ_CHARGER) | (1 << CHARGE_REQ_CHGMGR))))
        m_obd_charge_polls_ms = round_ms ? round_ms : 1;
    m_obd_gate_reason = closed ? closed : m_obd_list_set ? "open" : "open, waiting to resume";
    // One-off requests go out in the order they are queued: battery health, capacity history, insulation / limits,
    // cells.
    ObdHealthQueue(closed);
    ObdOneOffQueue(m_hist_req, closed);
    ObdOneOffQueue(m_extras_req, closed);
    for (ObdOneOff& r : m_ident_req) ObdOneOffQueue(r, closed);
    ObdCellsQueue(closed);
}

// Builds the poll list for the next install; only while no list is installed. Everything in it is polled only in the
// state CHARGING. Each request fits one frame.
void OvmsVehicleVWeGolf::ObdBuildPolls(uint8_t charge_requests) {
    memset(m_obd_polls, 0, sizeof(m_obd_polls));  // an all-zero entry ends the list
    int n = 0;
    auto add = [this, &n](uint32_t tx, uint32_t rx, uint16_t did, uint16_t secs,
                          std::initializer_list<uint16_t> more) {
        OvmsPoller::poll_pid_t& p = m_obd_polls[n++];
        p.txmoduleid = tx;
        p.rxmoduleid = rx;
        p.type = VEHICLE_POLL_TYPE_READDATA;
        p.args.pid = did;
        for (uint16_t m : more) {  // further DIDs of the same request
            p.args.data[p.args.datalen++] = m >> 8;
            p.args.data[p.args.datalen++] = m & 0xFF;
        }
        p.polltime[VWEGOLF_CHARGING] = secs;
        p.protocol = ISOTP_STD;
    };
    // The battery side first: the mains reading that follows uses it for the efficiency.
    if (charge_requests & (1 << CHARGE_REQ_PACK))
        add(VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VWEGOLF_BMS_DID_VOLTAGE, 60,
            {VWEGOLF_BMS_DID_CURRENT, VWEGOLF_BMS_DID_MODE});
    else
        add(VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VWEGOLF_BMS_MODE, 60, {});
    if (charge_requests & (1 << CHARGE_REQ_CHARGER))
        add(VWEGOLF_CHARGER_TX, VWEGOLF_CHARGER_RX, VWEGOLF_CHARGER_DID_AC_CURRENT, 60,
            {VWEGOLF_CHARGER_DID_AC_VOLTAGE, VWEGOLF_CHARGER_DID_COOLANT});
    if (charge_requests & (1 << CHARGE_REQ_CHGMGR))
        add(VWEGOLF_CHGMGR_TX, VWEGOLF_CHGMGR_RX, VWEGOLF_CHGMGR_DID_MODE, 60, {VWEGOLF_CHGMGR_DID_SOCKET});
    if (charge_requests & (1 << CHARGE_REQ_COUNTER))
        add(VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VWEGOLF_BMS_DID_ENERGY, 60, {});
    m_obd_polls_charge = charge_requests;
}

// ---------------------------------------------------------------------------
// Replies
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdBmsModeReply(int mode) {
    const uint32_t ms = VWeGolfNowMs();
    m_obd_last_reply_ms = ms ? ms : 1;
    if (m_bms_mode->AsInt() != mode) ESP_LOGI(TAG, "OBD: BMS mode %d (%s)", mode, BmsModeName(mode));
    m_bms_mode->SetValue(mode);
}

void OvmsVehicleVWeGolf::IncomingPollReply(const OvmsPoller::poll_job_t& job, uint8_t* data, uint8_t length) {
    if (job.type != VEHICLE_POLL_TYPE_READDATA) return;
    const int request = ChargeRequestOf(job.pid);
    if (request >= 0) {
        // Several frames: collect them (a reply too long for the buffer is cut off).
        if (job.mlframe == 0) m_charge_rx_len = 0;
        for (uint8_t i = 0; i < length && m_charge_rx_len < sizeof(m_charge_rx); i++)
            m_charge_rx[m_charge_rx_len++] = data[i];
        if (job.mlremain != 0) return;
        m_obd_replies++;
        ChargeReply((uint8_t)request, m_charge_rx, m_charge_rx_len);
        return;
    }
    if (job.mlremain != 0) return;
    if (job.pid == VWEGOLF_BMS_MODE && length >= 1) {
        m_obd_replies++;
        ObdBmsModeReply(data[0]);
    }
}

void OvmsVehicleVWeGolf::IncomingPollError(const OvmsPoller::poll_job_t& job, int32_t code) {
    // code > 0: UDS negative response code (NRC) from the control unit. code < 0: the poller's own error
    // (POLLSINGLE_*, e.g. a failed transmit), already counted by IncomingPollTxCallback.
    if (code <= 0) return;
    m_obd_nrc++;
    ESP_LOGW(TAG, "OBD: negative response 0x%02x to %02x %04x", (unsigned)code, (unsigned)job.type, (unsigned)job.pid);
}

// ---------------------------------------------------------------------------
// Charging values (poller task)
// ---------------------------------------------------------------------------
// While the car charges, on AC or DC, the BMS's energy counter is read every 60 s: v.c.kwh is its increase.
// While the car charges on AC, three control units are read every 60 s: the charger (mains voltage and current), the
// HV charge manager (charge mode, socket temperatures) and the BMS (pack voltage and current in 0.25 A steps).
// v.c.voltage / current / power then show the mains side, and v.c.efficiency is battery power / mains power.
// Whether the car charges on AC comes from the BCU's ChargeState, which needs no request. During DC charging these
// three requests are not sent: the charger is not in use.

void OvmsVehicleVWeGolf::ChargeInit() {
    m_charge_source_metric = MyMetrics.InitString("xvg.c.source", SM_STALE_NONE, "");
    m_charge_u1 = MyMetrics.InitFloat("xvg.c.ac.u1", SM_STALE_MID, 0, Volts);
    m_charge_u2 = MyMetrics.InitFloat("xvg.c.ac.u2", SM_STALE_MID, 0, Volts);
    m_charge_i1 = MyMetrics.InitFloat("xvg.c.ac.i1", SM_STALE_MID, 0, Amps);
    m_charge_i2 = MyMetrics.InitFloat("xvg.c.ac.i2", SM_STALE_MID, 0, Amps);
    m_charge_p = MyMetrics.InitFloat("xvg.c.ac.p", SM_STALE_MID, 0, kW);
    // Temperatures stay undefined until read (InitFloat would set them to 0).
    if (!(m_socket_ac = (OvmsMetricFloat*)MyMetrics.Find("xvg.c.temp.socket.ac")))
        m_socket_ac = new OvmsMetricFloat("xvg.c.temp.socket.ac", SM_STALE_MID, Celcius);
    if (!(m_socket_dc = (OvmsMetricFloat*)MyMetrics.Find("xvg.c.temp.socket.dc")))
        m_socket_dc = new OvmsMetricFloat("xvg.c.temp.socket.dc", SM_STALE_MID, Celcius);
}

int OvmsVehicleVWeGolf::ChargeRequestOf(uint16_t pid) {
    switch (pid) {
        case VWEGOLF_BMS_DID_VOLTAGE: return CHARGE_REQ_PACK;
        case VWEGOLF_CHARGER_DID_AC_CURRENT: return CHARGE_REQ_CHARGER;
        case VWEGOLF_CHGMGR_DID_MODE: return CHARGE_REQ_CHGMGR;
        case VWEGOLF_BMS_DID_ENERGY: return CHARGE_REQ_COUNTER;
        default: return -1;
    }
}

uint8_t OvmsVehicleVWeGolf::ChargeRequestsWanted() const {
    // The BCU also defines "AC + conditioning". Not seen on the car (with the cabin climate running it keeps "AC"), but
    // it is AC charging all the same. "Conditioning" alone is the climate on battery power: the charger is not in use.
    const uint8_t mode = m_batctrl.ChargeMode();
    const bool ac = mode == bap::egolf::CHM_AC || mode == bap::egolf::CHM_AC_CONDITIONING;
    if (m_car_state != VWEGOLF_CHARGING) return 0;
    uint8_t wanted = 1 << CHARGE_REQ_COUNTER;
    if (ac && !m_charge_dc)
        wanted |= (1 << CHARGE_REQ_PACK) | (1 << CHARGE_REQ_CHARGER) | (1 << CHARGE_REQ_CHGMGR);
    return wanted & ~m_charge_silent;
}

void OvmsVehicleVWeGolf::ChargeRequestsTicker(uint32_t now) {
    if (m_car_state != VWEGOLF_CHARGING) {
        // The next charge session asks every control unit again.
        memset(m_charge_unanswered, 0, sizeof(m_charge_unanswered));
        m_charge_silent = 0;
        m_charge_dc = false;
        return;
    }
    static const char* const names[CHARGE_REQS] = {"battery management", "charger", "charge manager",
                                                   "battery management (energy counter)"};
    for (uint8_t r = 0; r < CHARGE_REQS; r++) {
        if ((m_charge_silent & (1 << r)) || m_charge_unanswered[r] < VWEGOLF_CHARGE_SILENT_MAX ||
            ObdAge(now, m_charge_sent_ms[r]) < VWEGOLF_CHARGE_REPLY_MS)
            continue;
        m_charge_silent |= 1 << r;
        ESP_LOGW(TAG, "OBD: no usable reply from the %s to %u charge requests, not asked again in this charge session",
                 names[r], (unsigned)m_charge_unanswered[r]);
    }
}

void OvmsVehicleVWeGolf::ChargeReply(uint8_t request, const uint8_t* data, size_t len) {
    const uint32_t ms = VWeGolfNowMs();
    const uint32_t now = ms ? ms : 1;
    const bool charging = StdMetrics.ms_v_charge_inprogress->AsBool();  // a reply can come after the charge end
    bool understood = false;
    switch (request) {
        case CHARGE_REQ_PACK: {
            VWeGolfPackReading r;
            understood = VWeGolfParsePack(data, len, r);
            if (r.has_mode) ObdBmsModeReply(r.mode);
            if (r.valid && charging) {
                m_charge_pack_ms = now;
                m_charge_pack_kw = r.power_kw;
                if (m_charge_counter_ms == 0) ChargeEnergyAdd(m_charge_batt, r.power_kw, 0);
            }
            break;
        }
        case CHARGE_REQ_CHARGER: {
            VWeGolfChargerReading r;
            understood = VWeGolfParseCharger(data, len, r);
            if (r.has_coolant) StdMetrics.ms_v_charge_temp->SetValue(r.coolant);
            if (r.ac_valid && charging) ChargeMainsReading(r);
            break;
        }
        case CHARGE_REQ_CHGMGR: {
            VWeGolfChgMgrReading r;
            understood = VWeGolfParseChgMgr(data, len, r);
            if (r.has_temp_ac) m_socket_ac->SetValue(r.temp_ac);
            if (r.has_temp_dc) m_socket_dc->SetValue(r.temp_dc);
            if (understood && r.mode == VWEGOLF_CHGMGR_MODE_DC && !m_charge_dc) {
                m_charge_dc = true;
                ESP_LOGI(TAG, "OBD: DC charging, the AC charging values are not read");
            }
            break;
        }
        case CHARGE_REQ_COUNTER: {
            VWeGolfBmsEnergy e;
            understood = VWeGolfBmsParseEnergy(data, len, e);
            ObdEnergyTotals(e);
            if (e.kwh_in >= 0 && charging) ChargeCounterReading(e.kwh_in_steps);
            break;
        }
        default:
            return;
    }
    if (understood)
        m_charge_unanswered[request] = 0;
    else
        ESP_LOGW(TAG, "OBD: reply to charge request %u not understood (%u bytes)", (unsigned)request, (unsigned)len);
}

void OvmsVehicleVWeGolf::ChargeMainsReading(const VWeGolfChargerReading& r) {
    const uint32_t ms = VWeGolfNowMs();
    const uint32_t now = ms ? ms : 1;
    m_charge_mains_ms = now;
    StdMetrics.ms_v_charge_voltage->SetValue(r.voltage);
    StdMetrics.ms_v_charge_current->SetValue(r.current);
    StdMetrics.ms_v_charge_power->SetValue(r.power_kw);
    m_charge_u1->SetValue(r.u1);
    m_charge_u2->SetValue(r.u2);
    m_charge_i1->SetValue(r.i1);
    m_charge_i2->SetValue(r.i2);
    m_charge_p->SetValue(r.power_kw);

    float efficiency = 0;
    const bool has_efficiency = m_charge_pack_ms != 0 && ObdAge(now, m_charge_pack_ms) <= VWEGOLF_CHARGE_PAIR_MS &&
                                VWeGolfChargeEfficiency(m_charge_pack_kw, r.power_kw, efficiency);
    if (has_efficiency)
        StdMetrics.ms_v_charge_efficiency->SetValue(efficiency);
    else
        StdMetrics.ms_v_charge_efficiency->Clear();
    if (m_obd_enabled) {
        ChargeEnergyBegin();
        m_charge_grid_known = true;
    }
    ChargeEnergyAdd(m_charge_grid, r.power_kw, 0);

    if (m_charge_source != CHARGE_SRC_MAINS) {
        m_charge_source = CHARGE_SRC_MAINS;
        m_charge_source_metric->SetValue("mains");
        ESP_LOGI(TAG, "Charge values: mains side, %.0f V %.1f A %.2f kW, efficiency %.1f %%%s", r.voltage, r.current,
                 r.power_kw, efficiency, has_efficiency ? "" : " (no value)");
    }
}

bool OvmsVehicleVWeGolf::ChargeMainsFresh() const {
    return m_charge_mains_ms != 0 && ObdAge(VWeGolfNowMs(), m_charge_mains_ms) <= VWEGOLF_CHARGE_MAX_AGE_MS;
}

bool OvmsVehicleVWeGolf::ChargeCounterFresh() const {
    return m_charge_counter_ms != 0 && ObdAge(VWeGolfNowMs(), m_charge_counter_ms) <= VWEGOLF_CHARGE_MAX_AGE_MS;
}

// The BMS counts the energy into the battery itself, all the time, so its increase between two readings is exact also
// with a changing load (climate on) and after missed readings. Up to the first reading v.c.kwh is summed from the
// battery power, as it is once the counter was not read for VWEGOLF_CHARGE_MAX_AGE_MS; the next reading then corrects
// that part.
void OvmsVehicleVWeGolf::ChargeCounterReading(uint32_t steps) {
    if (!m_obd_enabled) return;
    ChargeEnergyBegin();
    const uint32_t ms = VWeGolfNowMs();
    const uint32_t now = ms ? ms : 1;
    const uint32_t step = m_charge_counter_ms ? ObdAge(now, m_charge_counter_ms) : 0;
    const double kwh = (steps - m_charge_counter_steps) / VWEGOLF_BMS_STEPS_PER_KWH;  // a step back: very large
    if (step > 0 && kwh <= VWEGOLF_CHARGE_MAX_KW * (step / 3600000.0)) {
        m_charge_batt.kwh = m_charge_counter_kwh + kwh;
        m_charge_batt.kw = (float)(kwh * 3600000.0 / step);
    } else if (m_charge_batt.kw >= 0) {
        // First reading of the session (or a jump of the counter): counts from here on.
        ChargeEnergyAdd(m_charge_batt, m_charge_batt.kw, 0);
    }
    m_charge_batt.ms = now;
    m_charge_counter_ms = now;
    m_charge_counter_steps = steps;
    m_charge_counter_kwh = m_charge_batt.kwh;
    ChargeEnergyPublish();
}

// 0x191 while charging, 10 times per second.
void OvmsVehicleVWeGolf::ChargePackSide(float pack_kw) {
    if (m_charge_source != CHARGE_SRC_PACK && !ChargeMainsFresh()) {
        if (m_charge_source == CHARGE_SRC_MAINS) {
            ESP_LOGI(TAG, "Charge values: battery side, no mains reading for %u s",
                     (unsigned)(VWEGOLF_CHARGE_MAX_AGE_MS / 1000));
            StdMetrics.ms_v_charge_efficiency->Clear();
        }
        m_charge_source = CHARGE_SRC_PACK;
        m_charge_source_metric->SetValue("pack");
    }
    // Energy into the battery: the BMS's energy counter is best. This is for the time without it (the start of a
    // charge, another tester); a BMS that answers without the counter gives at least a finer current.
    const bool pack_fresh =
        m_charge_pack_ms != 0 && ObdAge(VWeGolfNowMs(), m_charge_pack_ms) <= VWEGOLF_CHARGE_MAX_AGE_MS;
    const bool bms = m_charge_counter_ms != 0 ? ChargeCounterFresh() : pack_fresh;
    if (!bms) ChargeEnergyAdd(m_charge_batt, pack_kw, VWEGOLF_CHARGE_ENERGY_STEP_MS);
}

void OvmsVehicleVWeGolf::ChargeStarted() {
    const uint32_t ms = VWeGolfNowMs();
    m_charge_mains_ms = 0;
    m_charge_pack_ms = 0;
    m_charge_counter_ms = 0;
    // The first reading counts back to here.
    m_charge_grid.ms = m_charge_batt.ms = ms ? ms : 1;
    m_charge_grid.kw = m_charge_batt.kw = -1;
    if (m_obd_enabled) {
        ChargeEnergyBegin();
    } else if (m_charge_energy_new) {
        // Diagnostics off: nothing is counted, so don't report an earlier charge's energy for this one. The total
        // stays, it is still what was measured.
        if (StdMetrics.ms_v_charge_kwh->IsDefined()) StdMetrics.ms_v_charge_kwh->Clear();
        if (StdMetrics.ms_v_charge_kwh_grid->IsDefined()) StdMetrics.ms_v_charge_kwh_grid->Clear();
    }
}

void OvmsVehicleVWeGolf::ChargeEnded() {
    // The time since the last reading, at its power.
    if (m_charge_grid.kw >= 0) ChargeEnergyAdd(m_charge_grid, m_charge_grid.kw, 0);
    if (m_charge_batt.kw >= 0) ChargeEnergyAdd(m_charge_batt, m_charge_batt.kw, 0);
    if (m_obd_enabled && m_charge_grid_known)
        ESP_LOGI(TAG, "Charge ended: %.2f kWh from the mains, %.2f kWh into the battery", m_charge_grid.kwh,
                 m_charge_batt.kwh);
    else if (m_obd_enabled && m_charge_energy_loaded)
        ESP_LOGI(TAG, "Charge ended: %.2f kWh into the battery", m_charge_batt.kwh);
    m_charge_grid.ms = m_charge_batt.ms = 0;
    m_charge_mains_ms = 0;
    m_charge_pack_ms = 0;
    m_charge_counter_ms = 0;
    m_charge_source = CHARGE_SRC_NONE;
    m_charge_source_metric->SetValue("");
    StdMetrics.ms_v_charge_efficiency->Clear();
    for (OvmsMetricFloat* m : {m_charge_u1, m_charge_u2, m_charge_i1, m_charge_i2, m_charge_p}) m->SetValue(0);
}

// The sums start at zero with a new charge. After a module restart during a charge (the car was not seen idle since)
// they continue from the values the metrics kept.
void OvmsVehicleVWeGolf::ChargeEnergyBegin() {
    if (m_charge_energy_new) {
        m_charge_total_base = StdMetrics.ms_v_charge_kwh_grid_total->AsFloat();
        m_charge_grid.kwh = m_charge_batt.kwh = 0;
        m_charge_grid_known = false;
        StdMetrics.ms_v_charge_kwh_grid->Clear();
    } else if (!m_charge_energy_loaded) {
        m_charge_grid.kwh = StdMetrics.ms_v_charge_kwh_grid->AsFloat();
        m_charge_batt.kwh = StdMetrics.ms_v_charge_kwh->AsFloat();
        m_charge_total_base = StdMetrics.ms_v_charge_kwh_grid_total->AsFloat() - m_charge_grid.kwh;
        if (m_charge_total_base < 0) m_charge_total_base = 0;
        m_charge_grid_known = m_charge_grid.kwh > 0;
    } else {
        return;
    }
    m_charge_energy_new = false;
    m_charge_energy_loaded = true;
    ChargeEnergyPublish();
}

// Adds the energy since the last sample (mean of both powers). Nothing is added over a gap longer than
// VWEGOLF_CHARGE_MAX_AGE_MS (plus one step, so the battery side can take over from the BMS without a hole).
void OvmsVehicleVWeGolf::ChargeEnergyAdd(ChargeEnergy& sum, float kw, uint32_t min_step_ms) {
    if (!m_obd_enabled) return;
    ChargeEnergyBegin();
    const uint32_t ms = VWeGolfNowMs();
    const uint32_t now = ms ? ms : 1;
    const uint32_t step = sum.ms ? ObdAge(now, sum.ms) : UINT32_MAX;
    if (step < min_step_ms) return;
    if (kw < 0) kw = 0;  // battery discharging (the car uses more than it gets): no energy into it
    if (step <= VWEGOLF_CHARGE_MAX_AGE_MS + VWEGOLF_CHARGE_ENERGY_STEP_MS) {
        const float mean = sum.kw < 0 ? kw : (sum.kw + kw) / 2;
        sum.kwh += (double)mean * step / 3600000.0;
        ChargeEnergyPublish();
    }
    sum.ms = now;
    sum.kw = kw;
}

void OvmsVehicleVWeGolf::ChargeEnergyPublish() {
    StdMetrics.ms_v_charge_kwh->SetValue((float)m_charge_batt.kwh);
    // Without a mains reading (DC charging, charger not read) the mains energy is not known: the charge
    // notifications would show a defined value, also 0.
    if (!m_charge_grid_known) return;
    StdMetrics.ms_v_charge_kwh_grid->SetValue((float)m_charge_grid.kwh);
    // Summed from the session start: adding small steps to a large float would lose precision.
    StdMetrics.ms_v_charge_kwh_grid_total->SetValue((float)(m_charge_total_base + m_charge_grid.kwh));
}

// ---------------------------------------------------------------------------
// Battery health and lifetime counters
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdHealthInit() {
    // State of health values stay undefined until known (InitFloat would set them to 0).
    if (!(m_soh_vw = (OvmsMetricFloat*)MyMetrics.Find("xvg.b.soh.vw")))
        m_soh_vw = new OvmsMetricFloat("xvg.b.soh.vw", SM_STALE_MAX, Percentage, true);
    if (!(m_soh_precise = (OvmsMetricFloat*)MyMetrics.Find("xvg.b.soh.precise")))
        m_soh_precise = new OvmsMetricFloat("xvg.b.soh.precise", SM_STALE_NONE, Percentage);
    m_soh_precise_date = MyMetrics.InitString("xvg.b.soh.precise.date", SM_STALE_NONE);
    m_soh_source = MyMetrics.InitString("xvg.b.soh.source", SM_STALE_NONE);
    m_cell_cap = MyMetrics.InitVector<float>("xvg.b.c.cap", SM_STALE_MAX, nullptr, AmpHours);
    m_cell_soh = MyMetrics.InitVector<float>("xvg.b.c.soh", SM_STALE_MAX, nullptr, Percentage);

    // Lifetime counters: undefined until read, kept over a module restart (as v.b.energy.*.total). The cycles are
    // calculated from v.b.energy.used.total and the battery variant (ObdHealthPublish).
    auto counter = [](const char* name, metric_unit_t units, bool persist) {
        OvmsMetricFloat* m = (OvmsMetricFloat*)MyMetrics.Find(name);
        return m ? m : new OvmsMetricFloat(name, SM_STALE_MAX, units, persist);
    };
    m_cycles = counter("xvg.b.cycles", Other, false);
    m_consumption = counter("xvg.b.consumption.avg", kWhP100K, true);
    m_share_regen = counter("xvg.b.energy.share.regen", Percentage, true);
    m_share_ac = counter("xvg.b.energy.share.ac", Percentage, true);
    m_share_ccs = counter("xvg.b.energy.share.ccs", Percentage, true);
    m_hours_ac = counter("xvg.b.time.charged.ac", Hours, true);
    m_hours_dc = counter("xvg.b.time.charged.dc", Hours, true);
    if (!(m_contactor_hv = (OvmsMetricInt*)MyMetrics.Find("xvg.b.contactor.hv")))
        m_contactor_hv = new OvmsMetricInt("xvg.b.contactor.hv", SM_STALE_MAX, Other, true);
    if (!(m_contactor_ccs = (OvmsMetricInt*)MyMetrics.Find("xvg.b.contactor.ccs")))
        m_contactor_ccs = new OvmsMetricInt("xvg.b.contactor.ccs", SM_STALE_MAX, Other, true);
    // Parked time (74BE): the total, the time full and its share are kept over a restart.
    m_parked = counter("xvg.b.time.parked", Days, true);
    m_parked_full = counter("xvg.b.time.parked.full", Days, true);
    m_parked_share = counter("xvg.b.time.parked.full.share", Percentage, true);
    m_parked_empty = counter("xvg.b.time.parked.empty", Days, false);
    m_parked_cold = counter("xvg.b.time.parked.cold", Days, false);
    m_parked_hot = counter("xvg.b.time.parked.hot", Days, false);
    m_parked_state = MyMetrics.InitVector<float>("xvg.b.time.parked.state", SM_STALE_MAX, nullptr, Days);

    // Cells and modules: undefined until read.
    if (!(m_cell_delta = (OvmsMetricFloat*)MyMetrics.Find("xvg.b.cell.delta")))
        m_cell_delta = new OvmsMetricFloat("xvg.b.cell.delta", SM_STALE_HIGH, Volts);
    auto number = [](const char* name) {
        OvmsMetricInt* m = (OvmsMetricInt*)MyMetrics.Find(name);
        return m ? m : new OvmsMetricInt(name, SM_STALE_HIGH);
    };
    m_cell_max_num = number("xvg.b.cell.max.num");
    m_cell_min_num = number("xvg.b.cell.min.num");
    m_module_max_num = number("xvg.b.module.max.num");
    m_module_min_num = number("xvg.b.module.min.num");

    // Kept in the config (flash), so they survive a power loss: the last read for the 12 h rule, and the last
    // precise value ("<percent> <date>"), which the BMS itself may drop later.
    m_health_last = (time_t)strtoul(MyConfig.GetParamValue("xvg", "health.last", "0").c_str(), nullptr, 10);
    const std::string precise = MyConfig.GetParamValue("xvg", "soh.precise", "");
    if (!precise.empty()) {
        char* end = nullptr;
        const float soh = strtof(precise.c_str(), &end);
        if (end != precise.c_str() && soh >= 0 && soh <= 100) {
            m_precise_valid = true;
            m_precise_soh = soh;
            const size_t space = precise.find(' ');
            snprintf(m_precise_date, sizeof(m_precise_date), "%s",
                     space == std::string::npos ? "unknown" : precise.c_str() + space + 1);
        }
    }
    ObdHealthPublish();
}

// Events task. The config entries are already deleted; this drops their copies. A read of this boot stays: it
// came from the car the module is in now.
void OvmsVehicleVWeGolf::ObdHealthForget() {
    m_precise_valid = false;
    m_precise_soh = 0;
    m_precise_date[0] = '\0';
    m_health_last = 0;
    if (m_soh_precise) m_soh_precise->Clear();
    if (m_soh_precise_date) m_soh_precise_date->Clear();
    ObdHealthPublish();
}

// A precise value is used for v.b.soh while it is at most VWEGOLF_PRECISE_MAX_AGE_S old. An unknown date (read
// without a set clock) counts as old; without a set clock now, its age can't be judged and it still counts.
static bool PreciseCurrent(const char* date) {
    int y, m, d;
    if (sscanf(date, "%d-%d-%d", &y, &m, &d) != 3) return false;
    const time_t now = VWeGolfWallTime();
    if (now < VWEGOLF_CLOCK_VALID_EPOCH) return true;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_isdst = -1;
    return now - mktime(&tm) <= VWEGOLF_PRECISE_MAX_AGE_S;
}

void OvmsVehicleVWeGolf::ObdHealthPublish() {
    if (m_soh_source == nullptr) return;  // VariantUpdate before ObdHealthInit (constructor)

    // Estimate (74CB): capacity / nominal capacity of the current variant. The capacity is this boot's read, else
    // v.b.cac (persistent) from before the restart, so the estimate always matches the variant shown.
    const float nominal = VWeGolfVariantNominalAh(m_variant.variant);
    const bool capacity = m_health_valid || StdMetrics.ms_v_bat_cac->IsDefined();
    const bool estimate = capacity && nominal > 0;
    float soh_estimate = 0;
    if (estimate) {
        soh_estimate = VWeGolfBmsSoh(m_health_valid ? m_health.capacity_ah : StdMetrics.ms_v_bat_cac->AsFloat(),
                                     nominal);
        m_soh_vw->SetValue(soh_estimate);
        if (m_health_valid) {
            std::vector<float> cells(VWEGOLF_BMS_CELL_GROUPS);
            for (int i = 0; i < VWEGOLF_BMS_CELL_GROUPS; i++) cells[i] = VWeGolfBmsSoh(m_health.cell_ah[i], nominal);
            m_cell_soh->SetValue(cells);
        }
    } else if (capacity) {
        // Variant unknown: the capacity can't be turned into a state of health.
        m_soh_vw->Clear();
        m_cell_soh->Clear();
    }

    const float nominal_kwh = VWeGolfVariantNominalKwh(m_variant.variant);
    if (nominal_kwh > 0 && StdMetrics.ms_v_bat_energy_used_total->IsDefined())
        m_cycles->SetValue(VWeGolfBmsCycles(StdMetrics.ms_v_bat_energy_used_total->AsFloat(), nominal_kwh));
    else
        m_cycles->Clear();

    if (m_precise_valid) {
        m_soh_precise->SetValue(m_precise_soh);
        m_soh_precise_date->SetValue(m_precise_date);
    }
    const bool precise = m_precise_valid && PreciseCurrent(m_precise_date);
    const bool dated = m_precise_date[0] != '\0' && strcmp(m_precise_date, "unknown") != 0;
    m_soh_precise_used = precise || (m_precise_valid && !estimate);

    if (precise) {
        StdMetrics.ms_v_bat_soh->SetValue(m_precise_soh);
        m_soh_source->SetValue(std::string("precise (51E0), ") + m_precise_date);
    } else if (estimate) {
        StdMetrics.ms_v_bat_soh->SetValue(soh_estimate);
        if (m_precise_valid && dated)
            m_soh_source->SetValue(std::string("estimate (74CB); precise from ") + m_precise_date +
                                   " older than 6 months");
        else if (m_precise_valid)
            m_soh_source->SetValue("estimate (74CB); precise value without a date");
        else
            m_soh_source->SetValue("estimate (74CB)");
    } else if (m_precise_valid) {
        // Old or undated, but there is nothing else yet.
        StdMetrics.ms_v_bat_soh->SetValue(m_precise_soh);
        m_soh_source->SetValue(dated ? std::string("precise (51E0), ") + m_precise_date + ", older than 6 months"
                                     : std::string("precise (51E0), date unknown"));
    } else if (capacity) {
        StdMetrics.ms_v_bat_soh->Clear();
        m_soh_source->SetValue("none (battery variant unknown)");
    } else {
        StdMetrics.ms_v_bat_soh->Clear();
        m_soh_source->SetValue("none");
    }
}

// Events task, once a second (end of ObdTicker1).
void OvmsVehicleVWeGolf::ObdHealthTicker() {
    // A result handed over by the poller task.
    const uint8_t result = Atomic_Get(m_health_result);
    if (result != HEALTH_RESULT_NONE) {
        if (result == HEALTH_RESULT_OK) {
            ObdHealthApply(m_health_rx);
        } else {
            char why[64];
            const int32_t code = m_health_rx_err;
            if (m_health_timed_out)
                snprintf(why, sizeof(why), "no result within %u s", (unsigned)(VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000));
            else if (m_health_cancelled)
                snprintf(why, sizeof(why), "interrupted: %s", m_health_cancelled);
            else if (code > 0)
                snprintf(why, sizeof(why), "negative response 0x%02x", (unsigned)code);
            else if (code == POLLSINGLE_TXFAILURE)
                snprintf(why, sizeof(why), "transmit failed");
            else
                snprintf(why, sizeof(why), "no reply");
            ObdHealthFailed(why);
        }
        m_health_rx.clear();
        __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_NONE, __ATOMIC_SEQ_CST);
    }

    // Charge session: CHARGING without a break.
    if (m_car_state == VWEGOLF_CHARGING) {
        if (m_health_chg_secs < 0xFFFF) m_health_chg_secs++;
    } else {
        m_health_chg_secs = 0;
        m_health_attempts = 0;
        m_health_retry_at = 0;
    }

    // A wish that can't be served any more (charge ended, car off, disabled, read session over) is dropped. A manual
    // wish belongs to a read session (`xvg obd read`), which ends it itself. While a read session runs, any wish
    // stays (the session may count on an automatic one, also if charging ends meanwhile).
    const uint8_t want = Atomic_Get(m_health_want);
    if (want != HEALTH_WANT_NONE) {
        const bool possible = m_obd_enabled && (m_read_phase != READ_NONE ||
                                                (want == HEALTH_WANT_AUTO && m_car_state == VWEGOLF_CHARGING));
        if (!possible) {
            uint8_t expected = want;
            __atomic_compare_exchange_n(&m_health_want, &expected, (uint8_t)HEALTH_WANT_NONE, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        }
        return;
    }

    // Automatic read: once per charge session after VWEGOLF_HEALTH_CHARGING_SECS, at most once per
    // VWEGOLF_HEALTH_INTERVAL_S, only with a set clock (the interval is kept across restarts).
    if (!m_obd_enabled || m_car_state != VWEGOLF_CHARGING || Atomic_Get(m_health_inflight)) return;
    const time_t now = VWeGolfWallTime();
    if (now < VWEGOLF_CLOCK_VALID_EPOCH) return;
    if (m_health_last != 0 && now >= m_health_last && now - m_health_last < VWEGOLF_HEALTH_INTERVAL_S) return;
    const bool first = m_health_attempts == 0 && m_health_chg_secs >= VWEGOLF_HEALTH_CHARGING_SECS;
    const bool retry = m_health_attempts == 1 && m_health_retry_at != 0 && m_health_chg_secs >= m_health_retry_at;
    if (!first && !retry) return;
    uint8_t expected = HEALTH_WANT_NONE;
    if (__atomic_compare_exchange_n(&m_health_want, &expected, (uint8_t)HEALTH_WANT_AUTO, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
        m_health_attempts++;
        m_health_retry_at = 0;
    }
}

// Poller task (ObdGateTicker), every round.
void OvmsVehicleVWeGolf::ObdHealthQueue(const char* gate_closed) {
    // A request without a result for too long (the poller never took it, or lost it): give up, so the next read
    // is not blocked for good.
    if (Atomic_Get(m_health_inflight) &&
        ObdAge(VWeGolfNowMs(), m_health_queued_ms) >= VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS) {
        // Its callbacks are disowned first: the removal below may fail (poller busy), and the request may still
        // answer later. Callbacks and this code both run in the poller task, so nothing can slip in between.
        m_health_seq++;
        m_health_timed_out = true;
        RemovePollRequest(m_can1, VWEGOLF_HEALTH_REQUEST);
        m_health_rx.clear();
        m_health_rx_err = POLLSINGLE_TIMEOUT;
        m_health_result_n = m_health_queued_n;  // the request in flight is always the last one queued
        __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_FAIL, __ATOMIC_SEQ_CST);
        __atomic_store_n(&m_health_inflight, false, __ATOMIC_SEQ_CST);
        return;
    }
    if (gate_closed) {
        // Nothing may go out with the gate closed: cancel a request that has no result yet. Removing it calls its
        // fail callback (POLLSINGLE_TIMEOUT), which hands the failure over.
        if (Atomic_Get(m_health_inflight)) {
            m_health_cancelled = gate_closed;
            RemovePollRequest(m_can1, VWEGOLF_HEALTH_REQUEST);
        }
        return;
    }
    // Only with the poll list installed (not while the gate waits to resume), or for a read session once the gate
    // has been open the usual rounds (the list's rate limit is about re-sending the list, not this request); one
    // request at a time, and not before the events task took the last result.
    const bool may_send = m_obd_list_set ||
                          (m_read_phase != READ_NONE && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    if (!may_send || Atomic_Get(m_health_inflight) || Atomic_Get(m_health_result) != HEALTH_RESULT_NONE)
        return;
    const uint8_t want = __atomic_exchange_n(&m_health_want, (uint8_t)HEALTH_WANT_NONE, __ATOMIC_SEQ_CST);
    if (want == HEALTH_WANT_NONE) return;

    m_health_req_kind = want;
    m_health_cancelled = nullptr;
    m_health_timed_out = false;
    const uint32_t queued = VWeGolfNowMs();
    m_health_queued_ms = queued ? queued : 1;
    __atomic_store_n(&m_health_inflight, true, __ATOMIC_SEQ_CST);
    // The callbacks run in the poller task: they only hand the result to the events task (result first, then
    // in-flight cleared, so this function never queues before the result was taken).
    const uint32_t seq = ++m_health_seq;
    const uint32_t n = m_health_queued_n + 1;
    m_health_queued_n = n;
    auto request = std::shared_ptr<OvmsPoller::OnceOffPoll>(new OvmsPoller::OnceOffPoll(
        [this, seq, n](uint16_t, uint32_t, uint32_t, uint16_t, CAN_frame_format_t, const std::string& data) {
            if (seq != m_health_seq) return;  // given up already
            m_obd_replies++;
            m_health_rx = data;
            m_health_rx_err = 0;
            m_health_result_n = n;
            __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_OK, __ATOMIC_SEQ_CST);
            __atomic_store_n(&m_health_inflight, false, __ATOMIC_SEQ_CST);
        },
        [this, seq, n](uint16_t, uint32_t, uint32_t, uint16_t, int code) {
            if (seq != m_health_seq) return;  // given up already
            if (code > 0) m_obd_nrc++;
            m_health_rx.clear();
            m_health_rx_err = code;
            m_health_result_n = n;
            __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_FAIL, __ATOMIC_SEQ_CST);
            __atomic_store_n(&m_health_inflight, false, __ATOMIC_SEQ_CST);
        },
        VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VEHICLE_POLL_TYPE_READDATA, VWEGOLF_BMS_DID_HEALTH, ISOTP_STD,
        // + 51E0 precise SOH, 7448 BMS mode, 1E32 / 74CE / 74CF / 74D0 lifetime counters, 74BE parked time (last:
        // the reply parser takes the rest of the reply as its value)
        std::string("\x51\xE0\x74\x48\x1E\x32\x74\xCE\x74\xCF\x74\xD0\x74\xBE", 14), 1, 0));
    ESP_LOGI(TAG, "OBD: reading the battery health (%s)", want == HEALTH_WANT_MANUAL ? "command" : "charging");
    PollRequest(m_can1, VWEGOLF_HEALTH_REQUEST, request);
}

// Events task (battery health) or poller task (energy counter while charging).
void OvmsVehicleVWeGolf::ObdEnergyTotals(const VWeGolfBmsEnergy& e) {
    if (e.ah_in >= 0) StdMetrics.ms_v_bat_coulomb_recd_total->SetValue(e.ah_in);
    if (e.ah_out >= 0) StdMetrics.ms_v_bat_coulomb_used_total->SetValue(e.ah_out);
    if (e.kwh_in >= 0) StdMetrics.ms_v_bat_energy_recd_total->SetValue(e.kwh_in);
    if (e.kwh_out >= 0) StdMetrics.ms_v_bat_energy_used_total->SetValue(e.kwh_out);
}

// Events task. A counter without a value leaves its metric as it was.
void OvmsVehicleVWeGolf::ObdCountersApply(const VWeGolfBmsHealth& h) {
    // While charging, the poller task keeps the totals up to date (ChargeReply): this reply may be a little older.
    if (!ChargeCounterFresh()) ObdEnergyTotals(h.energy);
    if (h.share_regen >= 0) m_share_regen->SetValue(h.share_regen);
    if (h.share_ac >= 0) m_share_ac->SetValue(h.share_ac);
    if (h.share_ccs >= 0) m_share_ccs->SetValue(h.share_ccs);
    if (h.hours_ac >= 0) m_hours_ac->SetValue(h.hours_ac);
    if (h.hours_dc >= 0) m_hours_dc->SetValue(h.hours_dc);
    if (h.contactor_hv >= 0) m_contactor_hv->SetValue(h.contactor_hv);
    if (h.contactor_ccs >= 0) m_contactor_ccs->SetValue(h.contactor_ccs);

    // The odometer comes from KCAN: the last value before the car went to sleep is still right.
    float consumption = 0;
    const bool has_consumption = VWeGolfBmsConsumption(
        h.energy.kwh_out, h.share_regen, StdMetrics.ms_v_pos_odometer->AsFloat(), consumption);
    if (has_consumption) m_consumption->SetValue(consumption);

    ObdParkedApply(h.parked);

    if (h.energy.kwh_in < 0 && h.energy.kwh_out < 0 && h.share_regen < 0 && h.hours_ac < 0 && h.contactor_hv < 0)
        ESP_LOGI(TAG, "OBD: battery counters: not in the reply");
    else
        ESP_LOGI(TAG, "OBD: battery counters: %.1f kWh in, %.1f kWh out, average %.1f kWh/100 km, energy from "
                      "recuperation %.1f %% / AC %.1f %% / CCS %.1f %%, charged %.1f h AC / %.1f h DC, contactors HV %d / "
                      "CCS %d (-1 = no value)",
                 h.energy.kwh_in, h.energy.kwh_out, has_consumption ? consumption : -1.0f, h.share_regen, h.share_ac,
                 h.share_ccs, h.hours_ac, h.hours_dc, h.contactor_hv, h.contactor_ccs);
}

// Events task. A reply without 74BE changes nothing; one that can't be used leaves the values as they were.
void OvmsVehicleVWeGolf::ObdParkedApply(const VWeGolfBmsParked& p) {
    if (!p.has) return;
    if (!p.valid) {
        snprintf(m_parked_error, sizeof(m_parked_error), "%s", p.why);
        ESP_LOGW(TAG, "OBD: parked time not used (%s)", m_parked_error);
        return;
    }
    // A lifetime counter: lower than before means a reset or replaced BMS (or a module moved to another car). Used,
    // but logged.
    if (m_parked->IsDefined() && p.total < m_parked->AsFloat() - 0.01f)
        ESP_LOGW(TAG, "OBD: parked time went down from %.1f to %.1f days (BMS reset or replaced?)", m_parked->AsFloat(),
                 p.total);
    m_parked->SetValue(p.total);
    m_parked_full->SetValue(p.full);
    m_parked_share->SetValue(p.full_share);
    m_parked_empty->SetValue(p.empty);
    m_parked_cold->SetValue(p.cold);
    m_parked_hot->SetValue(p.hot);
    std::vector<float> days(VWEGOLF_BMS_PARKED_COUNTERS);
    for (int i = 0; i < VWEGOLF_BMS_PARKED_COUNTERS; i++) days[i] = roundf(p.days[i] * 100) / 100;
    m_parked_state->SetValue(days);
    const uint32_t ms = VWeGolfNowMs();
    m_parked_ms = ms ? ms : 1;
    m_parked_error[0] = '\0';

    // All counters in hours, with the charge level and battery temperature of this moment: comparing two of these
    // lines shows which bands the time in between went to (the band limits are not documented).
    std::string hours;
    char buf[16];
    for (int i = 0; i < VWEGOLF_BMS_PARKED_COUNTERS; i++) {
        snprintf(buf, sizeof(buf), "%s%.1f", i == 0 ? "" : i % VWEGOLF_BMS_PARKED_LEVELS == 0 ? " | " : " ",
                 p.days[i] * 24);
        hours += buf;
    }
    char now[48] = "charge level and battery temperature unknown";
    if (StdMetrics.ms_v_bat_soc->IsDefined() && StdMetrics.ms_v_bat_temp->IsDefined())
        snprintf(now, sizeof(now), "charge level %.0f %%, battery %.1f C", StdMetrics.ms_v_bat_soc->AsFloat(),
                 StdMetrics.ms_v_bat_temp->AsFloat());
    ESP_LOGI(TAG, "OBD: parked time: %.1f days, full %.1f (%.1f %%), empty %.1f, cold %.1f, hot %.1f (cold / hot: "
                  "assumed band limits); %s; hours per band (temperature bands 0-7, each charge-level bands 0-5): %s",
             p.total, p.full, p.full_share, p.empty, p.cold, p.hot, now, hours.c_str());
}

// Events task.
void OvmsVehicleVWeGolf::ObdHealthApply(const std::string& data) {
    VWeGolfBmsHealth h;
    if (!VWeGolfBmsParseHealth((const uint8_t*)data.data(), data.size(), h)) {
        char why[64];
        snprintf(why, sizeof(why), "reply not understood (%u bytes)", (unsigned)data.size());
        ObdHealthFailed(why);
        return;
    }
    if (h.has_mode) {
        // The BMS mode comes with this request too (the poll list reads it only while charging). It is its
        // own value: also used when the capacity is not.
        ObdBmsModeReply(h.mode);
    }
    if (!VWeGolfBmsPlausible(h)) {
        // Not used at all: not as a value, and not as proof of the battery variant. The BMS mode may say why
        // (e.g. still initializing after a wake).
        char why[80];
        if (h.has_mode)
            snprintf(why, sizeof(why), "implausible capacity (pack %.2f Ah, BMS mode %d %s)", h.capacity_ah, h.mode,
                     BmsModeName(h.mode));
        else
            snprintf(why, sizeof(why), "implausible capacity (pack %.2f Ah)", h.capacity_ah);
        ObdHealthFailed(why);
        return;
    }
    m_health = h;
    m_health_valid = true;
    m_health_error[0] = '\0';
    const uint32_t ms = VWeGolfNowMs();
    m_health_last_ms = ms ? ms : 1;

    // Counts for the 12 h rule (also a read by command). Without a set clock it can't be stored.
    const time_t now = VWeGolfWallTime();
    const bool clock = now >= VWEGOLF_CLOCK_VALID_EPOCH;
    if (clock) {
        m_health_last = now;
        char buf[16];
        snprintf(buf, sizeof(buf), "%lu", (unsigned long)now);
        MyConfig.SetParamValue("xvg", "health.last", buf);
    }

    StdMetrics.ms_v_bat_cac->SetValue(h.capacity_ah);
    m_cell_cap->SetValue(std::vector<float>(h.cell_ah, h.cell_ah + VWEGOLF_BMS_CELL_GROUPS));

    if (h.precise_valid) {
        m_precise_valid = true;
        m_precise_soh = h.precise_soh;
        char date[16] = "unknown";
        if (clock) {
            struct tm tm;
            localtime_r(&now, &tm);
            strftime(date, sizeof(date), "%Y-%m-%d", &tm);
        }
        snprintf(m_precise_date, sizeof(m_precise_date), "%s", date);
        char stored[40];
        snprintf(stored, sizeof(stored), "%.1f %s", m_precise_soh, date);
        if (MyConfig.GetParamValue("xvg", "soh.precise", "") != stored)
            MyConfig.SetParamValue("xvg", "soh.precise", stored);
    }

    VariantCapacityEvidence(h.capacity_ah);  // > 80 Ah proves a 300
    ObdCountersApply(h);
    ObdHealthPublish();

    char soh[48], precise[48];
    const float nominal = VWeGolfVariantNominalAh(m_variant.variant);
    if (nominal > 0)
        snprintf(soh, sizeof(soh), "SOH %.1f %% (estimate)", VWeGolfBmsSoh(h.capacity_ah, nominal));
    else
        snprintf(soh, sizeof(soh), "no SOH (battery variant unknown)");
    if (h.precise_valid)
        snprintf(precise, sizeof(precise), "%.1f %%", h.precise_soh);
    else if (h.has_precise)
        snprintf(precise, sizeof(precise), "no value (51E0 0x%04x)", (unsigned)h.precise_raw);
    else
        snprintf(precise, sizeof(precise), "not in the reply");
    ESP_LOGI(TAG, "OBD: battery health: %.2f Ah, %s, cell groups %.1f-%.1f Ah (weakest %d, strongest %d), "
                  "precise SOH: %s",
             h.capacity_ah, soh, h.cell_ah[h.weakest - 1], h.cell_ah[h.strongest - 1], h.weakest, h.strongest,
             precise);

    if (m_read_phase != READ_NONE && m_health_result_n >= m_read_first_n) {
        char result[96];
        snprintf(result, sizeof(result), "%.2f Ah, %s", h.capacity_ah, soh);
        ObdReadHealthDone(result);
    }
}

// Events task.
void OvmsVehicleVWeGolf::ObdHealthFailed(const char* why) {
    snprintf(m_health_error, sizeof(m_health_error), "%s", why);
    // A failed automatic read is retried once in the same charge session.
    const bool retry = m_health_req_kind == HEALTH_WANT_AUTO && m_health_attempts == 1 &&
                       m_car_state == VWEGOLF_CHARGING && m_health_chg_secs < 0xFFFF - VWEGOLF_HEALTH_RETRY_SECS;
    if (retry) m_health_retry_at = m_health_chg_secs + VWEGOLF_HEALTH_RETRY_SECS;
    if (retry)
        ESP_LOGW(TAG, "OBD: battery health read failed (%s), retried in %u min", why,
                 (unsigned)(VWEGOLF_HEALTH_RETRY_SECS / 60));
    else
        ESP_LOGW(TAG, "OBD: battery health read failed (%s)", why);

    // A read session takes the first result of a request queued after it started (an automatic one too).
    if (m_read_phase != READ_NONE && m_health_result_n >= m_read_first_n) {
        char result[96];
        snprintf(result, sizeof(result), "battery health failed: %s", why);
        ObdReadHealthDone(result);
    }
}

// ---------------------------------------------------------------------------
// Capacity history
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdHistInit() {
    // Undefined until read. The module metrics get their names at run time and a metric keeps the name pointer: each
    // name is allocated once, the metric outlives this vehicle object.
    auto vector = [](const char* name, metric_unit_t units) {
        OvmsMetricVector<float>* m = (OvmsMetricVector<float>*)MyMetrics.Find(name);
        if (m) return m;
        char* copy = new char[strlen(name) + 1];
        strcpy(copy, name);
        return new OvmsMetricVector<float>(copy, SM_STALE_MAX, units);
    };
    char name[32];
    for (int i = 0; i < VWEGOLF_BMS_MODULES; i++) {
        snprintf(name, sizeof(name), "xvg.b.hist.cap.mod.%02d", i + 1);
        m_hist_cap[i] = vector(name, AmpHours);
        snprintf(name, sizeof(name), "xvg.b.hist.soh.mod.%02d", i + 1);
        m_hist_soh[i] = vector(name, Percentage);
    }
    m_hist_min = MyMetrics.InitVector<float>("xvg.b.hist.cap.min", SM_STALE_MAX, nullptr, AmpHours);
    m_hist_max = MyMetrics.InitVector<float>("xvg.b.hist.cap.max", SM_STALE_MAX, nullptr, AmpHours);
    if (!(m_hist_steps = (OvmsMetricInt*)MyMetrics.Find("xvg.b.hist.steps")))
        m_hist_steps = new OvmsMetricInt("xvg.b.hist.steps", SM_STALE_MAX);
    if (!(m_hist_first = (OvmsMetricInt*)MyMetrics.Find("xvg.b.hist.first")))
        m_hist_first = new OvmsMetricInt("xvg.b.hist.first", SM_STALE_MAX);
    m_hist_req.pid = VWEGOLF_BMS_DID_HISTORY;
}

// Events task, once a second, after ObdHealthTicker (so it sees this second's automatic battery health read).
void OvmsVehicleVWeGolf::ObdHistTicker() {
    const uint8_t result = ObdOneOffTake(m_hist_req);
    if (result != HEALTH_RESULT_NONE) {
        if (result == HEALTH_RESULT_OK)
            ObdHistApply(m_hist_req.rx);
        else
            ObdHistFailed(m_hist_req.why);
        ObdOneOffDone(m_hist_req);
    }
    // While charging: with the automatic battery health read (so at most every VWEGOLF_HEALTH_INTERVAL_S), or once per
    // charge session while there is no history since the module started. No retry of its own.
    if (m_car_state != VWEGOLF_CHARGING) {
        m_hist_session = false;
    } else if (!m_hist_session && m_obd_enabled && m_health_chg_secs >= VWEGOLF_HEALTH_CHARGING_SECS &&
               (m_health_attempts > 0 || m_hist_ms == 0)) {
        m_hist_session = true;
        m_hist_req.Want();
    }
    ObdOneOffDropWish(m_hist_req);
}

// Poller task (ObdGateTicker), every round, after ObdHealthQueue.
void OvmsVehicleVWeGolf::ObdOneOffQueue(ObdOneOff& r, const char* gate_closed) {
    if (Atomic_Get(r.inflight)) {
        // Nothing may go out with the gate closed; a request without a result for too long is given up.
        if (gate_closed)
            snprintf(r.why, sizeof(r.why), "interrupted: %s", gate_closed);
        else if (ObdAge(VWeGolfNowMs(), r.queued_ms) >= VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS)
            snprintf(r.why, sizeof(r.why), "no result within %u s",
                     (unsigned)(VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000));
        else
            return;
        // The callbacks are disowned first: removing the request calls its fail callback, and the removal may fail
        // (poller busy). Callbacks and this code both run in the poller task.
        r.seq++;
        RemovePollRequest(m_can1, r.name);
        r.result_n = r.queued_n;  // the request in flight is always the last one queued
        __atomic_store_n(&r.result, (uint8_t)HEALTH_RESULT_FAIL, __ATOMIC_SEQ_CST);
        __atomic_store_n(&r.inflight, false, __ATOMIC_SEQ_CST);
        return;
    }
    // The same conditions as for the cells: after the battery health request, and not before the events task took
    // the last result.
    const bool may_send = m_obd_list_set ||
                          (m_read_phase != READ_NONE && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    if (gate_closed || !may_send || Atomic_Get(r.result) != HEALTH_RESULT_NONE || Atomic_Get(m_health_inflight) ||
        Atomic_Get(m_health_want) != HEALTH_WANT_NONE)
        return;
    if (!__atomic_exchange_n(&r.want, false, __ATOMIC_SEQ_CST)) return;

    const uint32_t queued = VWeGolfNowMs();
    r.queued_ms = queued ? queued : 1;
    const uint32_t seq = ++r.seq;
    const uint32_t n = r.queued_n + 1;
    r.queued_n = n;
    __atomic_store_n(&r.inflight, true, __ATOMIC_SEQ_CST);
    // The callbacks run in the poller task: they only hand the result to the events task.
    ObdOneOff* req = &r;
    auto request = std::shared_ptr<OvmsPoller::OnceOffPoll>(new OvmsPoller::OnceOffPoll(
        [this, req, seq, n](uint16_t, uint32_t, uint32_t, uint16_t, CAN_frame_format_t, const std::string& data) {
            if (seq != req->seq) return;  // given up already
            m_obd_replies++;
            req->rx = data;
            req->result_n = n;
            __atomic_store_n(&req->result, (uint8_t)HEALTH_RESULT_OK, __ATOMIC_SEQ_CST);
            __atomic_store_n(&req->inflight, false, __ATOMIC_SEQ_CST);
        },
        [this, req, seq, n](uint16_t, uint32_t, uint32_t, uint16_t, int code) {
            if (seq != req->seq) return;  // given up already
            if (code > 0) {
                m_obd_nrc++;
                snprintf(req->why, sizeof(req->why), "negative response 0x%02x", (unsigned)code);
            } else {
                snprintf(req->why, sizeof(req->why), "%s",
                         code == POLLSINGLE_TXFAILURE ? "transmit failed" : "no reply");
            }
            req->result_n = n;
            __atomic_store_n(&req->result, (uint8_t)HEALTH_RESULT_FAIL, __ATOMIC_SEQ_CST);
            __atomic_store_n(&req->inflight, false, __ATOMIC_SEQ_CST);
        },
        r.tx_id, r.rx_id, VEHICLE_POLL_TYPE_READDATA, r.pid, ISOTP_STD, r.more, 1, 0));
    ESP_LOGI(TAG, "OBD: reading the %s", r.what);
    PollRequest(m_can1, r.name, request);
}

// Events task.
void OvmsVehicleVWeGolf::ObdHistApply(const std::string& data) {
    VWeGolfBmsHistory h;
    std::string why;
    if (!VWeGolfBmsParseHistory((const uint8_t*)data.data(), data.size(), h, why)) {
        ObdHistFailed(("reply not understood: " + why).c_str());
        return;
    }
    m_hist = std::move(h);
    for (int i = 0; i < VWEGOLF_BMS_MODULES; i++) m_hist_cap[i]->SetValue(m_hist.cap[i]);
    m_hist_min->SetValue(m_hist.min);
    m_hist_max->SetValue(m_hist.max);
    m_hist_steps->SetValue(m_hist.steps);
    if (m_hist.first >= 0)
        m_hist_first->SetValue(m_hist.first);
    else
        m_hist_first->Clear();
    const uint32_t ms = VWeGolfNowMs();
    m_hist_ms = ms ? ms : 1;
    m_hist_error[0] = '\0';
    ObdHistPublish();

    const char* quarters = m_hist.steps == 1 ? "quarter" : "quarters";
    if (m_hist.steps > 0)
        ESP_LOGI(TAG,
                 "OBD: capacity history: %d %s, %d modules, last quarter %.1f-%.1f Ah (lowest module %d, highest %d)",
                 m_hist.steps, quarters, VWEGOLF_BMS_MODULES, m_hist.last.min, m_hist.last.max, m_hist.last.min_num,
                 m_hist.last.max_num);
    else
        ESP_LOGI(TAG, "OBD: capacity history: no quarter filled yet (room for %d)", m_hist.size);
    char text[40];
    snprintf(text, sizeof(text), "history %d %s", m_hist.steps, quarters);
    ObdReadHistDone(text);
}

// Events task. The values of an earlier read stay.
void OvmsVehicleVWeGolf::ObdHistFailed(const char* why) {
    snprintf(m_hist_error, sizeof(m_hist_error), "%s", why);
    ESP_LOGW(TAG, "OBD: capacity history read failed (%s)", m_hist_error);
    char text[128];
    snprintf(text, sizeof(text), "history failed: %s", m_hist_error);
    ObdReadHistDone(text);
}

// Events task: after a read and when the battery variant changes. Empty while the variant is unknown.
void OvmsVehicleVWeGolf::ObdHistPublish() {
    if (m_hist_ms == 0 || m_hist_soh[0] == nullptr) return;
    const float nominal = VWeGolfVariantNominalAh(m_variant.variant);
    for (int i = 0; i < VWEGOLF_BMS_MODULES; i++) {
        if (nominal <= 0) {
            m_hist_soh[i]->Clear();
            continue;
        }
        std::vector<float> soh;
        soh.reserve(m_hist.cap[i].size());
        for (float ah : m_hist.cap[i]) soh.push_back(VWeGolfBmsSoh(ah, nominal));
        m_hist_soh[i]->SetValue(soh);
    }
}

// ---------------------------------------------------------------------------
// Insulation resistance and current limits
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdExtrasInit() {
    // Live values, undefined until read, not kept over a restart. OVMS has no unit for resistance: kOhm (docs).
    auto value = [](const char* name, metric_unit_t units) {
        OvmsMetricFloat* m = (OvmsMetricFloat*)MyMetrics.Find(name);
        return m ? m : new OvmsMetricFloat(name, SM_STALE_HIGH, units);
    };
    m_insulation[0] = value("xvg.b.insulation.sys.pos", Other);
    m_insulation[1] = value("xvg.b.insulation.bat.pos", Other);
    m_insulation[2] = value("xvg.b.insulation.sys.neg", Other);
    m_insulation[3] = value("xvg.b.insulation.bat.neg", Other);
    m_insulation_min = value("xvg.b.insulation.min", Other);
    m_limit[0] = value("xvg.b.limit.charge", Amps);
    m_limit[1] = value("xvg.b.limit.discharge", Amps);
    m_limit[2] = value("xvg.b.limit.charge.pred", Amps);
    m_limit[3] = value("xvg.b.limit.discharge.pred", Amps);
    m_extras_req.pid = VWeGolfBmsExtrasRequest(m_extras_req.more);
}

// Events task, once a second, after ObdHistTicker.
void OvmsVehicleVWeGolf::ObdExtrasTicker() {
    const uint8_t result = ObdOneOffTake(m_extras_req);
    if (result != HEALTH_RESULT_NONE) {
        if (result == HEALTH_RESULT_OK)
            ObdExtrasApply(m_extras_req.rx);
        else
            ObdExtrasFailed(m_extras_req.why);
        ObdOneOffDone(m_extras_req);
    }
    // While charging: with the automatic battery health read (so at most every VWEGOLF_HEALTH_INTERVAL_S, from
    // VWEGOLF_HEALTH_CHARGING_SECS on). No retry of its own.
    if (m_car_state != VWEGOLF_CHARGING) {
        m_extras_session = false;
    } else if (!m_extras_session && m_obd_enabled && m_health_attempts > 0) {
        m_extras_session = true;
        m_extras_req.Want();
    }
    ObdOneOffDropWish(m_extras_req);
}

// Events task. A value missing from the reply (or without a value) leaves its metric as it was.
void OvmsVehicleVWeGolf::ObdExtrasApply(const std::string& data) {
    VWeGolfBmsExtras e;
    if (!VWeGolfBmsParseExtras((const uint8_t*)data.data(), data.size(), e)) {
        char why[48];
        snprintf(why, sizeof(why), "reply not understood (%u bytes)", (unsigned)data.size());
        ObdExtrasFailed(why);
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (e.insulation[i] >= 0) m_insulation[i]->SetValue(e.insulation[i]);
        if (e.limit[i] >= 0) m_limit[i]->SetValue(e.limit[i]);
    }
    if (e.insulation_min >= 0) m_insulation_min->SetValue(e.insulation_min);
    m_extras = e;
    const uint32_t ms = VWeGolfNowMs();
    m_extras_ms = ms ? ms : 1;
    m_extras_error[0] = '\0';

    auto num = [](float v, char* buf, size_t len) -> const char* {
        if (v < 0) return "-";
        snprintf(buf, len, "%.0f", v);
        return buf;
    };
    char b[8][12];
    ESP_LOGI(TAG, "OBD: insulation: system + %s / - %s kOhm, battery + %s / - %s kOhm (byte 3: %02x %02x %02x %02x); "
                  "limits: charge %s / discharge %s A, predictive %s / %s A",
             num(e.insulation[0], b[0], 12), num(e.insulation[2], b[1], 12), num(e.insulation[1], b[2], 12),
             num(e.insulation[3], b[3], 12), e.insulation_byte3[0], e.insulation_byte3[2], e.insulation_byte3[1],
             e.insulation_byte3[3], num(e.limit[0], b[4], 12), num(e.limit[1], b[5], 12), num(e.limit[2], b[6], 12),
             num(e.limit[3], b[7], 12));
    char text[48] = "insulation not in the reply";
    if (e.insulation_min >= 0) snprintf(text, sizeof(text), "insulation %.0f kOhm", e.insulation_min);
    ObdReadExtrasDone(text);
}

// Events task. The values of an earlier read stay.
void OvmsVehicleVWeGolf::ObdExtrasFailed(const char* why) {
    snprintf(m_extras_error, sizeof(m_extras_error), "%s", why);
    ESP_LOGW(TAG, "OBD: insulation / current limits read failed (%s)", m_extras_error);
    char text[128];
    snprintf(text, sizeof(text), "insulation / limits failed: %s", m_extras_error);
    ObdReadExtrasDone(text);
}

// ---------------------------------------------------------------------------
// Control unit identification (`xvg obd ident`)
// ---------------------------------------------------------------------------

// The control units, in the order of m_ident_req.
static const char* const kIdentUnits[] = {"BMS (J840)", "charge manager (J966)", "charger (J1050)", "gateway (J533)"};

void OvmsVehicleVWeGolf::ObdIdentInit() {
    for (ObdOneOff& r : m_ident_req) r.pid = VWeGolfIdentRequest(r.more);
}

// Events task, once a second, after ObdExtrasTicker.
void OvmsVehicleVWeGolf::ObdIdentTicker() {
    for (int i = 0; i < VWEGOLF_IDENT_UNITS; i++) {
        ObdOneOff& r = m_ident_req[i];
        const uint8_t result = ObdOneOffTake(r);
        if (result == HEALTH_RESULT_NONE) continue;
        std::string text;
        const bool answered = result == HEALTH_RESULT_OK &&
                              VWeGolfIdentParse((const uint8_t*)r.rx.data(), r.rx.size(), text);
        if (result == HEALTH_RESULT_OK && !answered) {
            char why[40];
            snprintf(why, sizeof(why), "not understood (%u bytes)", (unsigned)r.rx.size());
            text = why;
        } else if (!answered) {
            text = r.why;
        }
        if (answered)
            ESP_LOGI(TAG, "OBD: control unit %s: %s", kIdentUnits[i], text.c_str());
        else
            ESP_LOGW(TAG, "OBD: control unit %s: %s", kIdentUnits[i], text.c_str());
        // A late result of an earlier run is logged only: the status block shows the last run.
        if (r.result_n >= m_read_first_ident[i]) {
            snprintf(m_ident_text[i], sizeof(m_ident_text[i]), "%s", text.c_str());
            ObdReadIdentDone(i, answered);
        }
        ObdOneOffDone(r);
    }
    // Only by command: a request not sent yet is dropped once the session is over (also while charging, when the gate
    // stays open).
    if (m_read_phase == READ_NONE || m_read_kind != READ_KIND_IDENT)
        for (ObdOneOff& r : m_ident_req) __atomic_store_n(&r.want, false, __ATOMIC_SEQ_CST);
}

// A unit's result for a running ident session; with all of them in, the session ends at the next tick.
void OvmsVehicleVWeGolf::ObdReadIdentDone(int unit, bool answered) {
    if (m_read_phase == READ_NONE || m_read_kind != READ_KIND_IDENT || m_read_done || m_read_ident[unit]) return;
    m_read_ident[unit] = true;
    if (answered) m_read_ident_ok++;
    for (bool in : m_read_ident)
        if (!in) return;
    snprintf(m_read_result, sizeof(m_read_result), "%u of %d control units answered", (unsigned)m_read_ident_ok,
             VWEGOLF_IDENT_UNITS);
    m_read_done = true;
}

// CAN task (IncomingFrameCan1): a reply to an ident request, while its session runs or shortly after it ended (a late
// reply, or one to a request still open then).
bool OvmsVehicleVWeGolf::ObdIdentReplyExpected(uint32_t id, uint32_t now) const {
    bool unit = false;
    for (const ObdOneOff& r : m_ident_req) unit |= r.rx_id == id;
    if (!unit) return false;
    const uint32_t end = m_ident_end_ms;
    return (m_read_phase != READ_NONE && m_read_kind == READ_KIND_IDENT) ||
           (end != 0 && ObdAge(now, end) <= VWEGOLF_IDENT_REPLY_MS);
}

// ---------------------------------------------------------------------------
// Cell voltages and module temperatures
// ---------------------------------------------------------------------------

// Poller task (ObdGateTicker), every round, after ObdHealthQueue.
void OvmsVehicleVWeGolf::ObdCellsQueue(const char* gate_closed) {
    if (Atomic_Get(m_cells_inflight)) {
        // Finished, failed, or to be given up?
        const bool complete = m_cells_open == 0 && m_cells_why[0] == '\0';
        if (!complete && m_cells_why[0] == '\0') {
            if (gate_closed)
                snprintf(m_cells_why, sizeof(m_cells_why), "interrupted: %s", gate_closed);
            else if (ObdAge(VWeGolfNowMs(), m_cells_queued_ms) >= VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS)
                snprintf(m_cells_why, sizeof(m_cells_why), "no result within %u s",
                         (unsigned)(VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS / 1000));
            else
                return;
        }
        // The callbacks are disowned first: removing a request calls its fail callback. Callbacks and this code
        // both run in the poller task.
        m_cells_seq++;
        if (m_cells_open > 0)
            for (int batch = 0; batch < VWEGOLF_BMS_BATCHES; batch++) RemovePollRequest(m_can1, CellsRequestName(batch));
        m_cells_result_n = m_cells_queued_n;  // the set being read is always the last one queued
        __atomic_store_n(&m_cells_result, (uint8_t)(complete ? HEALTH_RESULT_OK : HEALTH_RESULT_FAIL), __ATOMIC_SEQ_CST);
        __atomic_store_n(&m_cells_inflight, false, __ATOMIC_SEQ_CST);
        return;
    }
    // The same conditions as for the battery health request, which goes first; and not before the events task took the
    // last set.
    const bool may_send = m_obd_list_set ||
                          (m_read_phase != READ_NONE && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    if (gate_closed || !may_send || Atomic_Get(m_cells_result) != HEALTH_RESULT_NONE ||
        Atomic_Get(m_health_inflight) || Atomic_Get(m_health_want) != HEALTH_WANT_NONE)
        return;
    if (!__atomic_exchange_n(&m_cells_want, false, __ATOMIC_SEQ_CST)) return;

    const uint32_t queued = VWeGolfNowMs();
    m_cells_queued_ms = queued ? queued : 1;
    m_cells_open = VWEGOLF_BMS_BATCHES;
    m_cells_why[0] = '\0';
    const uint32_t seq = ++m_cells_seq;
    m_cells_queued_n = m_cells_queued_n + 1;
    __atomic_store_n(&m_cells_inflight, true, __ATOMIC_SEQ_CST);
    ESP_LOGI(TAG, "OBD: reading all cells and modules");
    // All at once: the poller sends them one after the other, so the set is taken within about 1.5 s.
    for (int batch = 0; batch < VWEGOLF_BMS_BATCHES; batch++) {
        std::string more;
        const uint16_t did = VWeGolfBmsBatchRequest(batch, more);
        auto request = std::shared_ptr<OvmsPoller::OnceOffPoll>(new OvmsPoller::OnceOffPoll(
            [this, seq, batch](uint16_t, uint32_t, uint32_t, uint16_t, CAN_frame_format_t, const std::string& data) {
                if (seq != m_cells_seq) return;  // given up already
                m_obd_replies++;
                m_cells_open--;
                if (!VWeGolfBmsParseBatch(batch, (const uint8_t*)data.data(), data.size(), m_cells) &&
                    m_cells_why[0] == '\0')
                    snprintf(m_cells_why, sizeof(m_cells_why), "%s: value missing or implausible",
                             VWeGolfBmsBatchName(batch).c_str());
            },
            [this, seq, batch](uint16_t, uint32_t, uint32_t, uint16_t, int code) {
                if (seq != m_cells_seq) return;  // given up already
                if (code > 0) m_obd_nrc++;
                m_cells_open--;
                if (m_cells_why[0] != '\0') return;
                const std::string name = VWeGolfBmsBatchName(batch);
                if (code > 0)
                    snprintf(m_cells_why, sizeof(m_cells_why), "%s: negative response 0x%02x", name.c_str(),
                             (unsigned)code);
                else
                    snprintf(m_cells_why, sizeof(m_cells_why), "%s: %s", name.c_str(),
                             code == POLLSINGLE_TXFAILURE ? "transmit failed" : "no reply");
            },
            VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VEHICLE_POLL_TYPE_READDATA, did, ISOTP_STD, more, 1, 0));
        PollRequest(m_can1, CellsRequestName(batch), request);
    }
}

// Events task, once a second, after ObdHealthTicker.
void OvmsVehicleVWeGolf::ObdCellsTicker() {
    const uint8_t result = Atomic_Get(m_cells_result);
    if (result != HEALTH_RESULT_NONE) {
        if (result == HEALTH_RESULT_OK) {
            ObdCellsApply();
        } else {
            snprintf(m_cells_error, sizeof(m_cells_error), "%s", m_cells_why);
            ESP_LOGW(TAG, "OBD: reading all cells and modules failed (%s)", m_cells_error);
            char text[128];
            snprintf(text, sizeof(text), "cells failed: %s", m_cells_error);
            ObdReadCellsDone(text);
        }
        __atomic_store_n(&m_cells_result, (uint8_t)HEALTH_RESULT_NONE, __ATOMIC_SEQ_CST);
    }
    // While charging: the first set with the battery health (which goes first if it is due), then at the interval.
    if (m_car_state != VWEGOLF_CHARGING) {
        m_cells_due_secs = VWEGOLF_HEALTH_CHARGING_SECS;
    } else if (m_cells_due_secs > 1) {
        m_cells_due_secs--;
    } else {
        m_cells_due_secs = VWEGOLF_CELLS_SECS;
        if (m_obd_enabled) ObdCellsWant();
    }
    // A wish that can't be served any more (charge ended, read session over, disabled) is dropped.
    if (Atomic_Get(m_cells_want) && (!m_obd_enabled || (m_read_phase == READ_NONE && m_car_state != VWEGOLF_CHARGING)))
        __atomic_store_n(&m_cells_want, false, __ATOMIC_SEQ_CST);
}

// Events task: a complete, plausible set.
void OvmsVehicleVWeGolf::ObdCellsApply() {
    // The framework publishes and checks the set once its last value is in.
    BmsRestartCellVoltages();
    for (int i = 0; i < VWEGOLF_BMS_CELL_GROUPS; i++) BmsSetCellVoltage(i, m_cells.volt[i]);
    BmsRestartCellTemperatures();
    for (int i = 0; i < VWEGOLF_BMS_MODULES; i++) BmsSetCellTemperature(i, m_cells.temp[i]);

    const VWeGolfBmsExtremes cells = VWeGolfBmsFindExtremes(m_cells.volt, VWEGOLF_BMS_CELL_GROUPS);
    const VWeGolfBmsExtremes modules = VWeGolfBmsFindExtremes(m_cells.temp, VWEGOLF_BMS_MODULES);
    // The framework takes a module at exactly 0.0 °C for "no value" when it looks for the coldest and warmest one.
    StdMetrics.ms_v_bat_pack_tmin->SetValue(modules.min);
    StdMetrics.ms_v_bat_pack_tmax->SetValue(modules.max);
    m_cell_delta->SetValue(roundf((cells.max - cells.min) * 1000) / 1000);
    m_cell_max_num->SetValue(cells.max_num);
    m_cell_min_num->SetValue(cells.min_num);
    m_module_max_num->SetValue(modules.max_num);
    m_module_min_num->SetValue(modules.min_num);
    const uint32_t ms = VWeGolfNowMs();
    m_cells_ms = ms ? ms : 1;
    m_cells_error[0] = '\0';

    double sum = 0;
    for (float v : m_cells.volt) sum += v;
    char text[96];
    snprintf(text, sizeof(text), "cells %.3f-%.3f V, modules %.1f-%.1f C", cells.min, cells.max, modules.min,
             modules.max);
    ESP_LOGI(TAG, "OBD: all %s (spread %.0f mV, lowest cell %d, highest %d, coldest module %d, warmest %d, sum %.1f V)",
             text, (cells.max - cells.min) * 1000, cells.min_num, cells.max_num, modules.min_num, modules.max_num, sum);
    ObdReadCellsDone(text);
}

// ---------------------------------------------------------------------------
// `xvg obd read [wake]`: read session (events task)
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdReadTicker() {
    // A request from the command (not while it is still deciding). The session is marked running before the slot
    // is freed, so a second command in between sees "already in progress" instead of a free slot.
    uint8_t req = Atomic_Get(m_read_request);
    if (req != READ_REQ_NONE && req != READ_REQ_RESERVED) {
        if (m_read_phase == READ_NONE)
            ObdReadStart(req);
        else
            ESP_LOGW(TAG, "OBD: read request discarded: a read is already running");
        __atomic_compare_exchange_n(&m_read_request, &req, (uint8_t)READ_REQ_NONE, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST);
    }
    if (m_read_phase == READ_NONE) return;

    const uint32_t age = ObdAge(VWeGolfNowMs(), m_read_start_ms);
    if (m_read_done) {
        ObdReadEnd(m_read_result);
        return;
    }
    if (age >= VWEGOLF_READ_MAX_SECS * 1000U) {
        ObdReadEnd("not finished within 60 s");
        return;
    }
    if (!m_obd_enabled) {
        ObdReadEnd("OBD diagnostics disabled");
        return;
    }

    if (m_read_phase == READ_WAKING) {
        // As `wakeup`: woken once the battery-control unit is heard on KCAN.
        if (m_kcan_bcu_rx != m_read_bcu_before) {
            m_read_phase = READ_RUNNING;
            ESP_LOGI(TAG, "OBD: read: car woke (%u ms)", (unsigned)age);
        } else if (age >= VWEGOLF_WAKE_ANSWER_MS) {
            EndWakeSession("no answer", false);
            ObdReadEnd("the car did not wake (no answer from the battery-control unit)");
        }
        return;
    }

    // Running.
    if (m_car_state == VWEGOLF_OFF) {
        ObdReadEnd("the car went to sleep");
        return;
    }
    if (m_obd_pause != OBD_PAUSE_NONE || ObdForeignActive(VWeGolfNowMs())) {
        ObdReadEnd(m_obd_pause == OBD_PAUSE_MANUAL  ? "paused (xvg obd pause)"
                   : m_obd_pause == OBD_PAUSE_ERROR ? "paused (can1 errors)"
                                                    : "another tester on can1");
        return;
    }
    // can1 can't be used for the rest of this session: no point in waiting (or holding the car).
    if (m_obd_start_failed) {
        ObdReadEnd("can1 start failed");
        return;
    }
    if (m_obd_can1_busy) {
        ObdReadEnd("can1 is in use outside the e-Golf code");
        return;
    }
    // Not sent yet long after the start: whatever blocks it (e.g. no gateway frame on can1), give up.
    bool sent = Atomic_Get(m_health_queued_n) >= m_read_first_n;
    if (m_read_kind == READ_KIND_IDENT) {
        // Any unit: one whose last request is still open goes out only once that one is given up.
        sent = false;
        for (int i = 0; i < VWEGOLF_IDENT_UNITS; i++)
            sent |= Atomic_Get(m_ident_req[i].queued_n) >= m_read_first_ident[i];
    }
    if (!sent && age >= VWEGOLF_READ_SEND_SECS * 1000U) {
        char why[96];
        const char* closed = ObdGateClosedReason(VWeGolfNowMs());
        snprintf(why, sizeof(why), "not sent within %u s (%s)", (unsigned)VWEGOLF_READ_SEND_SECS,
                 closed ? closed : "send gate open, request still waiting");
        ObdReadEnd(why);
        return;
    }
    // Switched on or charging meanwhile: the car stays awake by itself, the hold is no longer needed.
    if (m_read_hold && (m_car_state == VWEGOLF_ON || m_car_state == VWEGOLF_CHARGING)) {
        m_read_hold = false;
        EndWakeSession("car switched on or charging", true);
    }
}

// Events task: the command has decided (and woken or started holding the car, see ObdCommandRead).
void OvmsVehicleVWeGolf::ObdReadStart(uint8_t request) {
    const uint32_t now = VWeGolfNowMs();
    m_read_start_ms = now ? now : 1;
    m_read_done = false;
    m_read_wait_parts = false;
    m_read_result[0] = '\0';
    m_read_first_n = Atomic_Get(m_health_queued_n) + 1;
    // m_read_hold was set by the command; a wake session that has ended since leaves nothing to hold.
    if (m_read_hold && !m_wake_session) m_read_hold = false;
    m_read_phase = request == READ_REQ_WAKE ? READ_WAKING : READ_RUNNING;

    if (m_read_kind == READ_KIND_IDENT) {
        // One request per control unit; the session ends when all of them have a result.
        m_read_ident_ok = 0;
        for (int i = 0; i < VWEGOLF_IDENT_UNITS; i++) {
            m_read_first_ident[i] = Atomic_Get(m_ident_req[i].queued_n) + 1;
            m_read_ident[i] = false;
            m_ident_text[i][0] = '\0';
            m_ident_req[i].Want();
        }
        ESP_LOGI(TAG, "OBD: ident started (%s)", m_read_how);
        return;
    }
    // The read itself: the battery health request (+ BMS mode), then the history and the cells (ObdReadHealthDone). An
    // automatic read already waiting is fine too: its result counts for this session (queued after its start).
    uint8_t expected = HEALTH_WANT_NONE;
    __atomic_compare_exchange_n(&m_health_want, &expected, (uint8_t)HEALTH_WANT_MANUAL, false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    ESP_LOGI(TAG, "OBD: read started (%s)", m_read_how);
}

// The session has its battery health result, also a failed one (ObdHealthApply / ObdHealthFailed): the capacity
// history and the cells are next. A request already being sent is not the session's; one still waiting is fine.
void OvmsVehicleVWeGolf::ObdReadHealthDone(const char* result) {
    if (m_read_phase == READ_NONE || m_read_kind != READ_KIND_BATTERY || m_read_wait_parts) return;
    snprintf(m_read_result, sizeof(m_read_result), "%s", result);
    m_read_wait_parts = true;
    m_read_cells[0] = '\0';
    m_read_hist[0] = '\0';
    m_read_first_set = Atomic_Get(m_cells_queued_n) + 1;
    m_read_first_hist = Atomic_Get(m_hist_req.queued_n) + 1;
    m_read_first_extras = Atomic_Get(m_extras_req.queued_n) + 1;
    m_read_extras[0] = '\0';
    m_hist_req.Want();
    m_extras_req.Want();
    ObdCellsWant();
}

// A cells result (ObdCellsApply / ObdCellsTicker).
void OvmsVehicleVWeGolf::ObdReadCellsDone(const char* result) {
    if (m_read_phase == READ_NONE || !m_read_wait_parts || m_read_done || m_cells_result_n < m_read_first_set) return;
    snprintf(m_read_cells, sizeof(m_read_cells), "%s", result);
    ObdReadCheckDone();
}

// A capacity history result (ObdHistApply / ObdHistFailed).
void OvmsVehicleVWeGolf::ObdReadHistDone(const char* result) {
    if (m_read_phase == READ_NONE || !m_read_wait_parts || m_read_done || m_hist_req.result_n < m_read_first_hist)
        return;
    snprintf(m_read_hist, sizeof(m_read_hist), "%s", result);
    ObdReadCheckDone();
}

// An insulation / limits result (ObdExtrasApply / ObdExtrasFailed).
void OvmsVehicleVWeGolf::ObdReadExtrasDone(const char* result) {
    if (m_read_phase == READ_NONE || !m_read_wait_parts || m_read_done || m_extras_req.result_n < m_read_first_extras)
        return;
    snprintf(m_read_extras, sizeof(m_read_extras), "%s", result);
    ObdReadCheckDone();
}

// With cells, history and insulation / limits in, the session ends at the next tick.
void OvmsVehicleVWeGolf::ObdReadCheckDone() {
    if (m_read_cells[0] == '\0' || m_read_hist[0] == '\0' || m_read_extras[0] == '\0') return;
    ObdReadAddParts(nullptr);
    m_read_done = true;
}

// Appends the cells, the history and insulation / limits to the battery health result, then the parts not in yet as
// "... not read: <why>".
void OvmsVehicleVWeGolf::ObdReadAddParts(const char* why) {
    auto add = [this](const char* text) {
        const size_t n = strlen(m_read_result);
        snprintf(m_read_result + n, sizeof(m_read_result) - n, "; %s", text);
    };
    const char* missing[3];
    int n = 0;
    if (m_read_cells[0] != '\0')
        add(m_read_cells);
    else
        missing[n++] = "cells";
    if (m_read_hist[0] != '\0')
        add(m_read_hist);
    else
        missing[n++] = "history";
    if (m_read_extras[0] != '\0')
        add(m_read_extras);
    else
        missing[n++] = "insulation / limits";
    if (n == 0 || why == nullptr) return;
    char text[160];
    if (n == 1)
        snprintf(text, sizeof(text), "%s not read: %s", missing[0], why);
    else if (n == 2)
        snprintf(text, sizeof(text), "%s and %s not read: %s", missing[0], missing[1], why);
    else
        snprintf(text, sizeof(text), "%s, %s and %s not read: %s", missing[0], missing[1], missing[2], why);
    add(text);
}

void OvmsVehicleVWeGolf::ObdReadEnd(const char* result) {
    const bool ident = m_read_kind == READ_KIND_IDENT;
    if (ident && !m_read_done) {
        // Cut off: what answered stays.
        int missing = 0;
        for (bool in : m_read_ident) missing += !in;
        snprintf(m_read_result, sizeof(m_read_result), "%u of %d control units answered; %d not read: %s",
                 (unsigned)m_read_ident_ok, VWEGOLF_IDENT_UNITS, missing, result);
        result = m_read_result;
    } else if (m_read_wait_parts && !m_read_done) {
        // Cut off after the battery health: keep what the session got.
        ObdReadAddParts(result);
        result = m_read_result;
    }
    const uint32_t now = VWeGolfNowMs();
    const uint32_t age = ObdAge(now, m_read_start_ms);
    ESP_LOGI(TAG, "OBD: %s finished (%s): %s, %u s", ident ? "ident" : "read", m_read_how, result,
             (unsigned)((age + 500) / 1000));
    snprintf(m_read_last, sizeof(m_read_last), "%s%s: %s", ident ? "ident, " : "", m_read_how, result);
    m_read_last_ms = now ? now : 1;
    if (ident) {
        m_ident_ms = m_read_last_ms;
        m_ident_end_ms = m_read_last_ms;
    }

    // A read not sent yet is dropped; one in flight is cancelled by the gate once the session no longer allows it.
    uint8_t expected = HEALTH_WANT_MANUAL;
    __atomic_compare_exchange_n(&m_health_want, &expected, (uint8_t)HEALTH_WANT_NONE, false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    if (m_read_hold) {
        m_read_hold = false;
        EndWakeSession("read finished", true);  // release frame (not while a climate / charge command holds)
    }
    m_read_done = false;
    m_read_wait_parts = false;
    m_read_phase = READ_NONE;
}

void OvmsVehicleVWeGolf::IncomingPollTxCallback(const OvmsPoller::poll_job_t& job, bool success) {
    const uint32_t now = VWeGolfNowMs();
    m_obd_last_req_ms = now ? now : 1;  // every attempt counts for the reinstall rate limit
    if (success) {
        m_obd_tx++;
        const int request = ChargeRequestOf(job.pid);
        if (request >= 0) {  // open until a usable reply arrives
            m_charge_sent_ms[request] = now;
            if (m_charge_unanswered[request] < 0xFF) m_charge_unanswered[request]++;
        }
    } else {
        m_obd_tx_fail++;
    }
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ObdCommandPause(OvmsWriter* writer) {
    m_obd_pause = OBD_PAUSE_MANUAL;
    ESP_LOGI(TAG, "OBD: paused by command");
    if (!writer) return;
    const char* can1;
    if (ObdOwned())
        can1 = ", can1 stops within a few seconds";
    else if (m_obd_can1_busy)
        can1 = "; can1 was started outside the e-Golf code and is left running";
    else
        can1 = "";
    writer->printf("OBD diagnostics paused: no requests%s (until 'xvg obd resume', a module restart or "
                   "a vehicle module reload)\n", can1);
}

void OvmsVehicleVWeGolf::ObdCommandResume(OvmsWriter* writer) {
    const bool foreign = ObdForeignActive(VWeGolfNowMs());
    m_obd_pause = OBD_PAUSE_NONE;
    m_obd_foreign_ms = 0;  // also ends a pause for another tester
    m_obd_foreign_logged = false;
    m_obd_start_failed = false;  // try a failed can1 start again
    // can1 taken over from outside: free again only once it is stopped (never stop someone else's can1).
    ObdReleaseBusyIfStopped();
    ESP_LOGI(TAG, "OBD: resumed by command");
    if (writer) {
        writer->puts(foreign ? "OBD diagnostics resumed (the pause for another tester was ended too)"
                             : "OBD diagnostics resumed");
        if (!m_obd_enabled) writer->puts("Note: disabled by config, enable with: config set xvg obd.enable yes");
        if (m_obd_can1_busy)
            writer->puts("Note: can1 was started outside the e-Golf code and is still running: no requests. Stop it "
                         "('can can1 stop'), then 'xvg obd resume' again.");
    }
}

// Command task. Decides once and, with `wake`, wakes or starts holding the car itself (as `wakeup` does, in this
// task), with every guard checked right before; the session then runs in the events task (ObdReadTicker).
void OvmsVehicleVWeGolf::ObdCommandRead(OvmsWriter* writer, bool wake, uint8_t kind) {
    // One command at a time: reserve, decide, then hand over (or release the reservation).
    uint8_t expected = READ_REQ_NONE;
    if (m_read_phase != READ_NONE ||
        !__atomic_compare_exchange_n(&m_read_request, &expected, (uint8_t)READ_REQ_RESERVED, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST)) {
        if (writer) writer->puts("Not read: a read is already in progress");
        return;
    }

    const uint32_t now = VWeGolfNowMs();
    const uint8_t state = m_car_state;
    const bool asleep = state == VWEGOLF_OFF;
    // Charging or on: the car is awake by itself, nothing is woken or held (also with `wake`).
    const bool holds = wake && state != VWEGOLF_CHARGING && state != VWEGOLF_ON;
    // Full wake when KCAN is idle (asleep, or awake on FCAN only, e.g. right after a charge); else only the hold.
    const bool kcan_active = m_bus_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS;
    const char* refused = nullptr;
    char buf[112];
    if (!m_obd_enabled) {
        refused = "OBD diagnostics are disabled (config set xvg obd.enable yes)";
    } else if (m_obd_pause == OBD_PAUSE_MANUAL) {
        refused = "paused (xvg obd resume)";
    } else if (m_obd_pause == OBD_PAUSE_ERROR) {
        refused = "paused after can1 errors (ends when the car is off, or xvg obd resume)";
    } else if (ObdForeignActive(now)) {
        refused = "another tester on can1";
    } else if (m_obd_can1_busy) {
        refused = "can1 is in use outside the e-Golf code";
    } else if (m_obd_start_failed) {
        refused = "can1 start failed (retried after the car was off)";
    } else if (asleep && !wake) {
        refused = kind == READ_KIND_IDENT ? "the car is asleep (to wake it: xvg obd ident wake)"
                                          : "the car is asleep (to wake it: xvg obd read wake)";
    } else if (holds && StdMetrics.ms_v_bat_12v_voltage_alert->AsBool()) {
        refused = "12 V battery alert: the car is not woken";
    } else if (holds && m_read_wake_ms != 0 && ObdAge(now, m_read_wake_ms) < VWEGOLF_READ_WAKE_GAP_MS) {
        const uint32_t wait = VWEGOLF_READ_WAKE_GAP_MS - ObdAge(now, m_read_wake_ms);
        snprintf(buf, sizeof(buf), "the last read that woke the car was less than %u min ago (next in %u min)",
                 (unsigned)(VWEGOLF_READ_WAKE_GAP_MS / 60000), (unsigned)((wait + 59999) / 60000));
        refused = buf;
    }
    uint8_t request = READ_REQ_PLAIN;
    if (!refused && holds) {
        // Right after the guards, in this task: no state change can slip in between.
        m_read_wake_ms = now ? now : 1;  // counts for the 15 min gap, also if the car does not wake
        // The hold flag before the wake session is started or joined (so Ticker1 does not end a joined `wakeup`
        // session at its 10 s meanwhile), and again after (a session that ended in between clears it).
        m_read_hold = true;
        if (kcan_active) {
            m_read_how = "car awake, held";
            StartWakeHold();
            m_read_hold = true;
            request = READ_REQ_HOLD;
        } else {
            m_read_how = "woken";
            m_read_bcu_before = m_kcan_bcu_rx;
            if (WakeKcanBus()) {
                m_read_hold = true;
                request = READ_REQ_WAKE;
            } else {
                m_read_hold = false;
                refused = "the KCAN controller could not be restarted";
            }
        }
    } else if (!refused) {
        m_read_how = state == VWEGOLF_CHARGING ? "car charging" : state == VWEGOLF_ON ? "car on" : "car awake";
    }
    if (refused) {
        __atomic_store_n(&m_read_request, (uint8_t)READ_REQ_NONE, __ATOMIC_SEQ_CST);
        if (writer) writer->printf("Not read: %s\n", refused);
        return;
    }
    m_read_kind = kind;  // before the hand-over: the events task reads it at the session start
    __atomic_store_n(&m_read_request, request, __ATOMIC_SEQ_CST);  // hand over to the events task
    const bool ident = kind == READ_KIND_IDENT;
    ESP_LOGI(TAG, "OBD: %s requested by command (%s)", ident ? "ident" : "read", m_read_how);
    if (!writer) return;
    if (ident && request == READ_REQ_WAKE)
        writer->puts("Waking the car and reading the control unit identification: result within a minute (log, "
                     "'xvg obd status')");
    else if (ident)
        writer->puts("Reading the control unit identification: result in a few seconds (log, 'xvg obd status')");
    else if (request == READ_REQ_WAKE)
        writer->puts("Waking the car and reading: result within a minute (log, metrics, 'xvg obd status')");
    else
        writer->puts("Reading: result in a few seconds (log, metrics, 'xvg obd status')");
}

void OvmsVehicleVWeGolf::ObdCommandStatus(OvmsWriter* writer) {
    if (writer == nullptr) return;
    const uint32_t now = VWeGolfNowMs();
    writer->printf("OBD diagnostics: %s\n", m_obd_enabled ? "enabled" : "disabled (config set xvg obd.enable yes)");
    writer->printf("Car state:       %s\n", VWeGolfCarStateName(m_car_state));

    const char* can1;
    switch (m_obd_can1) {
        case OBD_CAN1_SETTLING: can1 = "started, settling"; break;
        case OBD_CAN1_READY: can1 = "active"; break;
        case OBD_CAN1_STOPPING: can1 = "stopping"; break;
        default:
            can1 = m_obd_can1_busy      ? "in use outside the e-Golf code"
                 : m_obd_start_failed ? "start failed (retried after the car was off)"
                                      : "off";
            break;
    }
    writer->printf("can1:            %s (started %u, stopped %u)\n", can1, (unsigned)m_obd_starts,
                   (unsigned)m_obd_stops);
    if (m_can1 != nullptr)
        writer->printf("can1 errors:     rx %u, tx %u\n", (unsigned)m_can1->m_status.errors_rx,
                       (unsigned)m_can1->m_status.errors_tx);

    if (m_obd_pause == OBD_PAUSE_MANUAL) {
        writer->puts("Pause:           manual (xvg obd resume)");
    } else if (m_obd_pause == OBD_PAUSE_ERROR) {
        writer->puts("Pause:           can1 errors (ends when the car is off, or xvg obd resume)");
    } else if (ObdForeignActive(now)) {
        writer->printf("Pause:           another tester on can1 (last frame 0x%x, %u s ago; ends %u s after it)\n",
                       (unsigned)m_obd_foreign_id, (unsigned)(ObdAge(now, m_obd_foreign_ms) / 1000),
                       (unsigned)(VWEGOLF_OBD_FOREIGN_HOLD_MS / 1000));
    } else {
        writer->puts("Pause:           none");
    }

    writer->printf("Send gate:       %s (closed %u times)\n", m_obd_gate_reason, (unsigned)m_obd_gate_closes);
    auto age = [now](uint32_t t, char* buf, size_t len) -> const char* {
        if (t == 0) return "never";
        const uint32_t a = ObdAge(now, t);
        if (a == UINT32_MAX) return "long ago";
        snprintf(buf, len, "%u ms ago", (unsigned)a);
        return buf;
    };
    char b1[24], b2[24], b3[24];
    writer->printf("Last frames:     KCAN %s, FCAN %s, gateway %s\n", age(m_obd_kcan_ms, b1, sizeof(b1)),
                   age(m_obd_fcan_ms, b2, sizeof(b2)), age(m_obd_gw_ms, b3, sizeof(b3)));
    if (m_obd_other_frames > 0)
        writer->printf("Other frames:    %u not diagnostic, ignored (last 0x%x)\n", (unsigned)m_obd_other_frames,
                       (unsigned)m_obd_other_id);
    writer->printf("Requests:        sent %u, failed %u, replies %u, negative %u\n", (unsigned)m_obd_tx,
                   (unsigned)m_obd_tx_fail, (unsigned)m_obd_replies, (unsigned)m_obd_nrc);

    const int mode = m_bms_mode->AsInt();
    if (m_obd_last_reply_ms == 0 || mode < 0) {
        writer->puts("BMS mode (7448): not read yet");
    } else {
        const uint32_t a = ObdAge(now, m_obd_last_reply_ms);
        if (a == UINT32_MAX)
            writer->printf("BMS mode (7448): %d %s, long ago\n", mode, BmsModeName(mode));
        else
            writer->printf("BMS mode (7448): %d %s, %u s ago\n", mode, BmsModeName(mode), (unsigned)(a / 1000));
    }

    // Mains side while AC charging.
    if (!StdMetrics.ms_v_charge_inprogress->AsBool()) {
        writer->puts("Mains:           not charging");
    } else if (ChargeMainsFresh()) {
        char eff[32] = "";
        if (StdMetrics.ms_v_charge_efficiency->IsDefined())
            snprintf(eff, sizeof(eff), ", efficiency %.1f %%", StdMetrics.ms_v_charge_efficiency->AsFloat());
        writer->printf("Mains:           %.0f V, %.1f A, %.2f kW%s, %u s ago\n",
                       StdMetrics.ms_v_charge_voltage->AsFloat(), StdMetrics.ms_v_charge_current->AsFloat(),
                       StdMetrics.ms_v_charge_power->AsFloat(), eff,
                       (unsigned)(ObdAge(now, m_charge_mains_ms) / 1000));
    } else if (m_charge_silent & (1 << CHARGE_REQ_CHARGER)) {
        writer->puts("Mains:           no reply from the charger, asked again in the next charge");
    } else if (m_charge_dc || m_batctrl.ChargeMode() == bap::egolf::CHM_DC ||
               m_batctrl.ChargeMode() == bap::egolf::CHM_DC_CONDITIONING) {
        writer->puts("Mains:           not available (DC charging)");
    } else {
        writer->puts("Mains:           no current reading");
    }

    // Battery health (74CB / 51E0).
    if (Atomic_Get(m_health_inflight)) {
        writer->puts("Battery health:  reading");
    } else if (Atomic_Get(m_health_want) != HEALTH_WANT_NONE) {
        // Wanted, but not sent yet: it goes out once the gate is open (e.g. after a pause, while still charging).
        const char* closed = ObdGateClosedReason(now);
        if (closed)
            writer->printf("Battery health:  waiting (%s)\n", closed);
        else
            writer->puts("Battery health:  reading");
    } else if (m_health_valid) {
        const float nominal = VWeGolfVariantNominalAh(m_variant.variant);
        char soh[40] = "battery variant unknown";
        if (nominal > 0) snprintf(soh, sizeof(soh), "SOH %.1f %% (estimate)", VWeGolfBmsSoh(m_health.capacity_ah, nominal));
        const uint32_t a = ObdAge(now, m_health_last_ms);
        if (a == UINT32_MAX)
            writer->printf("Battery health:  %.2f Ah, %s, read long ago\n", m_health.capacity_ah, soh);
        else
            writer->printf("Battery health:  %.2f Ah, %s, read %u min ago\n", m_health.capacity_ah, soh,
                           (unsigned)(a / 60000));
    } else {
        writer->puts("Battery health:  not read since the module started");
    }
    if (m_health_error[0] != '\0') writer->printf("Last read failed: %s\n", m_health_error);
    if (m_precise_valid) {
        const bool dated = strcmp(m_precise_date, "unknown") != 0;
        const char* age = !PreciseCurrent(m_precise_date) && dated ? ", older than 6 months" : "";
        const char* use = PreciseCurrent(m_precise_date) ? ""
                          : m_soh_precise_used          ? ", still used for v.b.soh (no estimate yet)"
                                                        : ": v.b.soh uses the estimate";
        writer->printf("Precise SOH:     %.1f %% (%s%s%s)\n", m_precise_soh, dated ? m_precise_date : "date unknown",
                       age, use);
    } else
        writer->puts("Precise SOH:     no value read yet (needs the measurement procedure)");
    if (StdMetrics.ms_v_bat_energy_recd_total->IsDefined() && StdMetrics.ms_v_bat_energy_used_total->IsDefined()) {
        char cycles[32] = "";
        if (m_cycles->IsDefined()) snprintf(cycles, sizeof(cycles), ", %.0f cycles", m_cycles->AsFloat());
        writer->printf("Counters:        %.0f kWh in, %.0f kWh out%s\n",
                       StdMetrics.ms_v_bat_energy_recd_total->AsFloat(),
                       StdMetrics.ms_v_bat_energy_used_total->AsFloat(), cycles);
    } else {
        writer->puts("Counters:        not read yet");
    }

    // Capacity history.
    if (Atomic_Get(m_hist_req.inflight)) {
        writer->puts("History:         reading");
    } else if (m_hist_ms != 0) {
        char when[24] = "long ago";
        const uint32_t a = ObdAge(now, m_hist_ms);
        if (a != UINT32_MAX) snprintf(when, sizeof(when), "%u min ago", (unsigned)(a / 60000));
        const int steps = m_hist.steps;
        if (steps == 0) {
            writer->printf("History:         no quarter filled yet, read %s\n", when);
        } else {
            // first = number of leading quarters with the same value in every module
            char differ[48] = "all the same in every module";
            if (m_hist.first == 0)
                snprintf(differ, sizeof(differ), "modules differ from the first");
            else if (m_hist.first > 0)
                snprintf(differ, sizeof(differ), "the first %d the same in every module", m_hist.first);
            writer->printf("History:         %d %s (%s), last %.1f-%.1f Ah, read %s\n", steps,
                           steps == 1 ? "quarter" : "quarters", differ, m_hist.last.min, m_hist.last.max, when);
        }
    } else {
        writer->puts("History:         not read since the module started");
    }
    if (m_hist_error[0] != '\0') writer->printf("Last history read failed: %s\n", m_hist_error);

    // Parked time (74BE, with the battery health).
    if (m_parked_ms != 0) {
        char when[24] = "long ago";
        const uint32_t a = ObdAge(now, m_parked_ms);
        if (a != UINT32_MAX) snprintf(when, sizeof(when), "%u min ago", (unsigned)(a / 60000));
        writer->printf("Parked:          %.1f days, full %.1f (%.1f %%), empty %.1f, cold %.1f, hot %.1f, read %s\n",
                       m_parked->AsFloat(), m_parked_full->AsFloat(), m_parked_share->AsFloat(),
                       m_parked_empty->AsFloat(), m_parked_cold->AsFloat(), m_parked_hot->AsFloat(), when);
    } else {
        writer->puts("Parked:          not read since the module started");
    }
    if (m_parked_error[0] != '\0') writer->printf("Last parked-time read failed: %s\n", m_parked_error);

    // Insulation and current limits (last usable reply; "-" = not in it).
    if (Atomic_Get(m_extras_req.inflight)) {
        writer->puts("Insulation:      reading");
        writer->puts("Limits:          reading");
    } else if (m_extras_ms != 0) {
        char when[24] = "long ago";
        const uint32_t a = ObdAge(now, m_extras_ms);
        if (a != UINT32_MAX) snprintf(when, sizeof(when), "%u min ago", (unsigned)(a / 60000));
        auto num = [](float v, char* buf, size_t len) -> const char* {
            if (v < 0) return "-";
            snprintf(buf, len, "%.0f", v);
            return buf;
        };
        char b[9][12];
        const VWeGolfBmsExtras& e = m_extras;
        if (e.insulation_min < 0)
            writer->puts("Insulation:      not in the reply");
        else
            writer->printf("Insulation:      system + %s / - %s kOhm, battery + %s / - %s kOhm (lowest %s), read %s\n",
                           num(e.insulation[0], b[0], 12), num(e.insulation[2], b[1], 12),
                           num(e.insulation[1], b[2], 12), num(e.insulation[3], b[3], 12),
                           num(e.insulation_min, b[4], 12), when);
        writer->printf("Limits:          charge %s A, discharge %s A (predictive %s / %s A), read %s\n",
                       num(e.limit[0], b[5], 12), num(e.limit[1], b[6], 12), num(e.limit[2], b[7], 12),
                       num(e.limit[3], b[8], 12), when);
    } else {
        writer->puts("Insulation:      not read since the module started");
        writer->puts("Limits:          not read since the module started");
    }
    if (m_extras_error[0] != '\0') writer->printf("Last insulation / limits read failed: %s\n", m_extras_error);

    // Cells and modules.
    if (Atomic_Get(m_cells_inflight)) {
        writer->puts("Cells:           reading");
    } else if (m_cells_ms != 0) {
        char when[24] = "long ago";
        const uint32_t a = ObdAge(now, m_cells_ms);
        if (a != UINT32_MAX) snprintf(when, sizeof(when), "%u min ago", (unsigned)(a / 60000));
        writer->printf("Cells:           %.3f-%.3f V, spread %.0f mV (lowest %d, highest %d), modules %.1f-%.1f C, %s\n",
                       StdMetrics.ms_v_bat_pack_vmin->AsFloat(), StdMetrics.ms_v_bat_pack_vmax->AsFloat(),
                       m_cell_delta->AsFloat() * 1000, m_cell_min_num->AsInt(), m_cell_max_num->AsInt(),
                       StdMetrics.ms_v_bat_pack_tmin->AsFloat(), StdMetrics.ms_v_bat_pack_tmax->AsFloat(), when);
    } else {
        writer->puts("Cells:           not read since the module started");
    }
    if (m_cells_error[0] != '\0') writer->printf("Last cell read failed: %s\n", m_cells_error);

    // Control unit identification (`xvg obd ident`).
    if (m_read_phase != READ_NONE && m_read_kind == READ_KIND_IDENT) {
        writer->puts("Control units:   reading");
    } else if (m_ident_ms != 0) {
        const uint32_t a = ObdAge(now, m_ident_ms);
        if (a == UINT32_MAX)
            writer->puts("Control units:   read long ago");
        else
            writer->printf("Control units:   read %u min ago\n", (unsigned)(a / 60000));
        for (int i = 0; i < VWEGOLF_IDENT_UNITS; i++) {
            char label[40];
            snprintf(label, sizeof(label), "%s:", kIdentUnits[i]);
            writer->printf("  %-23s%s\n", label, m_ident_text[i][0] ? m_ident_text[i] : "not read");
        }
    } else {
        writer->puts("Control units:   not read since the module started (xvg obd ident)");
    }

    const time_t wall = VWeGolfWallTime();
    if (!m_obd_enabled) {
        writer->puts("Next health read: none (disabled)");
    } else if (wall < VWEGOLF_CLOCK_VALID_EPOCH) {
        writer->puts("Next health read: waiting for the clock to be set");
    } else if (m_health_last != 0 && wall >= m_health_last && wall - m_health_last < VWEGOLF_HEALTH_INTERVAL_S) {
        const unsigned mins = (unsigned)((VWEGOLF_HEALTH_INTERVAL_S - (wall - m_health_last)) / 60);
        writer->printf("Next health read: when charging, in %u h %u min at the earliest\n", mins / 60, mins % 60);
    } else if (m_car_state == VWEGOLF_CHARGING && m_health_attempts > 0) {
        // This charge session already had its automatic read(s).
        if (m_health_retry_at > m_health_chg_secs)
            writer->printf("Next health read: retry in %u min\n",
                           (unsigned)((m_health_retry_at - m_health_chg_secs + 59) / 60));
        else if (Atomic_Get(m_health_inflight))
            writer->puts("Next health read: reading now");
        else if (Atomic_Get(m_health_want) != HEALTH_WANT_NONE)
            writer->puts("Next health read: waiting to be sent");
        else if (m_health_error[0] != '\0')
            writer->puts("Next health read: next charge session (this one's attempts failed)");
        else
            writer->puts("Next health read: next charge session (one read per charge session)");
    } else {
        writer->printf("Next health read: after %u min of charging\n", (unsigned)(VWEGOLF_HEALTH_CHARGING_SECS / 60));
    }

    // `xvg obd read [wake]`.
    if (m_read_phase != READ_NONE) {
        writer->printf("Read (command):  running (%s%s, %u s)\n", m_read_kind == READ_KIND_IDENT ? "ident, " : "",
                       m_read_how, (unsigned)(ObdAge(now, m_read_start_ms) / 1000));
    } else if (m_read_last_ms != 0) {
        const uint32_t a = ObdAge(now, m_read_last_ms);
        if (a == UINT32_MAX)
            writer->printf("Read (command):  last long ago, %s\n", m_read_last);
        else
            writer->printf("Read (command):  last %u min ago, %s\n", (unsigned)(a / 60000), m_read_last);
    } else {
        writer->puts("Read (command):  none since the module started");
    }
    if (m_read_wake_ms != 0 && ObdAge(now, m_read_wake_ms) < VWEGOLF_READ_WAKE_GAP_MS)
        writer->printf("Read with wake:  allowed again in %u min\n",
                       (unsigned)((VWEGOLF_READ_WAKE_GAP_MS - ObdAge(now, m_read_wake_ms) + 59999) / 60000));
    else
        writer->puts("Read with wake:  allowed now");
}
