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
//  - can1 runs only while the car is CHARGING or ON (car-state model, passive evidence) and is stopped
//    again afterwards. It is never used to wake the car.
//  - Send gate, checked at the start of every poll round (PollerStateTicker): the poll list is installed
//    only while a KCAN or FCAN frame and a gateway frame arrived within VWEGOLF_OBD_GATE_MS. Removing the
//    list takes effect at once, so a closed gate stops the very round it is detected in.
//  - Another tester on the OBD CAN (diagnostic traffic OVMS did not send, see ObdIsDiagnosticId) pauses
//    requests until VWEGOLF_OBD_FOREIGN_HOLD_MS after its last frame; can1 error-passive pauses them until
//    the car was off.

#include <cstdio>   // snprintf (status output)
#include <cstdlib>  // strtoul / strtof (stored values)
#include <cstring>  // strcmp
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

// Poll list. Intervals per poll state: OFF, AWAKE, CHARGING, ON (seconds, 0 = never).
static const OvmsPoller::poll_pid_t vwegolf_obd_polls[] = {
    {VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VEHICLE_POLL_TYPE_READDATA, VWEGOLF_BMS_MODE, {0, 0, 60, 60}, 0, ISOTP_STD},
    POLL_LIST_END
};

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
    // BMS mode (7448), read every 60 s while CHARGING / ON. -1 = not read yet.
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
    cmd_obd->RegisterCommand("health", "Read the battery health now (car charging or switched on)",
                             [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
                                 ObdCommandHealth(writer);
                             });

    // Multi-frame replies (battery health: 14 frames): 1 ms between the control unit's frames instead of the
    // framework's default 25 ms, as the e-Up does.
    PollSetResponseSeparationTime(1);

    ObdHealthInit();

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
                      (m_car_state == VWEGOLF_CHARGING || m_car_state == VWEGOLF_ON);

    switch (m_obd_can1) {
        case OBD_CAN1_OFF:
            if (want) ObdStartCan1();
            break;
        case OBD_CAN1_SETTLING:
        case OBD_CAN1_READY:
            if (!want) {
                ObdBeginStop(!m_obd_enabled ? "disabled" : m_obd_pause == OBD_PAUSE_MANUAL ? "paused"
                                                         : "car not charging or on");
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
    if (m_car_state != VWEGOLF_CHARGING && m_car_state != VWEGOLF_ON) return "car not charging or on";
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
    const char* closed = ObdGateClosedReason(VWeGolfNowMs());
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
        // Installing the list restarts the poller's schedule, which sends every entry at once: reinstall only
        // once the shortest poll interval has passed since the last request attempt (or install), so a
        // flapping gate cannot raise the request rate, whether the requests get through or not.
        const uint32_t now = VWeGolfNowMs();
        const uint32_t last = m_obd_last_req_ms;
        if (!m_obd_list_set && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS &&
            (last == 0 || ObdAge(now, last) >= VWEGOLF_OBD_MIN_INTERVAL_MS)) {
            PollSetPidList(m_can1, vwegolf_obd_polls);
            m_obd_list_set = true;
            m_obd_last_req_ms = now ? now : 1;
            ESP_LOGI(TAG, "OBD: requests started (car %s)", VWeGolfCarStateName(m_car_state));
        }
    }
    m_obd_gate_reason = closed ? closed : m_obd_list_set ? "open" : "open, waiting to resume";
    ObdHealthQueue(closed);
}

