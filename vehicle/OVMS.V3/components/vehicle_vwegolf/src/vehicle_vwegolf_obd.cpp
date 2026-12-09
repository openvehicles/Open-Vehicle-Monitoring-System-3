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

#include <cstdio>  // snprintf (status output)
#include "vehicle_vwegolf.h"

#undef TAG
#define TAG "v-vwegolf"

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
}