// ---------------------------------------------------------------------------
// Replies
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::IncomingPollReply(const OvmsPoller::poll_job_t& job, uint8_t* data, uint8_t length) {
    if (job.type != VEHICLE_POLL_TYPE_READDATA || job.mlremain != 0) return;
    if (job.pid == VWEGOLF_BMS_MODE && length >= 1) {
        m_obd_replies++;
        m_obd_last_reply_ms = VWeGolfNowMs();
        const int mode = data[0];
        if (m_bms_mode->AsInt() != mode) ESP_LOGI(TAG, "OBD: BMS mode %d (%s)", mode, BmsModeName(mode));
        m_bms_mode->SetValue(mode);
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
// Battery health (group A): 74CB + 51E0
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

    // A wish that can't be served any more (charge ended, car off, disabled) is dropped.
    const uint8_t want = Atomic_Get(m_health_want);
    if (want != HEALTH_WANT_NONE) {
        const bool possible = m_obd_enabled && (m_car_state == VWEGOLF_CHARGING ||
                                                (want == HEALTH_WANT_MANUAL && m_car_state == VWEGOLF_ON));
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
    // Only with the poll list installed (not while the gate waits to resume), one request at a time, and not
    // before the events task took the last result.
    if (!m_obd_list_set || Atomic_Get(m_health_inflight) || Atomic_Get(m_health_result) != HEALTH_RESULT_NONE)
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
    auto request = std::shared_ptr<OvmsPoller::OnceOffPoll>(new OvmsPoller::OnceOffPoll(
        [this, seq](uint16_t, uint32_t, uint32_t, uint16_t, CAN_frame_format_t, const std::string& data) {
            if (seq != m_health_seq) return;  // given up already
            m_obd_replies++;
            m_health_rx = data;
            m_health_rx_err = 0;
            __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_OK, __ATOMIC_SEQ_CST);
            __atomic_store_n(&m_health_inflight, false, __ATOMIC_SEQ_CST);
        },
        [this, seq](uint16_t, uint32_t, uint32_t, uint16_t, int code) {
            if (seq != m_health_seq) return;  // given up already
            if (code > 0) m_obd_nrc++;
            m_health_rx.clear();
            m_health_rx_err = code;
            __atomic_store_n(&m_health_result, (uint8_t)HEALTH_RESULT_FAIL, __ATOMIC_SEQ_CST);
            __atomic_store_n(&m_health_inflight, false, __ATOMIC_SEQ_CST);
        },
        VWEGOLF_BMS_TX, VWEGOLF_BMS_RX, VEHICLE_POLL_TYPE_READDATA, VWEGOLF_BMS_DID_HEALTH, ISOTP_STD,
        std::string("\x51\xE0", 2), 1, 0));
    ESP_LOGI(TAG, "OBD: reading the battery health (%s)", want == HEALTH_WANT_MANUAL ? "command" : "charging");
    PollRequest(m_can1, VWEGOLF_HEALTH_REQUEST, request);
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
    if (!VWeGolfBmsPlausible(h)) {
        // Not used at all: not as a value, and not as proof of the battery variant.
        char why[64];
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
}

void OvmsVehicleVWeGolf::IncomingPollTxCallback(const OvmsPoller::poll_job_t& job, bool success) {
    (void)job;
    const uint32_t now = VWeGolfNowMs();
    m_obd_last_req_ms = now ? now : 1;  // every attempt counts for the reinstall rate limit
    if (success) {
        m_obd_tx++;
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

void OvmsVehicleVWeGolf::ObdCommandHealth(OvmsWriter* writer) {
    const char* refused = nullptr;
    char buf[96];
    // The gate first: while it is closed (pause, another tester, ...), that is the reason, also if a read waits.
    if (!m_obd_enabled) {
        refused = "OBD diagnostics are disabled (config set xvg obd.enable yes)";
    } else if (const char* closed = ObdGateClosedReason(VWeGolfNowMs())) {
        snprintf(buf, sizeof(buf), "%s (the car must be charging or switched on)", closed);
        refused = buf;
    } else if (Atomic_Get(m_health_inflight) || Atomic_Get(m_health_want) != HEALTH_WANT_NONE) {
        refused = "a battery health read is already in progress";
    } else {
        uint8_t expected = HEALTH_WANT_NONE;
        if (!__atomic_compare_exchange_n(&m_health_want, &expected, (uint8_t)HEALTH_WANT_MANUAL, false,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            refused = "a battery health read is already in progress";
    }
    if (refused) {
        if (writer) writer->printf("Battery health not read: %s\n", refused);
        return;
    }
    ESP_LOGI(TAG, "OBD: battery health read requested by command");
    if (writer) writer->puts("Battery health read requested: result in a few seconds (log, metrics, 'xvg obd status')");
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
}
