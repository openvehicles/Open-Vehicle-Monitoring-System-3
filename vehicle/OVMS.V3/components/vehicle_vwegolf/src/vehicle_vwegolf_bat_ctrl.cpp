/*
;    Project:       Open Vehicle Monitor System
;    Subproject:    Integrate VW e-Golf — BatteryControl: remote climate + charge
;
;    (C) 2026  Jona Wagner <jona@jonawagner.me>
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

#include "vehicle_vwegolf_bat_ctrl.h"

#include <cstdio>   // snprintf — compose the per-operation failure notification
#include <cstring>  // memcmp / memcpy — status change detection

#include "metrics_standard.h"
#include "ovms_log.h"
#include "ovms_notify.h"  // MyNotify — user notification for the climate outcome

#undef TAG
#define TAG "v-vwegolf"

// BC_TIMER_LIST: seconds to collect the BCU's periodic timer-table broadcast before publishing. The
// records arrive as a HEARTBEAT burst (one slot/sec) that REPEATS only every ~11-13 s (measured), so
// the window must span more than one broadcast period — 5 s missed the burst entirely (mask seen, no
// records). Early-completion (all slots + mask) still finishes a lucky wake in a few seconds.
static constexpr uint8_t kTimerCollectSecs = 15;

// Module time in ms: receive time for the BAP reassemblers (their 500 ms inter-frame timeout) and the
// NM wake frame's timing.
static uint32_t BapNowMs() {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

// Why OVMS does not send a start (see StartCheckBegin), or why the car refused it. Goes into the alert.
static const char* const kIgnitionOnText = "the ignition is on";
static const char* const kUnpluggedText  = "the charge cable is not plugged in";
static const char* const kUnlockedText   = "the charge cable is not locked";
static const char* const kNoPowerText    = "no power from the charging station";

// ---------------------------------------------------------------------------
// Command entry
// ---------------------------------------------------------------------------

// Notification subtype for a command's alerts: charge commands on xvg.charge, everything else (climate,
// window heating) on xvg.climate.
const char* VWeGolfBatteryControl::AlertSubtype(BcOp op) {
    return (op == BC_CHARGE || op == BC_SET_CURRENT) ? "xvg.charge" : "xvg.climate";
}

bool VWeGolfBatteryControl::Refuse(BcOp op, const char* why) {
    char msg[128];
    snprintf(msg, sizeof(msg), "%s refused: %s", OpName(op), why);
    ESP_LOGW(TAG, "%s", msg);
    MyNotify.NotifyString("alert", AlertSubtype(op), msg);
    return false;
}

bool VWeGolfBatteryControl::RefuseBusy(BcOp op) {
    // One command at a time: profile 0 is a single shared scratchpad, so a second command would
    // re-arm it under the first one's trigger. The OCU queues; we refuse and say so.
    // In CP_DONE the other command has its result (a console command has already shown it) and is only
    // releasing the bus wake, for up to ~2 s.
    const char* state = m_phase == CP_DONE ? "still finishing — try again in a few seconds"
                                           : "still running — try again shortly";
    char why[96];
    snprintf(why, sizeof(why), "a %s command is %s", OpName(), state);
    return Refuse(op, why);
}

bool VWeGolfBatteryControl::StartRemote(BcOp op, bool enable, uint16_t param) {
    // As the OCU does: no remote start with the ignition on. Checked before the wake, so nothing is sent.
    if (enable && isTriggerOp(op) && IgnitionOn()) return Refuse(op, kIgnitionOnText);
    if (!Busy()) return Begin(op, enable, param);
    // A repeat of the command in flight, while it can still succeed or after it has: not started again,
    // its own outcome follows. After a failure (CP_DONE, not confirmed) it is refused like any other
    // command, so the caller doesn't get Success for a command that has failed.
    const bool live = m_phase != CP_DONE || m_confirmed;
    if (live && op == m_op && enable == m_enable && (uint8_t)param == m_param) {
        ESP_LOGI(TAG, "%s %s: the same command is already running — not started again", OpName(op),
                 enable ? "ON" : "OFF");
        return true;
    }
    return RefuseBusy(op);
}

bool VWeGolfBatteryControl::Climate(bool enable) {
    return StartRemote(BC_CLIMATE, enable, 0);
}

bool VWeGolfBatteryControl::WindowHeat(bool enable, uint8_t windows) {
    windows &= bap::egolf::PO2_WINDOW_HEATERS;
    if (windows == 0) return false;
    return StartRemote(BC_WINDOW_HEAT, enable, windows);
}

bool VWeGolfBatteryControl::Charge(bool enable) {
    // Charge STOP is op-specific: it works only with profile 0 armed to charge (0x01), which clears
    // the climate bits — so stopping charge while climate is running would disrupt climate. Block it
    // (stop climate first). Climate stop is unaffected and stays allowed.
    if (!enable && StandardMetrics.ms_v_env_hvac->AsBool()) {
        ESP_LOGW(TAG, "Charge STOP blocked: climate is on (would disrupt it — stop climate first)");
        MyNotify.NotifyString("alert", "xvg.charge",
                              "Can't stop charging while climate is on — stop climate first");
        return false;
    }
    return StartRemote(BC_CHARGE, enable, 0);
}

bool VWeGolfBatteryControl::SetChargeCurrent(uint16_t amps) {
    // Any whole amp value from 2 to 32 is written as requested — the car charges with values outside the
    // steps its own UI offers. clampMaxCurrent keeps the value in that range and enforces the 0x20 hard cap
    // (again capped in SendArm) — a maxCurrent above 0x20 bricks the car's charging until a factory reset.
    return StartRemote(BC_SET_CURRENT, /*enable=*/true, bap::egolf::clampMaxCurrent(amps));
}

bool VWeGolfBatteryControl::ListProfiles() {
    // Read-only profile-array fetch (BC_LIST): wake -> handshake -> GET -> capture ALL profiles, then
    // stop. No arm, no trigger, no profile write of any kind. Refused while another BatteryControl
    // command is in flight (one at a time; see BcOp) so it can't stomp an active climate/charge run.
    if (Busy()) {
        ESP_LOGW(TAG, "ListProfiles refused: a BatteryControl command is already in flight");
        return false;
    }
    return Begin(BC_LIST, /*enable=*/false, 0);
}

uint8_t VWeGolfBatteryControl::GetProfiles(bap::egolf::Profile* out, uint8_t maxOut) const {
    uint8_t n = m_profile_count < maxOut ? m_profile_count : maxOut;
    for (uint8_t i = 0; i < n; i++) out[i] = m_profiles[i];
    return n;
}

bool VWeGolfBatteryControl::SetProfile(uint8_t pos, const ProfileEdit& edit) {
    // RMW one profile: wake -> handshake -> GET the array -> overwrite ONLY the flagged fields of the
    // profile at `pos`, keeping every other byte + the name -> write it back. NO trigger (settings edit).
    if (edit.fields == 0) return false;                 // nothing to write
    if (pos >= kMaxProfiles) return false;              // absurd position (CLI already bounds 0..3)
    if (Busy()) {
        ESP_LOGW(TAG, "SetProfile refused: a BatteryControl command is already in flight");
        return false;
    }
    m_prof_set_pos = pos;
    m_prof_edit    = edit;
    return Begin(BC_PROFILE_SET, /*enable=*/false, 0);
}

// ---------------------------------------------------------------------------
// Departure timers — command entry points
// ---------------------------------------------------------------------------

bool VWeGolfBatteryControl::ListTimers() {
    if (Busy()) {
        ESP_LOGW(TAG, "ListTimers refused: a BatteryControl command is already in flight");
        return false;
    }
    return Begin(BC_TIMER_LIST, /*enable=*/false, 0);
}

bool VWeGolfBatteryControl::SetTimer(uint8_t slot, const bap::egolf::Timer& t) {
    if (slot < 1 || slot > kNumTimers) return false;
    if (Busy()) {
        ESP_LOGW(TAG, "SetTimer refused: a BatteryControl command is already in flight");
        return false;
    }
    m_timer_slot  = slot;
    m_timer_write = t;
    return Begin(BC_TIMER_SET, /*enable=*/true, 0);
}

bool VWeGolfBatteryControl::EnableTimer(uint8_t slot, bool enable) {
    if (slot < 1 || slot > kNumTimers) return false;
    if (Busy()) {
        ESP_LOGW(TAG, "EnableTimer refused: a BatteryControl command is already in flight");
        return false;
    }
    m_timer_slot = slot;
    return Begin(BC_TIMER_ENABLE, enable, 0);  // mask-only RMW, no record write
}

uint8_t VWeGolfBatteryControl::GetTimers(bap::egolf::Timer* out, uint8_t maxOut,
                                         uint8_t& enabledMask, bool* seen) const {
    uint8_t n = kNumTimers < maxOut ? kNumTimers : maxOut;
    for (uint8_t i = 0; i < n; i++) {
        out[i] = m_timers[i];
        if (seen) seen[i] = m_timer_seen[i];
    }
    enabledMask = m_timer_mask;
    return n;
}

const char* VWeGolfBatteryControl::OpName(BcOp op) {
    switch (op) {
        case BC_CLIMATE:      return "Climate";
        case BC_CHARGE:       return "Charge";
        case BC_SET_CURRENT:  return "SetChargeCurrent";
        case BC_LIST:         return "ListProfiles";
        case BC_PROFILE_SET:  return "SetProfile";
        case BC_TIMER_LIST:   return "ListTimers";
        case BC_TIMER_SET:    return "SetTimer";
        case BC_TIMER_ENABLE: return "TimerEnable";
        case BC_WINDOW_HEAT:  return "WindowHeat";
    }
    return "BatteryControl";
}

bool VWeGolfBatteryControl::Begin(BcOp op, bool enable, uint16_t param) {
    m_op = op;  // first, so OpName() / isTriggerOp() below describe the new command
    if (op == BC_SET_CURRENT)
        ESP_LOGI(TAG, "BatteryControl SetChargeCurrent -> %u A", (unsigned)param);
    else if (op == BC_PROFILE_SET)
        ESP_LOGI(TAG, "BatteryControl SetProfile pos %u (fields 0x%02x)", m_prof_set_pos,
                 m_prof_edit.fields);
    else if (op == BC_TIMER_LIST)
        ESP_LOGI(TAG, "BatteryControl ListTimers");
    else if (op == BC_TIMER_SET)
        ESP_LOGI(TAG, "BatteryControl SetTimer slot %u", m_timer_slot);
    else if (op == BC_TIMER_ENABLE)
        ESP_LOGI(TAG, "BatteryControl %s timer %u", enable ? "Enable" : "Disable", m_timer_slot);
    else if (op == BC_WINDOW_HEAT)
        ESP_LOGI(TAG, "BatteryControl WindowHeat %s (windows 0x%02x)", enable ? "ON" : "OFF", (unsigned)param);
    else if (isTriggerOp())
        ESP_LOGI(TAG, "BatteryControl %s %s", OpName(), enable ? "ON" : "OFF");
    else
        ESP_LOGI(TAG, "BatteryControl %s", OpName());  // BC_LIST
    // Non-colliding path (independent of the OCU 0x5A7 heartbeat): assert a spare-node NM wake
    // to bring up the comfort/EV cluster; the actual BAP command runs event-driven from
    // IncomingBapStatus as the BCU responds. The wake is held only as a short bridge in Ticker1
    // — once the BCU accepts the command it and the cluster sustain their own NM. No OCU
    // impersonation (which risks the OCU-collision DTCs U001100/U120100 seen on a car with an OCU).
    m_param         = (uint8_t)param;
    m_enable        = enable;
    // Auto-apply: a SetChargeCurrent issued WHILE a charge is running must re-fire the start after
    // the profile write, or the running charge keeps its old current (it ignores later profile edits).
    // When no charge is running, stay write-only (don't kick off a charge from a settings change).
    m_apply         = (op == BC_SET_CURRENT) && StandardMetrics.ms_v_charge_inprogress->AsBool();
    m_confirmed     = false;
    m_refused       = false;
    m_trigger_answered = false;
    if (op == BC_WINDOW_HEAT) {                    // a newer window heating command replaces an old note
        m_heat_note_secs = 0;
        m_heat_note_missing = 0;
    }
    m_cs_since_begin = false;
    m_processing    = false;
    m_armed_op      = 0;
    m_armed_op2     = 0;
    m_error         = false;
    m_error_code    = -1;
    m_tx_fail       = false;
    m_have_profile0 = false;
    m_arm_skipped   = false;
    m_seen_unlocked = false;
    m_start_cause   = nullptr;
    m_no_power      = false;
    m_bcu_seen      = false;
    m_list_state    = isCliOp() ? LIST_PENDING : LIST_NONE;  // CLI read/write ops publish PENDING to poll
    m_profile_count = 0;
    // Timer collection state (the pending write fields m_timer_slot/write are set by the caller
    // BEFORE Begin and must NOT be reset here).
    // The timer cache (m_timers / m_timer_mask / m_timer_seen) PERSISTS across commands and sleep — it
    // is filled continuously by UpdateTimerCache from ambient broadcasts. Only reset command progress.
    m_timer_target_mask = 0;
    m_timer_record  = TR_NOT_SENT;
    m_timer_retried = false;
    m_timer_resent  = false;
    m_timer_other_answers = 0;
    m_collect_secs = 0;
    m_phase         = CP_WAKE;
    m_phase_secs    = 0;
    m_wake_hold     = VWEGOLF_BATCTRL_WAKE_SECS;
    m_nm.Start(NmReason(op, enable), BapNowMs());
    // Kick the wake now. The first frame on a sleeping bus is never acknowledged (the driver drops it
    // once error-passive), but its retries wake the transceivers, so the same frame 50 ms later gets
    // through. Sending both here, not from Ticker1, keeps the wake independent of the tick: a command
    // run over MQTT blocks the network task, and the tick with it, while it waits for its result.
    // Ticker1 then sustains the wake; the BCU's first reply kicks off the BAP in the CAN RX path.
    SendNmWake();
    vTaskDelay(pdMS_TO_TICKS(50));
    SendNmWake();
    return true;
}

vwegolf_nm::Reason VWeGolfBatteryControl::NmReason(BcOp op, bool enable) {
    // The OCU's wake reason for the matching remote function. The OCU never wakes the car just to read
    // profiles or timers, so the read-only lists use the reason of the matching change.
    using namespace vwegolf_nm;
    switch (op) {
        case BC_CLIMATE:      return enable ? REASON_START_CLIMATE : REASON_STOP_CLIMATE;
        case BC_CHARGE:       return enable ? REASON_START_CHARGE : REASON_STOP_CHARGE;
        case BC_SET_CURRENT:  return REASON_SETTINGS;
        case BC_LIST:
        case BC_PROFILE_SET:  return REASON_PROFILES;
        case BC_TIMER_LIST:
        case BC_TIMER_SET:
        case BC_TIMER_ENABLE: return REASON_TIMERS;
        case BC_WINDOW_HEAT:  return enable ? REASON_START_HEATING : REASON_STOP_HEATING;
    }
    return REASON_STATUS;
}

// ---------------------------------------------------------------------------
// Per-second tick: NM-wake bridge + lost-reply backstop (NOT the primary driver)
// ---------------------------------------------------------------------------

void VWeGolfBatteryControl::Ticker1(bool bus_alive) {
    if (m_cs_age < 0xFF) m_cs_age++;  // ClimateState freshness (owns v.e.hvac while fresh)
    SendHeldAbort(m_cs_abort, false);  // climate / seat + window heating abort notifications
    SendHeldAbort(m_hs_abort, true);
    HeatNoteTick();

    // The clima ECU (0x5EA) and the BCU (0x17332510) go silent once the bus sleeps and so
    // can't refresh HVAC; clear it as a backstop so climate doesn't read "on" forever after
    // conditioning ends and the car sleeps.
    if (!bus_alive) StandardMetrics.ms_v_env_hvac->SetValue(false);

    // BCU status: reset once nothing has been heard from the BCU on EITHER bus for a while. Not on KCAN
    // sleep alone: during AC charging KCAN sleeps but the BCU keeps reporting on FCAN.
    if (m_status_age < 0xFF) m_status_age++;
    if (m_status_age >= kStatusSilentSecs && !m_status_cleared) ClearStatus();

    if (m_phase == CP_IDLE || m_wake_hold == 0) {
        return;
    }

    SendNmWake();  // ~1 Hz: repeats the (first, unacknowledged) wake frame and holds the bus

    m_phase_secs++;
#if VWEGOLF_BATCTRL_RETRY_ENABLED
    // Lost-reply backstop: the sequence is normally advanced by the BCU's replies
    // (IncomingBapStatus). Only if a reply never arrives (a dropped frame) is the current step
    // re-sent. This is NOT a blind per-tick resend — once confirmed it stops, and profile 0
    // is armed exactly once (re-arming mid-start resets the BCU and stretches the confirmation).
    // Profile-array replies (profile 0 read, arm ack, and the write echo a profile edit or a charge current
    // change without a running charge waits for in CP_CONFIRM) get longer; timer reads keep the short nudge.
    // (In CP_CONFIRM, everything but a timer write or a trigger waits for a profile write echo.)
    const bool array_reply = m_phase == CP_ARM_WAIT || (m_phase == CP_PROFILE && !isTimerOp()) ||
                             (m_phase == CP_CONFIRM && !isTimerOp() && !SendsTrigger());
    const uint8_t retry_secs = array_reply ? VWEGOLF_BATCTRL_ARRAY_REPLY_SECS : VWEGOLF_BATCTRL_RETRY_SECS;
    if (!m_confirmed && m_phase_secs >= retry_secs) {
        m_phase_secs = 0;
        switch (m_phase) {
            case CP_HANDSHAKE:
                SendHandshake();  // ack lost — re-open the channel; do NOT GET until it's acked
                break;
            case CP_PROFILE:
                if (isTimerOp()) {
                    // Re-send the timer GETs (the periodic HEARTBEAT broadcast also fills the cache).
                    // BC_TIMER_LIST finalizes on the collection window (below); SET/ENABLE advance in
                    // HandleTimerStatus once the enable mask is heard.
                    SendTimerReads();
                    break;
                }
                if (m_have_profile0) {
                    if (m_op == BC_PROFILE_SET) {
                        // Base captured but the field write's TX failed — re-send it; confirm on the echo.
                        if (SendProfileSetWrite()) m_phase = CP_CONFIRM;
                        break;
                    }
                    ArmAndAdvance();  // profile was read but the arm TX failed earlier — retry the arm
                } else {
                    // Re-request the profile array ONLY. Do NOT re-send the handshake here:
                    // registration is already complete, and re-registering every retry churns the
                    // BCU session (and puts a fresh GET right behind an un-acked handshake again).
                    // The profile-array reply drives the arm.
                    SendProfileGet();
                }
                break;
            case CP_ARM_WAIT:
                SendArm();  // arm-write echo lost — re-send the write; its echo releases the trigger
                break;
            case CP_TIMER_RECORD:
                // No report of the slot with the written values: the record or its echo was lost. Write
                // it again (same values, harmless if it did arrive) and also ask for the slot.
                m_timer_retried   = true;
                m_timer_resend_ms = BapNowMs();
                m_timer_resent    = SendTimerRecord();
                SendTimerGet(m_timer_slot);
                break;
            case CP_CONFIRM:
                // Re-fire the LAST step whose echo was lost. Timer set/enable is waiting on the
                // TimerState mask echo -> re-send the mask. Write-only SET_CURRENT is
                // waiting on its write echo -> re-write. Everything else (climate/charge, or SET_CURRENT
                // auto-apply past its re-trigger) is waiting on the 49 58 -> re-fire the trigger. Never
                // re-arm a climate/charge start (that resets the BCU's spin-up). A trigger the BCU
                // answers with Processing (39 58) is not re-sent: each Processing restarts this backstop.
                // Nor is a window heating trigger the BCU has answered: it now waits for the
                // heater state, and every trigger is another start attempt.
                if (isTimerOp()) SendTimerMask(m_timer_target_mask);
                else if (m_op == BC_PROFILE_SET) SendProfileSetWrite();  // re-send the field write
                else if (m_op == BC_SET_CURRENT && !m_apply) SendArm();
                else if (!m_trigger_answered) {
                    // No Processing for the whole backstop time (it arrives every ~300 ms while the BCU
                    // works): it has stopped. A Processing for the re-sent trigger sets the flag again.
                    m_processing = false;
                    SendTrigger(m_enable);
                }
                break;
            default:  // CP_WAKE: keep NM-waking until the BCU is heard; CP_DONE: nothing
                break;
        }
    }
#else
    // Single-shot mode (VWEGOLF_BATCTRL_RETRY_ENABLED == 0): no re-send. Each step is fired exactly
    // once by IncomingBapStatus; if a reply is lost the command simply times out at the wake-window
    // cap. This distinguishes a slow BCU from a bus-swallowed frame. (m_phase_secs still counts, just
    // unused here.)
    (void)m_phase_secs;
#endif

    if (m_phase == CP_START_CHECK) StartCheckTick();

    // BC_TIMER_LIST collection window: the BCU dribbles the timer records + mask over a few seconds
    // after the wake. Once the window elapses, publish whatever arrived (a never-programmed slot may
    // not broadcast, so we don't wait for all four). If nothing arrived, stay PENDING and let the
    // wake-window terminal outcome mark it FAILED.
    if (m_op == BC_TIMER_LIST && m_phase == CP_PROFILE && ++m_collect_secs >= kTimerCollectSecs) {
        bool any_seen = m_timer_mask_seen;
        for (uint8_t i = 0; i < kNumTimers; i++) if (m_timer_seen[i]) any_seen = true;
        if (any_seen) {
            m_confirmed  = true;
            m_list_state = LIST_READY;
            m_phase      = CP_DONE;
            if (m_wake_hold > 1) m_wake_hold = 1;
            ESP_LOGI(TAG, "timer list read: mask 0x%x (collection window)", m_timer_mask);
        }
    }

    // Not counted down during the start check (it ends by itself): the car can take 10 s to answer the start.
    if (m_wake_hold > 0 && m_phase != CP_START_CHECK) m_wake_hold--;
    if (m_wake_hold == 0) {
        // Terminal outcome (fires once): release the NM. Success needs no separate notification
        // (climate is reflected in ms_v_env_hvac, charge on 0x594); on failure it notifies with the
        // distinguished cause so a remote user knows what happened.
        const char* what = OpName();
        if (m_confirmed) {
            ESP_LOGI(TAG, "%s %s confirmed — releasing NM, cluster self-sustains", what,
                     (isCliOp() || m_op == BC_SET_CURRENT) ? "" : (m_enable ? "ON" : "OFF"));
        } else if (isCliOp()) {
            // Console read/write op: the CLI command reports the failure to its own writer, so don't
            // push a user notification (climate/charge notify because they're remote fire-and-forget).
            if (m_op == BC_TIMER_SET || m_op == BC_TIMER_ENABLE) {
                // The write may have arrived with only its answer lost, so the cached mask (SET: and slot)
                // can be old: a list would show it as the car's, and the next mask RMW would undo the
                // change. Forget it, the next command asks the car.
                if (m_op == BC_TIMER_SET) m_timer_seen[m_timer_slot - 1] = false;
                m_timer_mask_seen = false;
            }
            m_list_state = LIST_FAILED;
            ESP_LOGW(TAG, "%s FAILED — releasing NM (no response / not confirmed)", what);
        } else {
            char reason[160], rejected[96];
            // Every command (ON, OFF, SET_CURRENT) reads profile 0 first to arm the matching op, so a
            // missing read is always a valid failure cause.
            const char* cause =
                m_start_cause ? m_start_cause
                : m_refused && isStart() && m_no_power && bap::egolf::operationNeedsMains(m_armed_op)
                            ? kNoPowerText
                : m_refused ? "not started by the car (it processed the start and reported it failed)"
                : RejectionText(rejected, sizeof(rejected)) ? rejected
                : m_tx_fail ? "CAN transmit error (try 'can can3 reset')"
                : m_trigger_answered
                            ? (m_enable ? "not started by the car (the heater did not come on)"
                                        : "not stopped by the car (the heater is still on)")
                : m_processing ? "the car was still processing it when OVMS stopped waiting"
                : !m_have_profile0
                            ? "could not read the vehicle's profile (no response)"
                            : "no response from ECU (timeout)";
            snprintf(reason, sizeof(reason), "%s command failed: %s", what, cause);
            ESP_LOGE(TAG, "%s FAILED — releasing NM: %s", what, reason);
            MyNotify.NotifyString("alert", AlertSubtype(m_op), reason);
        }
        if (bus_alive) SendNmRelease();  // withdraw the wake request, as the OCU does
        m_phase = CP_IDLE;
    }
}

// ---------------------------------------------------------------------------
// Incoming frames — the BCU's replies DRIVE the state machine
// ---------------------------------------------------------------------------

void VWeGolfBatteryControl::IncomingBapStatus(const CAN_frame_t* p_frame) {
    // BatteryControl FSG status stream on 0x17332510 (LSG 0x25). Any frame here means the BCU's
    // BAP layer is up and its receive path is working (it received the module's TX), so it both
    // opens the command and clears a transient TX-fail. The reply telegrams then step the sequence:
    // profile array -> arm+trigger, OperationMode echo -> confirm.
    //
    // The reassembler needs no reset per command: it drops a message whose frames were lost (index
    // gap, 500 ms gap or a new start on its group), so leftovers from an earlier wake can't take
    // the profile-array reply's continuations.
    if (!m_bcu_seen) {
        for (auto& s : m_status_seen) s.len = 0;  // log each status once per command, even if unchanged
    }
    m_bcu_seen = true;

    const uint8_t* d = p_frame->data.u8;
    bap::Element el;
    if (!m_bap_asm.feed(p_frame->MsgID, d, p_frame->FIR.B.DLC, el, BapNowMs()) ||
        el.lsg != bap::egolf::kLsg) {
        return;
    }
    m_tx_fail = false;  // the BCU is answering, so the transmit path is healthy

    HandleAmbientStatus(el);  // timer cache + status properties (passive, any phase)

    // The OperationMode echo "49 58 <flag>" is the immediate-operation on/off state — reflect it on
    // EVERY such frame, in any phase (including the very first frame, which also opens the handshake
    // below). It maps to HVAC ONLY for a climate command: the SAME echo also confirms a CHARGE
    // start (profile 0 armed for charge), which must NOT touch ms_v_env_hvac (charge state comes
    // from 0x594). Confirming the command itself is done later, once CP_CONFIRM is reached.
    const bool opmode = el.opcode == bap::OP_STATUS &&
                        el.func == bap::egolf::FUNC_OPERATION_MODE && el.bodyLen >= 1;
    if (opmode) {
        if (m_phase != CP_DONE) m_error = false;  // a good status supersedes a transient error, but
                                                  // never un-fails a command already aborted on error
        if (m_op == BC_CLIMATE) {
            bool hvac_on = el.body[0] != 0;
            StandardMetrics.ms_v_env_hvac->SetValue(hvac_on);
            ESP_LOGI(TAG, "BatteryControl OperationMode 49 58 %02x -> HVAC %s", el.body[0],
                     hvac_on ? "ON" : "OFF");
        } else {
            ESP_LOGI(TAG, "BatteryControl OperationMode 49 58 %02x", el.body[0]);
        }
    }
    // "39 58" = the BCU's Processing indication for the OperationMode method: it has accepted the
    // trigger and is working on it. Its Result (49 58) then tells success (01) or failure (00).
    // Each Processing restarts the lost-reply backstop: the trigger arrived, so it is not re-sent
    // while the BCU works on it. The OCU sends 29 58 exactly once and never re-sends it during
    // Processing (baphandler bap_handle_immediately_control_stm); the BCU times its answer from the
    // first trigger anyway (refusals at 10.0 s, successes at 4-5 s) [WIRE].
    // Only while a trigger of ours is in flight: other commands wait in CP_CONFIRM for a write echo. The
    // indication carries no client id, so one for another client's trigger at the same time counts too.
    if (el.opcode == bap::OP_HEARTBEAT && el.func == bap::egolf::FUNC_OPERATION_MODE &&
        m_phase == CP_CONFIRM && SendsTrigger()) {
        m_processing = true;
        m_phase_secs = 0;
    }

    // First contact: the BCU's BAP layer is up. Send the channel-open handshake ONCE and then
    // WAIT for its ack before issuing any function GET. This ordering is essential: the BCU
    // silently DROPS a func GET that arrives before it has acked registration (confirmed on-car).
    // A GET issued directly after the handshake, before the "49 41"/"49 42" ack lands, is dropped
    // every cycle. Do NOT act further on this frame; the handshake ack (below) advances the
    // sequence.
    if (m_phase == CP_WAKE) {
        SendHandshake();
        m_phase = CP_HANDSHAKE;
        m_phase_secs = 0;
        return;
    }

    // Handshake ack: the BCU replied to the channel-open GETs — "49 41" (func 0x01 GetAll, the
    // registration data) or "49 42" (func 0x02 BapConfig). Either means registration is complete, so
    // NOW read profile 0 — for ON, OFF, and SET_CURRENT alike. STOP is OP-SPECIFIC (a charge stop
    // only works with profile 0 armed to charge; confirmed on-car), so OFF must arm the matching op
    // before the stop trigger, just like ON arms it before the start.
    if (m_phase == CP_HANDSHAKE && el.opcode == bap::OP_STATUS &&
        (el.func == bap::egolf::FUNC_BAP_GETALL || el.func == bap::egolf::FUNC_BAP_CONFIG)) {
        if (isTimerOp()) SendTimerReads();  // GET what the persistent cache lacks (the broadcast
                                            // fills it too)
        else             SendProfileGet();  // read profile 0 -> arm the matching op -> trigger
        m_phase = CP_PROFILE;
        m_phase_secs = 0;
        m_collect_secs = 0;
        // Act on the persistent cache right away (no ~13 s broadcast wait): finish a list if the cache
        // is already complete, or issue the set/enable write if the enable mask is already cached. If
        // the cache is still empty (never heard a broadcast), these are no-ops and we wait as before.
        if (m_op == BC_TIMER_LIST)                                    TimerListMaybeComplete();
        else if (m_op == BC_TIMER_SET || m_op == BC_TIMER_ENABLE)     TimerWriteMaybeStart();
        return;
    }

    // Departure-timer read-back: TimerState mask (func 0x13) + per-slot records (func 0x14..0x17), as
    // a write echo (STATUS 49 5x) or the BCU's periodic table broadcast (HEARTBEAT 39 5x). Drives the
    // in-flight timer command (collect for list; RMW-write + confirm for set/enable). Placed before the
    // profile-array block; timer funcs never match FUNC_PROFILES_ARRAY (0x19) so the two never overlap.
    if (isTimerOp() && (el.opcode == bap::OP_STATUS || el.opcode == bap::OP_HEARTBEAT)) {
        HandleTimerStatus(el);
        return;
    }

    if (el.opcode == bap::OP_ERROR) {
        // Only for a command in flight: with none (or one already finished) an error is a late answer or
        // one to another client's request, and setting CP_DONE here would never be reset (Ticker1 is
        // idle) and would block every later command.
        if (m_phase == CP_IDLE || m_phase == CP_DONE) return;
        // PlugState is only read (StartCheckBegin): an error there is no answer, not a refused command.
        if (el.func == bap::egolf::FUNC_PLUG_STATE) return;
        // A BAP ERROR is a DEFINITIVE rejection (e.g. charge not possible when unplugged), NOT a
        // dropped reply — so STOP immediately: end the command and do NOT keep re-firing the trigger
        // (the Ticker1 backstop retries only while the phase is live; CP_DONE stops it). Retrying
        // past a rejection would keep hammering the BCU and could then falsely confirm on a stray
        // later echo. Ticker1's terminal outcome notifies the failure and releases the wake bridge.
        // After a retry the error can be for the second record or for the GET sent with it, while the car
        // stored the first one: then it stays TR_SENT.
        if (m_phase == CP_TIMER_RECORD && !m_timer_retried &&
            bap::egolf::timerSlotForFunc(el.func) == m_timer_slot)
            m_timer_record = TR_REFUSED;
        m_error = true;
        m_error_code = (el.bodyLen >= 1 && el.body != nullptr) ? el.body[0] : -1;
        FailCommand();
        if (m_error_code >= 0) {
            char name[48];
            bap::egolf::bapErrorName((uint8_t)m_error_code, name, sizeof(name));
            ESP_LOGW(TAG, "BatteryControl BAP ERROR (func 0x%02X) code 0x%02X (%s) — rejected; aborting (no retry)",
                     el.func, (unsigned)m_error_code, name);
        } else {
            ESP_LOGW(TAG, "BatteryControl BAP ERROR (func 0x%02X), no code — rejected; aborting (no retry)",
                     el.func);
        }
        return;
    }

    if (opmode) {
        // The "49 58" echo confirms a climate/charge START/STOP, OR a SetChargeCurrent auto-apply
        // (which re-fired the start). A write-only SET_CURRENT has no trigger and confirms on its
        // write echo instead (array handler below). Match the flag to the request.
        if (!SendsTrigger() || m_phase != CP_CONFIRM) return;
        const bool match = (el.body[0] != 0) == m_enable;
        // A START the BCU processed and then reported as failed (Processing 39 58, Result 49 58 00), e.g. a
        // front-window-only start, which the car cuts after 5 s [WIRE]. Requires the Processing indication,
        // so a stale "49 58 00" can't fail a good start.
        const bool refused = m_enable && !match && m_processing;
        m_processing = false;  // the Result ends the Processing, whichever way it went
        if (match && isHeatOp()) {
            // Window heating: the echo only shows that the trigger arrived (no re-send); the
            // heater state in ClimateState confirms it (HeatConfirmMaybe).
            m_trigger_answered = true;
        } else if (refused) {
            // Stop: re-firing the trigger would only repeat the attempt (each one pulsed the windscreen).
            m_refused = true;
            FailCommand();
            ESP_LOGW(TAG, "%s START not completed: the BCU processed it and answered 49 58 00 — not retrying",
                     OpName());
        } else if (match) {
            m_confirmed = true;
            m_phase = CP_DONE;
            if (m_wake_hold > 2) m_wake_hold = 2;  // release soon, small grace
        }
        return;
    }

    if (m_phase == CP_START_CHECK && el.func == bap::egolf::FUNC_PLUG_STATE &&
        (el.opcode == bap::OP_STATUS || el.opcode == bap::OP_HEARTBEAT)) {
        StartCheckPlug(el.body, el.bodyLen);
        return;
    }

    if (el.opcode == bap::OP_STATUS && el.func == bap::egolf::FUNC_PROFILES_ARRAY) {
        // Profile-array status "49 59". While waiting to arm, read back the global "Optionen"
        // record (pos 0) and arm it, then trigger — all off this reply, no tick wait. The arm
        // keeps every stored byte (temp, min charge, current, name, and the "Climatise on battery
        // power" bit) and only makes the operation deterministically climate.
        //
        // Match the module's OWN reply. The leading byte is [asgId:4|txn:4]; the BCU echoes it as-is
        // for a GET reply (0x3X) or with bit7 set for a SET reply (0xbX = 0x3X|0x80). Mask bit7 and
        // match asgId == kAsgIdOvms — the module's own distinct client id (0x3). Because the GET is
        // issued only AFTER the handshake ack, the BCU answers this ranged GET directly (0x3X reply),
        // so the read works while already awake too, with no dependence on the OCU's ambient id-2
        // polls (which are silent when the car never slept). The MIB (0x1x) and OCU (0x2x/0xax)
        // replies are ignored entirely.
        //
        // Guard the body read: a short "49 59" (DLC 2) or a segmented start declaring a zero-length
        // body both reassemble to bodyLen 0 / body == nullptr, so reading body[0] would dereference
        // null and crash the RX task on a single malformed/glitched comfort-bus frame. Nothing here
        // is actionable without at least the leading [asgId|txn] byte, so drop it.
        if (el.bodyLen < 1 || el.body == nullptr) return;
        const uint8_t lead = el.body[0];
        if (((lead >> 4) & 0x07) != bap::egolf::kAsgIdOvms) return;
        LogArmedProfile(el);  // log-only: does profile 0 hold what we armed?

        // The module's SET reply (arm/write echo — bit7 set, 0xbX). This is the BCU ACKING that the
        // profile-0 write actually LANDED; only now is it safe to act on the newly-written op.
        if (lead & 0x80) {
            // BC_PROFILE_SET: the profile-field write landed -> the edit is committed. No trigger; the
            // write IS the whole command, so confirm here (mirrors the idle SET_CURRENT write echo).
            if (m_op == BC_PROFILE_SET) {
                if (m_phase == CP_CONFIRM) {
                    m_confirmed  = true;
                    m_list_state = LIST_READY;
                    m_phase      = CP_DONE;
                    if (m_wake_hold > 2) m_wake_hold = 2;
                    ESP_LOGI(TAG, "SetProfile %u written — BCU echoed 49 59 %02x", m_prof_set_pos, lead);
                }
                return;
            }
            // SET_CURRENT: the write landed -> reflect the applied limit (the read-back left it
            // untouched, so there's no jump-back).
            if (m_op == BC_SET_CURRENT) {
                StandardMetrics.ms_v_charge_climit->SetValue((float)m_param, Amps);
                if (m_apply && m_phase == CP_ARM_WAIT) {
                    // Auto-apply: re-fire the start so the RUNNING charge re-reads the profile and
                    // picks up the new current. Confirm on the 49 58 echo (like a charge start).
                    ESP_LOGI(TAG, "SetChargeCurrent %u A written — re-applying to running charge", m_param);
                    SendTrigger(true);
                    m_phase = CP_CONFIRM;
                    m_phase_secs = 0;
                    return;
                }
                if (!m_apply && m_phase == CP_CONFIRM) {  // idle: the write IS the whole command
                    m_confirmed = true;
                    m_phase = CP_DONE;
                    if (m_wake_hold > 2) m_wake_hold = 2;
                    ESP_LOGI(TAG, "SetChargeCurrent %u A written — BCU echoed 49 59 %02x", m_param, lead);
                    return;
                }
                return;
            }
            // Climate/charge/heat: the arm write is acked -> NOW fire the trigger, so it runs the
            // settled, newly-armed op instead of racing the multi-frame write and running the STALE op.
            if (isTriggerOp() && m_phase == CP_ARM_WAIT) {
                ESP_LOGI(TAG, "arm write acked (49 59 %02x) — triggering", lead);
                SendTrigger(m_enable);
                m_phase = CP_CONFIRM;
                m_phase_secs = 0;
                return;
            }
            return;  // stray / duplicate SET echo
        }

        // GET reply (0x3X) in the read phase: decode the profile array.
        if (m_phase == CP_PROFILE && !m_have_profile0 && el.bodyLen >= 6) {
            bap::egolf::Profile profs[kMaxProfiles];
            bap::egolf::ArrayResult ares;
            size_t n = bap::egolf::decodeProfileArray(el.body, el.bodyLen, profs, kMaxProfiles, &ares);
            // Only full RA0 records can be listed or used as the arm / edit base: a compact RA6 array has
            // no temperature, name or other fields. Our GET asks for RA0; wait for that reply.
            if (ares.recordAddr != 0) return;

            // BC_LIST: read-only dump — capture ALL decoded profiles and finish. No arm, no trigger,
            // no profile write of any kind. This is the safe read path `xvg charge profile list` uses;
            // it's also the on-car instrument for confirming the per-profile target-SoC decode.
            if (m_op == BC_LIST) {
                if (n == 0) return;  // nothing usable yet; the CP_PROFILE backstop re-issues the GET
                for (size_t i = 0; i < n; i++) m_profiles[i] = profs[i];
                m_profile_count = (uint8_t)n;       // store the count BEFORE publishing readiness
                m_have_profile0 = true;             // read done — ignore a duplicate / late reply
                m_confirmed     = true;             // terminal outcome = success (no failure notify)
                m_list_state    = LIST_READY;       // publish LAST: the command task reads this first
                m_phase         = CP_DONE;
                if (m_wake_hold > 2) m_wake_hold = 2;  // release the NM bridge soon
                ESP_LOGI(TAG, "profile list read: %u profile(s)%s", (unsigned)n,
                         ares.truncated ? " (more present, list truncated)" : "");
                return;
            }

            // BC_PROFILE_SET: find the target profile in the array, apply the edit, write it back. NO
            // trigger — a settings edit; confirm on the write echo (0xbX), like the idle SET_CURRENT.
            if (m_op == BC_PROFILE_SET) {
                for (size_t i = 0; !ares.malformed && i < n; i++) {
                    if (profs[i].position != m_prof_set_pos) continue;
                    m_prof_base = profs[i];
                    if (m_prof_base.nameTruncated) {
                        // Can't safely RMW: the read-back name overflowed kProfileMaxName, so re-encoding
                        // would write a SHORTER name and corrupt the record. Abort (fail fast, no write).
                        ESP_LOGW(TAG, "SetProfile: profile %u name too long to safely edit — aborting",
                                 m_prof_set_pos);
                        FailCommand();
                        return;
                    }
                    m_have_profile0 = true;  // base captured; a lost write echo is re-sent by the backstop
                    if (SendProfileSetWrite()) {
                        m_phase      = CP_CONFIRM;  // await the write echo (0xbX)
                        m_phase_secs = 0;
                    }  // else TX failed: stay CP_PROFILE (m_have_profile0 set) -> backstop re-writes
                    return;
                }
                // Loop finished without finding the target: not present in a fully-decoded (or malformed)
                // array -> fail fast rather than waiting out the whole wake window. A truncated read
                // (target maybe beyond maxOut — impossible for pos 0..3) falls to the backstop re-GET.
                if (ares.complete || ares.malformed) {
                    ESP_LOGW(TAG, "SetProfile: profile %u not found in the vehicle's array",
                             m_prof_set_pos);
                    FailCommand();
                }
                return;
            }

            for (size_t i = 0; !ares.malformed && i < n; i++) {
                if (profs[i].position == 0) {  // the global / immediate profile
                    m_profile0 = profs[i];
                    // Reflect the car's stored global-profile settings so the app shows real values
                    // (ms_v_charge_climit flows to the server-v2 status record automatically). Only
                    // the fields that are meaningful for profile 0: maxCurrent (the charge-current
                    // limit) and the pre-conditioning setpoint. This deliberately does NOT set
                    // ms_v_charge_limit_soc from targetChargeLevel — profile 0 (the global "Optionen"
                    // immediate profile) has no charge-to-SoC setting; that lives in the timer
                    // profiles 1-3 only, so its byte here is not a user charge limit.
                    //
                    // For a SetChargeCurrent command DON'T push the read-back (OLD) value here: the
                    // app has already optimistically shown the NEW value, and setting climit to the
                    // old one makes it visibly jump back then forward. Leave climit untouched; the
                    // write echo sets it to the NEW value on success, and on failure it stays at the
                    // old value (a natural rollback) — see the SET_CURRENT confirm + failure handling.
                    if (m_op != BC_SET_CURRENT)
                        StandardMetrics.ms_v_charge_climit->SetValue((float)m_profile0.maxCurrent, Amps);
                    if (m_profile0.temperatureRaw != 0xFF)  // 0xFF = unset/padding
                        StandardMetrics.ms_v_env_cabinsetpoint->SetValue(
                            bap::egolf::rawToTemp(m_profile0.temperatureRaw), Celcius);
                    // Set only now: with it, the Ticker1 backstop writes the arm without the start check,
                    // and setting the metrics above can let that task run.
                    m_have_profile0 = true;
                    // Window heating already as requested: done, with no arm and no trigger (see
                    // HeaterAlreadyAsRequested). A stop for an idle heater left the BCU in
                    // Processing with no Result for 25 s [WIRE]. Needs a ClimateState since the command
                    // began (the wake GetAll, which arrives before this reply, carries one); without one
                    // the command goes out as usual.
                    if (HeaterAlreadyAsRequested()) {
                        m_confirmed = true;
                        m_phase = CP_DONE;
                        if (m_wake_hold > 2) m_wake_hold = 2;
                        if (m_enable)
                            ESP_LOGI(TAG, "%s ON: the requested heaters already run (heaters 0x%02x) — nothing to start",
                                     OpName(), (unsigned)m_hs_heaters);
                        else
                            ESP_LOGI(TAG, "%s OFF: seat/window heating is not running (heater state %u) — nothing to stop",
                                     OpName(), (unsigned)m_hs_state);
                        break;
                    }
                    StartCheckBegin();  // then arm + trigger
                    break;
                }
            }
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Passive BCU status: PlugState (0x10) / ChargeState (0x11) / ClimateState (0x12)
// ---------------------------------------------------------------------------

void VWeGolfBatteryControl::IncomingFcanBapStatus(const CAN_frame_t* p_frame) {
    // FCAN copy of the BCU stream, only fed while KCAN sleeps (see OvmsVehicleVWeGolf::IncomingFrameCan2).
    // Passive: no m_bcu_seen / handshake / command progress — KCAN alone drives the commands.
    bap::Element el;
    if (!m_fcan_asm.feed(p_frame->data.u8, p_frame->FIR.B.DLC, el, BapNowMs()) ||
        el.lsg != bap::egolf::kLsg)
        return;
    HandleAmbientStatus(el);
}

void VWeGolfBatteryControl::HandleAmbientStatus(const bap::Element& el) {
    if (el.opcode != bap::OP_STATUS && el.opcode != bap::OP_HEARTBEAT) return;

    // Always keep the persistent timer cache current from ambient status/broadcast — even with no
    // command in flight — so a later set/list acts on it immediately instead of waiting for a fresh
    // broadcast. Timer funcs only (0x13 TimerState / 0x14..0x17 slots).
    if (el.func == bap::egolf::FUNC_TIMER_STATE || bap::egolf::timerSlotForFunc(el.func) != 0) {
        UpdateTimerCache(el);
        return;
    }

    // Passive status decode (any phase, no TX): PlugState / ChargeState / ClimateState from their own
    // status or heartbeat, and from the GetAll reply that answers every channel open, so the state is
    // known right at wake instead of after the next ~13 s heartbeat.
    const char* kind = el.opcode == bap::OP_HEARTBEAT ? "hb" : "status";
    if (el.func == bap::egolf::FUNC_PLUG_STATE || el.func == bap::egolf::FUNC_CHARGE_STATE ||
        el.func == bap::egolf::FUNC_CLIMATE_STATE) {
        const uint8_t idx = (uint8_t)(el.func - bap::egolf::FUNC_PLUG_STATE);
        m_status_ms[idx] = BapNowMs();
        m_status_heard[idx] = true;
        HandleStatusProperty(el.func, el.body, el.bodyLen, kind);
    } else if (el.func == bap::egolf::FUNC_BAP_GETALL && el.opcode == bap::OP_STATUS) {
        // Right after a BCU reset (a wake while not charging) the GetAll carries placeholders: PlugState
        // 0f 00 ("unplugged") and ChargeState with SOC 0xFF, sent AFTER the correct PlugState status
        // [WIRE: 1f 11 at +0.89 s after the wake, then the GetAll at +1.04 s]. A valid SOC marks
        // a real GetAll (wake while charging: 0f 11 + SOC 79 %); otherwise plug / charge wait for their
        // own status or heartbeat (+0.4 .. +13 s). ClimateState is still taken: it matched the heartbeats
        // at every wake, and HeaterAlreadyOff() needs it before the profile reply.
        //
        // The BCU also sends a GetAll on its own right after some state changes (climate run time over,
        // charge target reached, ignition on). Its values are from before the change, but it takes
        // ~0.7 s to send, interleaved with the new statuses on other groups, so it completes after them
        // and would put the old state back until the next heartbeat (up to ~13 s). So a property whose own
        // status or heartbeat completed after the GetAll's first frame keeps that status. A GetAll that
        // started after the status is used: it can be newer (SOC and remaining time change without a
        // ChargeState status).
        const uint8_t* val = nullptr;
        uint16_t vlen = 0;
        bap::egolf::ChargeState chs;
        const bool real = bap::egolf::findGetAllValue(el.body, el.bodyLen, bap::egolf::FUNC_CHARGE_STATE,
                                                      &val, &vlen) &&
                          bap::egolf::decodeChargeState(val, vlen, chs) && chs.soc <= 100;
        if (!real)
            ESP_LOGI(TAG, "GetAll: placeholder plug / charge values (SOC unknown) ignored");
        static const uint8_t kFuncs[] = {bap::egolf::FUNC_PLUG_STATE, bap::egolf::FUNC_CHARGE_STATE,
                                         bap::egolf::FUNC_CLIMATE_STATE};
        static const char* const kNames[] = {"PlugState", "ChargeState", "ClimateState"};
        for (uint8_t f : kFuncs) {
            if (!real && f != bap::egolf::FUNC_CLIMATE_STATE) continue;
            const uint8_t idx = (uint8_t)(f - bap::egolf::FUNC_PLUG_STATE);
            if (m_status_heard[idx] && (int32_t)(m_status_ms[idx] - el.startMs) > 0) {
                ESP_LOGI(TAG, "GetAll: %s older than its last status (GetAll started %u ms before it), ignored",
                         kNames[idx], (unsigned)(m_status_ms[idx] - el.startMs));
                continue;
            }
            if (bap::egolf::findGetAllValue(el.body, el.bodyLen, f, &val, &vlen))
                HandleStatusProperty(f, val, vlen, "getall");
        }
    }
}

// "xx xx xx" hex dump of `len` bytes into out (stops early if cap runs out).
static void vwe_hex(const uint8_t* b, uint16_t len, char* out, size_t cap) {
    size_t l = 0;
    if (cap) out[0] = '\0';
    for (uint16_t i = 0; i < len && l + 4 <= cap; i++)
        l += (size_t)snprintf(out + l, cap - l, i ? " %02x" : "%02x", b[i]);
}

void VWeGolfBatteryControl::InitStatusMetrics() {
    // The BCU sends each property about every 13 s while awake, so SM_STALE_MID (not MIN) keeps them
    // fresh between heartbeats. "no data" = nothing heard yet; ClearStatus() resets the climate ones
    // while the bus sleeps.
    m_ms_climate_state       = MyMetrics.InitString("xvg.v.env.climate.state", SM_STALE_MID, "no data");
    m_ms_climate_heaterstate = MyMetrics.InitString("xvg.v.env.climate.heaterstate", SM_STALE_MID, "no data");
    m_ms_climate_mode        = MyMetrics.InitString("xvg.v.env.climate.mode", SM_STALE_MID, "none");
    m_ms_climate_heaters     = MyMetrics.InitString("xvg.v.env.climate.heaters", SM_STALE_MID, "none");
    m_ms_climate_raw         = MyMetrics.InitString("xvg.v.env.climate.raw", SM_STALE_MID, "");
    // Windscreen / rear window heating actually running in a remote session (ClimateState heater bits
    // 0x10 / 0x20).
    m_ms_front_window        = MyMetrics.InitBool("xvg.v.env.heated_front_window", SM_STALE_MID, false);
    m_ms_rear_window         = MyMetrics.InitBool("xvg.v.env.heated_rear_window", SM_STALE_MID, false);
    m_ms_charge_mode         = MyMetrics.InitString("xvg.v.c.bcu.mode", SM_STALE_MID, "no data");
    m_ms_charge_state        = MyMetrics.InitString("xvg.v.c.bcu.state", SM_STALE_MID, "no data");
    m_ms_charge_raw          = MyMetrics.InitString("xvg.v.c.bcu.raw", SM_STALE_MID, "");
    // Remaining charge time from the BCU, in 5-minute steps like v.c.duration.full (0x594). -1 = none.
    m_ms_charge_remaining    = MyMetrics.InitInt("xvg.v.c.bcu.remaining", SM_STALE_MID, -1, Minutes);
    // ChargeState byte 8: what started the charge, and HV battery conditioning (firmware names).
    m_ms_charge_startreason  = MyMetrics.InitString("xvg.v.c.bcu.startreason", SM_STALE_MID, "no data");
    m_ms_plug_state          = MyMetrics.InitString("xvg.v.c.plug.state", SM_STALE_MID, "no data");
    m_ms_plug_supply         = MyMetrics.InitString("xvg.v.c.plug.supply", SM_STALE_MID, "no data");
    m_ms_plug_lock           = MyMetrics.InitString("xvg.v.c.plug.lock", SM_STALE_MID, "no data");
    m_ms_plug_lockerror      = MyMetrics.InitString("xvg.v.c.plug.lockerror", SM_STALE_MID, "no data");
}

void VWeGolfBatteryControl::HandleStatusProperty(uint8_t func, const uint8_t* body, uint16_t len,
                                                 const char* kind) {
    if (body == nullptr || len == 0 || m_ms_climate_state == nullptr) return;
    const uint8_t idx = (uint8_t)(func - bap::egolf::FUNC_PLUG_STATE);  // 0x10 / 0x11 / 0x12 -> 0 / 1 / 2
    if (idx > 2) return;
    m_status_cleared = false;
    m_status_age = 0;

    StatusSeen& seen = m_status_seen[idx];
    const uint8_t n = len < sizeof(seen.raw) ? (uint8_t)len : (uint8_t)sizeof(seen.raw);
    const bool changed = seen.len == 0 || n != seen.len || memcmp(seen.raw, body, n) != 0;
    memcpy(seen.raw, body, n);
    seen.len = n;

    if (func == bap::egolf::FUNC_PLUG_STATE)        HandlePlugState(body, len, kind, changed);
    else if (func == bap::egolf::FUNC_CHARGE_STATE) HandleChargeState(body, len, kind, changed);
    else                                            HandleClimateState(body, len, kind, changed);
}

void VWeGolfBatteryControl::HandleClimateState(const uint8_t* body, uint16_t len, const char* kind,
                                               bool changed) {
    using namespace bap::egolf;
    char hex[40];
    vwe_hex(body, len, hex, sizeof(hex));
    ClimateState cs;
    if (!decodeClimateState(body, len, cs)) {
        if (changed) ESP_LOGW(TAG, "ClimateState 0x12 (%s): %s (short: %u bytes, ignored)", kind, hex, (unsigned)len);
        return;
    }
    // "Power reduction" with the climating mode bit still set is a running climate at reduced power: in
    // every case seen on the car the mode stayed climating + heating and the car kept heating, whether
    // the BCU reported it once for half a second, flipped between it and "running" every few seconds
    // for minutes, or held it for over a minute. So it counts as running for v.e.hvac, the state metric
    // and the abort notification; the log and the raw metric keep the reported value.
    const bool reduced = cs.state == CS_ABORT_POWER_REDUCTION && (cs.mode & CM_CLIMATING) != 0;
    const uint8_t climate = reduced ? (uint8_t)CS_RUNNING : cs.state;

    char state[48], hstate[48], mode[128], heaters[160];
    climateStateName(cs.state, state, sizeof(state));
    heaterStateName(cs.heaterState, hstate, sizeof(hstate));
    climateModeNames(cs.mode, mode, sizeof(mode));
    climateHeaterNames(cs.heaters, heaters, sizeof(heaters));

    const uint8_t prev = m_cs_state;
    const uint8_t hprev = m_hs_state;
    m_cs_state = climate;
    m_hs_state = cs.heaterState;
    m_hs_heaters = cs.heaters;
    m_cs_age = 0;
    m_cs_since_begin = true;

    if (reduced) {
        char running[48];
        climateStateName(climate, running, sizeof(running));
        m_ms_climate_state->SetValue(running);
    } else {
        m_ms_climate_state->SetValue(state);
    }
    m_ms_climate_heaterstate->SetValue(hstate);
    m_ms_climate_mode->SetValue(mode);
    m_ms_climate_heaters->SetValue(heaters);
    m_ms_climate_raw->SetValue(hex);
    m_ms_front_window->SetValue((cs.heaters & CH_WINDOW_FRONT) != 0);
    m_ms_rear_window->SetValue((cs.heaters & CH_WINDOW_REAR) != 0);
    StandardMetrics.ms_v_env_heating->SetValue((cs.mode & CM_HEATING) != 0);
    StandardMetrics.ms_v_env_cooling->SetValue((cs.mode & CM_COOLING) != 0);
    if (BapClimateAuthoritative())
        StandardMetrics.ms_v_env_hvac->SetValue(climate == CS_RUNNING);

    if (changed) {
        // Bytes 1-4 (firmware layout, unverified: byte 1 has read 0 even with climate running).
        char temp[24];
        if (cs.temperatureRaw == 0)
            snprintf(temp, sizeof(temp), "-");
        else if (cs.temperatureUnit == 0) {
            const int deci = rawToDeciDegC(cs.temperatureRaw);
            snprintf(temp, sizeof(temp), "%d.%dC", deci / 10, deci % 10);
        } else
            snprintf(temp, sizeof(temp), "raw %u unit %u", (unsigned)cs.temperatureRaw,
                     (unsigned)cs.temperatureUnit);
        ESP_LOGI(TAG, "ClimateState 0x12 (%s): %s | climate: %s%s | seat/window: %s | mode: %s | heaters: %s"
                 " | temp: %s | time raw: %u",
                 kind, hex, state, reduced ? " (still climating)" : "", hstate, mode, heaters, temp,
                 (unsigned)cs.climatingTimeRaw);
    }

    // Say why climate stopped or never started: the reasons the head unit shows popups for, and the
    // rest of the abort values. Same for the BCU's separate seat / window heating state machine (low
    // nibble of byte 5), where a value not defined for it ("unknown (N)") is only logged (above).
    HoldAbort(m_cs_abort, false, prev, climate);
    HoldAbort(m_hs_abort, true, hprev, cs.heaterState);

    HeatNoteUpdate(cs.heaterState, cs.heaters);
    HeatConfirmMaybe(cs.heaterState, cs.heaters);
}

uint8_t VWeGolfBatteryControl::HeatBits() const {
    using namespace bap::egolf;
    if (m_op == BC_WINDOW_HEAT)
        return (uint8_t)(((m_param & PO2_WINDOW_HEATER_FRONT) ? CH_WINDOW_FRONT : 0) |
                         ((m_param & PO2_WINDOW_HEATER_REAR) ? CH_WINDOW_REAR : 0));
    return 0;
}

// Any of the heaters in `want` runs: the heater state is "running" with one of them on. The bits alone
// don't count: heater bits with the heater state not running were seen with the ignition on (the car's
// own switches).
static bool HeatersRunning(uint8_t heaterState, uint8_t heaters, uint8_t want) {
    return (heaters & want) != 0 && heaterState == bap::egolf::CS_RUNNING;
}

void VWeGolfBatteryControl::HeatConfirmMaybe(uint8_t heaterState, uint8_t heaters) {
    using namespace bap::egolf;
    if (!isHeatOp() || m_phase != CP_CONFIRM || m_confirmed) return;
    const uint8_t want = HeatBits();
    const bool running = HeatersRunning(heaterState, heaters, want);
    if (m_enable) {
        // Start: the heater state machine runs with at least one requested heater on.
        if (!running) return;
        const uint8_t missing = want & (uint8_t)~heaters;
        char names[32];  // window heaters only: "front window, rear window"
        climateHeaterNames(heaters & want, names, sizeof(names));
        ESP_LOGI(TAG, "%s ON: heater state %u (%s)", OpName(), (unsigned)heaterState, names);
        if (missing) {
            // Only some of the requested heaters started (e.g. the car drops the windscreen): note it
            // if they are still off after kHeatNoteSecs.
            m_heat_note_on = want & heaters;
            m_heat_note_missing = missing;
            m_heat_note_secs = kHeatNoteSecs;
        }
    } else {
        // Stop: none of the requested heaters runs any more.
        if (running) return;
        ESP_LOGI(TAG, "%s OFF: heater state %u, heaters 0x%02x", OpName(), (unsigned)heaterState,
                 (unsigned)heaters);
    }
    m_confirmed = true;
    m_phase = CP_DONE;
    if (m_wake_hold > 2) m_wake_hold = 2;  // release soon, small grace
}

void VWeGolfBatteryControl::HeatNoteUpdate(uint8_t heaterState, uint8_t heaters) {
    if (m_heat_note_secs == 0) return;
    if (!HeatersRunning(heaterState, heaters, m_heat_note_on)) {
        // The heating the note reports as on has stopped (the car cut it, an abort, or its own controls)
        // before any missing heater came on: send the note now (the next tick), so the user still learns
        // what the start achieved. An abort follows with its own notification.
        if (m_heat_note_secs > 1) {
            m_heat_note_secs = 1;
            ESP_LOGI(TAG, "Window heating stopped before the partial-start note: sending it now");
        }
        return;
    }
    const uint8_t came_on = m_heat_note_missing & heaters;
    if (!came_on || !HeatersRunning(heaterState, heaters, came_on)) return;
    m_heat_note_on |= came_on;
    m_heat_note_missing &= (uint8_t)~came_on;
    if (m_heat_note_missing == 0) {
        m_heat_note_secs = 0;  // everything requested runs: nothing to note
        ESP_LOGI(TAG, "Window heating: all requested heaters running");
    }
}

void VWeGolfBatteryControl::HeatNoteTick() {
    // Ticker1 (events task) while HeatNoteUpdate / Begin change the note from other tasks, without a
    // lock like the rest of this class: take a copy and clear the note first, then send only a copy that
    // still names a partial start (every cancel also clears the missing bits). This narrows the overlap
    // but does not close it: a cancel or a new note in the same few instructions can still cost one
    // wrong or missing info note, which is accepted.
    if (m_heat_note_secs == 0 || --m_heat_note_secs > 0) return;
    const uint8_t note_on = m_heat_note_on, note_missing = m_heat_note_missing;
    m_heat_note_missing = 0;
    if (note_on == 0 || note_missing == 0) return;
    char on[32], off[32], msg[128];  // window heaters only
    bap::egolf::climateHeaterNames(note_on, on, sizeof(on));
    bap::egolf::climateHeaterNames(note_missing, off, sizeof(off));
    snprintf(msg, sizeof(msg), "Window heating on: %s; not started by the car: %s", on, off);
    ESP_LOGW(TAG, "%s", msg);
    MyNotify.NotifyString("info", "xvg.climate", msg);
}

void VWeGolfBatteryControl::HoldAbort(HeldAbort& h, bool heater, uint8_t prev, uint8_t now) {
    using namespace bap::egolf;
    const char* what = heater ? "Window/seat heating" : "Climate";
    const bool abort_now = heater ? heaterStateIsAbort(now) : climateStateIsAbort(now);
    const bool abort_prev = heater ? heaterStateIsAbort(prev) : climateStateIsAbort(prev);
    // "ignition on" and "car body open" are the normal end of a remote session (the driver got in), so
    // they are only logged, and they also drop a held notification (the driver is at the car).
    const bool driver = now == CS_ABORT_IGNITION_ON || now == CS_ABORT_BODY_OPEN;

    if (h.state != 0xFF) {
        if (now == CS_RUNNING || driver) {
            char held[48], cur[48];
            if (heater) { heaterStateName(h.state, held, sizeof(held)); heaterStateName(now, cur, sizeof(cur)); }
            else        { climateStateName(h.state, held, sizeof(held)); climateStateName(now, cur, sizeof(cur)); }
            h.state = 0xFF;
            ESP_LOGI(TAG, "%s %s %u s after '%s': not notified", what, cur, (unsigned)h.secs, held);
        } else if (abort_now) {
            h.state = now;  // another abort value: notify the latest
        }
        return;
    }

    // Notify only on an observed transition, so a stale abort state at wake or a heartbeat repeat stays
    // quiet; and only after kAbortHoldSecs (Ticker1), unless it runs again by then.
    if (prev == 0xFF || prev == now || !abort_now || abort_prev || driver) return;
    h.stopped = prev == CS_RUNNING;
    h.secs = 0;
    h.state = now;  // last: Ticker1 acts once this is set
    char name[48];
    if (heater) heaterStateName(now, name, sizeof(name));
    else        climateStateName(now, name, sizeof(name));
    ESP_LOGW(TAG, "%s %s: %s (notified in %u s unless it runs again)", what,
             h.stopped ? "stopped" : "not started", name, (unsigned)kAbortHoldSecs);
}

void VWeGolfBatteryControl::SendHeldAbort(HeldAbort& h, bool heater) {
    using namespace bap::egolf;
    const uint8_t st = h.state;
    if (st == 0xFF) return;
    if (h.secs < 0xFF) h.secs++;
    if (h.secs < kAbortHoldSecs) return;
    h.state = 0xFF;
    char name[48], msg[96];
    if (heater) heaterStateName(st, name, sizeof(name));
    else        climateStateName(st, name, sizeof(name));
    snprintf(msg, sizeof(msg), "%s %s: %s", heater ? "Window/seat heating" : "Climate",
             h.stopped ? "stopped" : "not started", name);
    ESP_LOGW(TAG, "%s", msg);
    MyNotify.NotifyString("alert", "xvg.climate", msg);
}

void VWeGolfBatteryControl::HandleChargeState(const uint8_t* body, uint16_t len, const char* kind,
                                              bool changed) {
    using namespace bap::egolf;
    char hex[40];
    vwe_hex(body, len, hex, sizeof(hex));
    ChargeState chs;
    if (!decodeChargeState(body, len, chs)) {
        if (changed) ESP_LOGW(TAG, "ChargeState 0x11 (%s): %s (short: %u bytes, ignored)", kind, hex, (unsigned)len);
        return;
    }
    char mode[48], state[56];
    chargeModeName(chs.mode, mode, sizeof(mode));
    chargeStateName(chs.state, state, sizeof(state));

    const uint8_t prev = m_chs_state;
    m_chs_state = chs.state;
    m_chs_mode = chs.mode;

    // Charging itself stays on 0x594 (ms_v_charge_*) and SOC on 0x131; this only adds the BCU's view.
    m_ms_charge_mode->SetValue(mode);
    m_ms_charge_state->SetValue(state);
    m_ms_charge_raw->SetValue(hex);
    m_ms_charge_remaining->SetValue(chs.remainingMin == 0xFFFF ? -1 : (int)chs.remainingMin);
    char reason[40] = "-";
    if (chs.has8) {
        chargeStartReasonName(chs.startReason, reason, sizeof(reason));
        m_ms_charge_startreason->SetValue(reason);
    }

    if (changed) {
        char soc[16], remaining[16];
        if (chs.soc <= 100) snprintf(soc, sizeof(soc), "%u%%", (unsigned)chs.soc);
        else snprintf(soc, sizeof(soc), "unknown");
        if (chs.remainingMin != 0xFFFF) snprintf(remaining, sizeof(remaining), "%u min", (unsigned)chs.remainingMin);
        else snprintf(remaining, sizeof(remaining), "-");
        ESP_LOGI(TAG, "ChargeState 0x11 (%s): %s | mode: %s | state: %s | soc: %s | remaining: %s"
                 " | start: %s",
                 kind, hex, mode, state, soc, remaining, reason);
    }

    if (prev != 0xFF && prev != chs.state && chargeStateIsAbort(chs.state) && !chargeStateIsAbort(prev)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Charging %s: %s", prev == CHS_RUNNING ? "stopped" : "not started", state);
        ESP_LOGW(TAG, "%s", msg);
        MyNotify.NotifyString("alert", "xvg.charge", msg);
    }
}

void VWeGolfBatteryControl::HandlePlugState(const uint8_t* body, uint16_t len, const char* kind,
                                            bool changed) {
    using namespace bap::egolf;
    char hex[40];
    vwe_hex(body, len, hex, sizeof(hex));
    PlugState ps;
    if (!decodePlugState(body, len, ps)) {
        if (changed) ESP_LOGW(TAG, "PlugState 0x10 (%s): %s (short: %u bytes, ignored)", kind, hex, (unsigned)len);
        return;
    }
    char plug[40], supply[48], lock[40], lockerr[40];
    plugStateName(ps.plugState, plug, sizeof(plug));
    plugSupplyName(ps.supplyState, supply, sizeof(supply));
    plugLockSetupName(ps.lockSetup, lock, sizeof(lock));
    plugLockStateName(ps.lockState, lockerr, sizeof(lockerr));

    const uint8_t prev = m_plug_lock_state;
    m_plug_lock_state = ps.lockState;
    m_no_power = ps.plugState == 1 && ps.supplyState == 0;

    m_ms_plug_state->SetValue(plug);
    m_ms_plug_supply->SetValue(supply);
    m_ms_plug_lock->SetValue(lock);
    m_ms_plug_lockerror->SetValue(lockerr);
    // Only inactive and active were seen on the car. What the car means with "charging station connected" and "init" is
    // not known, so they keep the last value: a change sends vehicle.charge.pilot.on / .off.
    if (ps.supplyState <= 1) StandardMetrics.ms_v_charge_pilot->SetValue(ps.supplyState == 1);

    if (changed)
        ESP_LOGI(TAG, "PlugState 0x10 (%s): %s | plug: %s | supply: %s | lock: %s | lock error: %s",
                 kind, hex, plug, supply, lock, lockerr);

    if (prev != 0xFF && prev != ps.lockState && plugLockIsError(ps.lockState)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Charge port lock: %s", lockerr);
        ESP_LOGW(TAG, "%s", msg);
        MyNotify.NotifyString("alert", "xvg.charge", msg);
    }
}

void VWeGolfBatteryControl::ClearStatus() {
    // Climate can't run while the bus sleeps, so its metrics reset. Charging CAN continue with the bus
    // asleep (seen on-car with AC charging), so the plug / charge metrics keep their last values (they
    // go stale after SM_STALE_MID) and their last states stay the base for the abort notifications:
    // a charge found aborted at the next wake (e.g. the supply failed overnight) still notifies.
    m_status_cleared = true;
    for (auto& s : m_status_seen) s.len = 0;  // log each property once at the next wake
    for (auto& h : m_status_heard) h = false; // the next wake's GetAll is newer than anything before
    m_cs_state = 0xFF;                        // no climate notification for the first state at wake
    m_hs_state = 0xFF;
    m_hs_heaters = 0;
    m_cs_age = 0xFF;
    if (m_ms_climate_state == nullptr) return;
    m_ms_climate_state->SetValue("no data");
    m_ms_climate_heaterstate->SetValue("no data");
    m_ms_climate_mode->SetValue("none");
    m_ms_climate_heaters->SetValue("none");
    m_ms_front_window->SetValue(false);
    m_ms_rear_window->SetValue(false);
    StandardMetrics.ms_v_env_heating->SetValue(false);
    StandardMetrics.ms_v_env_cooling->SetValue(false);
}

bool VWeGolfBatteryControl::BapClimateAuthoritative() const {
    return m_cs_state != 0xFF && m_cs_age <= kClimateFreshSecs &&
           m_cs_state != bap::egolf::CS_ABORT_IGNITION_ON && m_cs_state != bap::egolf::CS_INIT;
}

bool VWeGolfBatteryControl::HeaterAlreadyAsRequested() const {
    if (!isHeatOp() || !m_cs_since_begin || m_hs_state == 0xFF) return false;
    const bool running = m_hs_state == bap::egolf::CS_RUNNING;
    if (!m_enable) return !running;
    const uint8_t want = HeatBits();
    return running && want != 0 && (m_hs_heaters & want) == want;
}

bool VWeGolfBatteryControl::IgnitionOn() {
    return StandardMetrics.ms_v_env_awake->AsBool();  // terminal 15 (0x3C0), off while KCAN sleeps
}

void VWeGolfBatteryControl::StartCheckBegin() {
    // The cable matters only for the start of an operation that needs mains power. Not while a charge runs
    // either: the lock can read "unlocked" then [WIRE].
    if (!isStart() || !bap::egolf::operationNeedsMains(ArmedProfile().operation) ||
        StandardMetrics.ms_v_charge_inprogress->AsBool()) {
        ArmAndAdvance();
        return;
    }
    // Ask now instead of using the last PlugState: the wake itself locks the cable, so the state from before
    // it is wrong. It was right 0.6-0.9 s after the wake [WIRE].
    // Timed in ms, not in ticks: ticks delayed by a busy events task arrive in a burst.
    m_check_start_ms = BapNowMs();
    m_seen_unlocked = false;
    m_phase_secs = 0;
    m_phase = CP_START_CHECK;
    SendPlugGet();
}

void VWeGolfBatteryControl::StartCheckPlug(const uint8_t* body, uint16_t len) {
    using namespace bap::egolf;
    PlugState ps;
    if (!decodePlugState(body, len, ps)) return;
    if (StandardMetrics.ms_v_charge_inprogress->AsBool()) {  // started since StartCheckBegin()
        if (EndStartCheck(CP_PROFILE)) ArmAndAdvance();
        return;
    }
    m_seen_unlocked = ps.plugState == 1 && ps.lockSetup == 0;
    if (ps.plugState > 1 || ps.lockSetup > 1) return;  // init / unknown: ask again
    if (ps.plugState == 0) {
        // Not in the first second, as a precaution: the BCU's GetAll after a wake can carry "unplugged" as a
        // start-up value with the cable plugged in [WIRE]. Not seen in a PlugState of its own.
        if (BapNowMs() - m_check_start_ms >= kUnpluggedMinMs && EndStartCheck(CP_DONE)) FailStart(kUnpluggedText);
        return;
    }
    // The lock can still change shortly after the wake: ask again, StartCheckTick() gives up.
    if (m_seen_unlocked) return;
    // Not the supply: without it the BCU accepts the start and works on it for 10 s [WIRE]. If it then
    // reports a failure, Ticker1 gives the missing supply as the reason.
    if (EndStartCheck(CP_PROFILE)) ArmAndAdvance();
}

void VWeGolfBatteryControl::StartCheckTick() {
    if (BapNowMs() - m_check_start_ms < kStartCheckMs) {
        SendPlugGet();
        return;
    }
    const bool unlocked = m_seen_unlocked;
    if (unlocked && !StandardMetrics.ms_v_charge_inprogress->AsBool()) {
        if (EndStartCheck(CP_DONE)) FailStart(kUnlockedText);
        return;
    }
    if (!EndStartCheck(CP_PROFILE)) return;
    if (!unlocked) ESP_LOGW(TAG, "%s START: the car did not report the plug state, sending it unchecked", OpName());
    ArmAndAdvance();
}

bool VWeGolfBatteryControl::EndStartCheck(ClimatePhase next) {
    // The CAN RX task can get the awaited PlugState just while Ticker1 gives up: only one of them may go on.
    return Atomic_SwapIf(m_phase, CP_START_CHECK, next);
}

void VWeGolfBatteryControl::FailStart(const char* cause) {
    m_start_cause = cause;
    ESP_LOGW(TAG, "%s START not sent: %s", OpName(), cause);
    FailCommand();
}

void VWeGolfBatteryControl::FailCommand() {
    m_phase = CP_DONE;                     // no more retries
    if (m_wake_hold > 1) m_wake_hold = 1;  // Ticker1 releases the wake (and notifies) on the next tick
    // Tell a waiting console command now, not on that tick: a command run over MQTT can block the tick
    // while it waits (see Begin).
    if (isCliOp()) m_list_state = LIST_FAILED;
}

bool VWeGolfBatteryControl::RejectionText(char* out, size_t cap) const {
    if (!m_error || cap == 0) return false;
    if (m_error_code < 0) {
        snprintf(out, cap, "rejected by the battery control unit");
    } else {
        char name[48];
        bap::egolf::bapErrorName((uint8_t)m_error_code, name, sizeof(name));
        snprintf(out, cap, "rejected by the battery control unit: %s (error 0x%02x)", name,
                 (unsigned)m_error_code);
    }
    return true;
}

bool VWeGolfBatteryControl::TimerSetFailureText(char* out, size_t cap) const {
    if (m_op != BC_TIMER_SET || cap == 0) return false;
    switch (m_timer_record) {
        case TR_NOT_SENT:
            return false;
        case TR_SENT:
            snprintf(out, cap, "The car did not confirm the new settings of timer %u. It may still have the old ones.",
                     m_timer_slot);
            break;
        case TR_REFUSED:
            snprintf(out, cap, "Timer %u keeps its old settings.", m_timer_slot);
            break;
        case TR_OTHER_PROFILE:
            // The car has the new time and days, so a timer that was on now runs with them.
            if (bap::egolf::timerEnabled(m_timer_mask, m_timer_slot))
                snprintf(out, cap, "The car reports profile %u for timer %u instead of profile %u. The timer is still on "
                         "with this profile. To switch it off: xvg charge timer disable %u",
                         m_timer_car_profile, m_timer_slot, m_timer_write.refId, m_timer_slot);
            else
                snprintf(out, cap, "The car reports profile %u for timer %u instead of profile %u. "
                         "OVMS did not switch the timer on.", m_timer_car_profile, m_timer_slot, m_timer_write.refId);
            break;
        case TR_STORED:
            snprintf(out, cap, "Timer %u has the new settings, but the car did not confirm that it is on.",
                     m_timer_slot);
            break;
    }
    return true;
}

void VWeGolfBatteryControl::UpdateTimerCache(const bap::Element& el) {
    // Store a read-back into the PERSISTENT cache: the TimerState enable mask (func 0x13) or a per-slot
    // 8-byte record (func 0x14..0x17). Called for EVERY such frame on 0x17332510 (STATUS write-echo or
    // HEARTBEAT broadcast), whether or not a command is in flight — so set/list can use it immediately.
    if (el.func == bap::egolf::FUNC_TIMER_STATE) {
        if (el.bodyLen < 1 || el.body == nullptr) return;
        m_timer_mask = (uint8_t)(el.body[0] & 0x0F);
        m_timer_mask_seen = true;
    } else {
        uint8_t slot = bap::egolf::timerSlotForFunc(el.func);
        if (slot < 1 || slot > kNumTimers) return;  // not a timer element (e.g. a stray 49 42)
        if (el.bodyLen >= 8 && el.body != nullptr) {
            bap::egolf::Timer t;
            if (bap::egolf::decodeTimer(el.body, el.bodyLen, t)) {
                m_timers[slot - 1] = t;
                m_timer_seen[slot - 1] = true;
            }
        }
    }
}

void VWeGolfBatteryControl::TimerListMaybeComplete() {
    // Publish the list the instant the cache holds the mask + every slot (usually already true from
    // ambient traffic, so the list is immediate). An incomplete cache falls through to the collection
    // window in Ticker1, which publishes whatever is cached (an unprogrammed slot may never broadcast).
    if (m_op != BC_TIMER_LIST || m_phase != CP_PROFILE) return;
    bool all = m_timer_mask_seen;
    for (uint8_t i = 0; i < kNumTimers; i++) if (!m_timer_seen[i]) all = false;
    if (!all) return;
    m_confirmed  = true;
    m_list_state = LIST_READY;
    m_phase      = CP_DONE;
    if (m_wake_hold > 1) m_wake_hold = 1;
    ESP_LOGI(TAG, "timer list ready from cache: mask 0x%x, all %u slots", m_timer_mask, kNumTimers);
}

void VWeGolfBatteryControl::TimerWriteMaybeStart() {
    // Start the write as soon as the enable mask is CACHED (no ~13 s broadcast wait). Both ops are gated
    // on the mask being known, so a never-cached mask leaves NO partial state (we just wait for it).
    if ((m_op != BC_TIMER_SET && m_op != BC_TIMER_ENABLE) || m_phase != CP_PROFILE) return;
    if (!m_timer_mask_seen) return;  // mask not cached yet -> wait for a broadcast to populate it
    if (m_op == BC_TIMER_ENABLE) {
        StartTimerMask();
        return;
    }
    m_timer_record = TR_SENT;  // even if the TX fails: part of it may have gone out, and Ticker1 re-sends
    SendTimerRecord();         // 29 5x on 0x17332501 (full record)
    m_phase = CP_TIMER_RECORD;
    m_phase_secs = 0;
}

void VWeGolfBatteryControl::StartTimerMask() {
    // Only the timer 1-3 bits are written (see encodeTimerState), so the echo is compared on those. The
    // target is set before the phase: Ticker1 (another task) re-sends it in CP_CONFIRM.
    const uint8_t bit = (uint8_t)(1u << (m_timer_slot - 1));
    m_timer_target_mask = (uint8_t)((m_enable ? (m_timer_mask | bit) : (m_timer_mask & (uint8_t)~bit)) &
                                    bap::egolf::kTimerMaskWritable);
    SendTimerMask(m_timer_target_mask);  // 29 53 on 0x17332501 (enable-mask RMW)
    m_phase = CP_CONFIRM;
    m_phase_secs = 0;
}

void VWeGolfBatteryControl::TimerRecordMaybeConfirm(const bap::Element& el) {
    // The BCU answers a timer record with a STATUS 49 5x carrying the stored values. Compare the values
    // instead of taking any 49 5x as the echo: it may also answer a GET or report the old record. A
    // HEARTBEAT (39 5x) with the written values is just as good, the car has the record then.
    if (bap::egolf::timerSlotForFunc(el.func) != m_timer_slot || el.body == nullptr) return;
    bap::egolf::Timer t;
    if (!bap::egolf::decodeTimer(el.body, el.bodyLen, t)) return;
    if (!bap::egolf::sameSchedule(t, m_timer_write)) return;  // the old record
    if (t.refId == m_timer_write.refId) {
        ESP_LOGI(TAG, "timer slot %u record confirmed", m_timer_slot);
        m_timer_record = TR_STORED;
        StartTimerMask();
        return;
    }
    // Time and days as written, but another profile: the old record (only the profile was changed), or
    // the BCU replaced a profile that does not exist. Decide once two re-sent records were each answered
    // like this: a single one can be lost while the GET sent with it is answered with the old record.
    if (el.opcode != bap::OP_STATUS || !m_timer_resent || (int32_t)(el.startMs - m_timer_resend_ms) < 0) return;
    m_timer_resent = false;  // this one is answered
    if (++m_timer_other_answers < 2) return;
    ESP_LOGW(TAG, "timer slot %u: the car reports profile %u instead of %u — not enabled", m_timer_slot, t.refId,
             m_timer_write.refId);
    m_timer_car_profile = t.refId;
    m_timer_record = TR_OTHER_PROFILE;
    FailCommand();
}

void VWeGolfBatteryControl::HandleTimerStatus(const bap::Element& el) {
    // The persistent cache was already updated (UpdateTimerCache, top of IncomingBapStatus). Drive the
    // in-flight command off it: finish a list, issue a pending write, or confirm one.
    if (m_op == BC_TIMER_LIST) { TimerListMaybeComplete(); return; }

    // SET / ENABLE: fire the write as soon as the enable mask is cached (no-op until then).
    if (m_phase == CP_PROFILE) { TimerWriteMaybeStart(); return; }

    if (m_phase == CP_TIMER_RECORD) { TimerRecordMaybeConfirm(el); return; }

    // Confirm ONLY on a STATUS echo (49 53) of the enable mask matching what we wrote — NOT on a
    // periodic HEARTBEAT (39 53) broadcast, which would falsely confirm when the target equals the
    // pre-existing mask (e.g. re-setting an already-enabled slot) even though the BCU dropped our write.
    if (m_phase == CP_CONFIRM && el.opcode == bap::OP_STATUS &&
        el.func == bap::egolf::FUNC_TIMER_STATE &&
        (m_timer_mask & bap::egolf::kTimerMaskWritable) == m_timer_target_mask) {  // only the written bits
        m_confirmed  = true;
        m_list_state = LIST_READY;
        m_phase      = CP_DONE;
        if (m_wake_hold > 2) m_wake_hold = 2;
        ESP_LOGI(TAG, "timer slot %u %s confirmed (mask echo -> 0x%x)", m_timer_slot,
                 m_op == BC_TIMER_SET ? "set" : (m_enable ? "enabled" : "disabled"),
                 m_timer_mask);
    }
}

void VWeGolfBatteryControl::IncomingClimaEcuStatus(const CAN_frame_t* p_frame) {
    // Clima ECU status 0x5EA. HVAC on = climate is actively conditioning: d[3] bit 3 (0x08).
    // NOTE: d[3] bits 6-7 mark a remote-climate *session* but read the same (=2) whether merely
    // armed (d3=0x80) or actually running (d3=0x88), so keying HVAC on those bits leaves it stuck
    // true after a stop (the BCU drops 0x88 -> 0x80 when conditioning ends). The conditioning bit
    // (0x08) clears on stop, so use it.
    // While the BCU's ClimateState is fresh and describes a BCU climate session it owns v.e.hvac
    // (running -> on, idle / completed / aborted -> off, see HandleClimateState); this bit decides when
    // the car is in use ("ignition on") or no ClimateState has been heard.
    if (BapClimateAuthoritative()) return;
    const uint8_t* d = p_frame->data.u8;
    StandardMetrics.ms_v_env_hvac->SetValue((d[3] & 0x08) != 0);
}

// ---------------------------------------------------------------------------
// CAN transmit
// ---------------------------------------------------------------------------

void VWeGolfBatteryControl::SendNmWake() {
    // NM wake from the SPARE node id in the OCU's frame layout, with the command's wake reason
    // (egolf/nm.h), e.g. 7D 00 41 85 24 00 00 00 for a climate start.
    uint8_t data[8];
    m_nm.Frame(BapNowMs(), data);
    m_bus->WriteExtended(m_nm.Id(), 8, data);
}

void VWeGolfBatteryControl::SendNmRelease() {
    uint8_t data[8];
    m_nm.Release(BapNowMs(), data);
    m_bus->WriteExtended(m_nm.Id(), 8, data);
}

bool VWeGolfBatteryControl::TxFrame(const uint8_t* frame, uint8_t dlc) {
    // One BAP frame onto the LSG-0x25 command id 0x17332501 (kCanIdCommand) — the comfort/"bus-4" id our
    // KCAN node uses for ALL commands (climate, charge, profiles, timers); the J533 gateway bridges it to
    // the FCAN bus where the BCU lives. ESP_OK = frame in a HW TX buffer; ESP_QUEUED = accepted into the
    // driver's SW TX queue (HW buffers busy — routine while the controller is error-passive right after
    // the NM wake). Both mean the frame WILL transmit in order, so both are success; only ESP_FAIL (SW
    // queue overflow / controller off / bus-off) is a real failure. No inter-frame delay: sends are driven
    // from the RX path, so a step's few frames are queued for the driver to drain, not blocking CAN RX.
    esp_err_t r = m_bus->WriteExtended(bap::egolf::kCanIdCommand, dlc, const_cast<uint8_t*>(frame));
    return r == ESP_OK || r == ESP_QUEUED;
}

bool VWeGolfBatteryControl::SendHandshake() {
    // BAP channel-open handshake: GET BapConfig (func 0x02, "19 42") + GetAll (func 0x01, "19 41")
    // open/sync the logical channel with the BCU. Atomic: both must be accepted by the controller
    // (queued counts). A genuinely rejected GET (ESP_FAIL) leaves the channel half-open.
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult g1 = bap::sendElement(sink, bap::OP_GET, bap::egolf::kLsg,
                                          bap::egolf::FUNC_BAP_CONFIG, nullptr, 0);
    bap::SendResult g2 = bap::sendElement(sink, bap::OP_GET, bap::egolf::kLsg,
                                          bap::egolf::FUNC_BAP_GETALL, nullptr, 0);
    if (!g1.ok() || !g2.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "Climate handshake GET TX rejected (g1=%d g2=%d)", g1.ok(), g2.ok());
        return false;
    }
    return true;
}

bool VWeGolfBatteryControl::SendSegmentedGet(uint8_t func) {
    const uint8_t asgTxn = bap::egolf::asgTxnByte(bap::egolf::kAsgIdOvms, m_txn.next());
    const uint8_t frame[8] = {0x80, 0x04, 0x19, (uint8_t)(0x40 | func), asgTxn, 0x00, 0x00, 0x04};
    return TxFrame(frame, sizeof(frame));
}

bool VWeGolfBatteryControl::SendProfileGet() {
    // GET the ProfilesArray (func 0x19) as the factory OCU does on the wire, byte-for-byte except
    // the OVMS asgId nibble: a "80"-SEGMENTED get-all request "80 04 19 59 <asgTxn> 00 00 04".
    // Confirmed on-car: even with the handshake completed FIRST, the BCU drops a BARE ranged GET
    // "19 59 <asgTxn> 00 00 01" while answering the OCU's segmented get-all form, so the func-0x19
    // GET handler requires this exact framing (unlike the bare func-1/2 handshake GETs, which it
    // answers either way). Issued only after the handshake ack; the reply "49 59 <txn>" (matched on
    // the OVMS asgId in IncomingBapStatus) drives the arm.
    //
    //   80 = start-segment ch0 | 04 = BAP message length (4) | 19 59 = GET func 0x19 header
    //   <asgTxn> = [asgId 3 | txn] | 00 = get-all param | 00 04 = trailing pad (ignored; matches OCU)
    if (!SendSegmentedGet(bap::egolf::FUNC_PROFILES_ARRAY)) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "Climate profile-array GET TX rejected");
        return false;
    }
    return true;
}

void VWeGolfBatteryControl::SendPlugGet() {
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::sendElement(sink, bap::OP_GET, bap::egolf::kLsg, bap::egolf::FUNC_PLUG_STATE,
                                         nullptr, 0);
    if (!r.ok()) ESP_LOGW(TAG, "PlugState GET TX rejected");  // the next tick asks again
}

void VWeGolfBatteryControl::ArmAndAdvance() {
    // Every start passes here before profile 0 is written: the ignition can have been switched on since the
    // command was accepted.
    if (isStart() && IgnitionOn()) {
        FailStart(kIgnitionOnText);
        return;
    }
    m_phase = CP_PROFILE;    // stays if the arm TX fails: the CP_PROFILE backstop re-arms
    if (!SendArm()) return;
    if (m_op == BC_SET_CURRENT) {
        // Idle: confirm on the write echo (0xbX), no trigger. Auto-apply (charging):
        // wait for the echo, then re-fire the start (handled in CP_ARM_WAIT).
        m_phase = m_apply ? CP_ARM_WAIT : CP_CONFIRM;
    } else if (m_arm_skipped) {
        // Op already correct -> no write, so no echo is coming -> trigger immediately
        // (there's no stale-op race when nothing was written).
        SendTrigger(m_enable);
        m_phase = CP_CONFIRM;
    } else {
        // Wait for the arm-write echo (0xbX) BEFORE the trigger — firing it now would
        // race the multi-frame write (~1.5 s to be acked) and run the stale op.
        m_phase = CP_ARM_WAIT;
    }
    m_phase_secs = 0;
}

bap::egolf::Profile VWeGolfBatteryControl::ArmedProfile() const {
    // Read-modify-write the global "Optionen" profile (pos 0). Take the record the BCU just handed
    // back (m_profile0), change ONLY the field this command owns, and leave everything else exactly
    // as read (target temperature, min charge %, hold-times, provider id, name, and the user's
    // climateWithoutExternalSupply "Climatise on battery power" bit is preserved except where a
    // command must own it, below). Re-encoding the car's own bytes means no other stored setting
    // can be clobbered.
    //   BC_CLIMATE / BC_CHARGE / BC_WINDOW_HEAT: set the operation bits so the
    //     immediate trigger runs a KNOWN op, like the OCU's setOperation(charge, clima, whFront,
    //     whRear): exactly one of cabin climate, window heating or charge is armed, and the window
    //     heater bits (operation2) are cleared for everything but window heating. The OCU never sends
    //     climate and window heating in one write; combined (the former profile option), the windscreen
    //     heated only ~4 s on the car. Seat bits (upper operation bits) are kept as stored, as
    //     the OCU does; this module never writes them.
    //   BC_SET_CURRENT: change ONLY maxCurrent; op is left as-is (this is a settings edit, not a
    //     start) — no trigger follows.
    // Emits "29 59 <3x-txn> 00 00 01 <full RA0 record>" (asgId 3 = OVMS; recordAddr 0 = RA0;
    // startIndex 0 = pos 0; count 1) — the full-record read-modify-write the factory MIB does.
    using namespace bap::egolf;
    constexpr uint8_t kWindowBits = PO2_WINDOW_HEATERS;
    bap::egolf::Profile p = m_profile0;
    switch (m_op) {
        case BC_CLIMATE:
            // Set climate, clear charge, and FORCE-SET the on-battery bit (PO_ALLOW_BATTERY, the
            // car's "Climatise on battery power" option). It is an ALLOW flag, not a force: the car's
            // own profile 0 carries it (op 0x06) yet still uses wall power when plugged, so setting it
            // is safe. We must re-assert it because a charge command clears it (see BC_CHARGE) and
            // that write is persistent — without re-setting it here, climate would no longer work on
            // battery power after any charge. Result: climate always arms op 0x06.
            // Window heater bits cleared: cabin climate only (OCU setOperation(false, true, false, false)).
            p.operation = (uint8_t)((p.operation | PO_CLIMATE | PO_ALLOW_BATTERY) & ~PO_CHARGING);
            p.operation2 &= (uint8_t)~kWindowBits;
            break;
        case BC_CHARGE:
            // Charge: PURE charge — clear BOTH climate bits, PO_CLIMATE *and* the on-battery bit
            // PO_ALLOW_BATTERY. PO_ALLOW_BATTERY ("climatise without external supply") is a STANDALONE
            // climate trigger, not just a modifier: leaving it set made a charge start (op 0x05) run
            // climate-on-battery when charging couldn't (unplugged) — confirmed on-car.
            p.operation = (uint8_t)((p.operation | PO_CHARGING) & ~(PO_CLIMATE | PO_ALLOW_BATTERY));
            p.operation2 &= (uint8_t)~kWindowBits;
            break;
        case BC_SET_CURRENT:
            p.maxCurrent = m_param;
            // Auto-apply (a charge is running): also set the op to charge so the re-fired start
            // re-applies CHARGE with the new current. Idle: op left unchanged (pure settings edit).
            if (m_apply) {
                p.operation = (uint8_t)((p.operation | PO_CHARGING) & ~(PO_CLIMATE | PO_ALLOW_BATTERY));
                p.operation2 &= (uint8_t)~kWindowBits;
            }
            break;
        case BC_WINDOW_HEAT:
            // Window heating only: the OCU's setOperation(false, false, whFront, whRear) = op 0x04
            // (on-battery allowed, no climate, no charge) + the requested window bits; both = the OCU's
            // own arm, one = TEST. The window bits are replaced, other op2 bits and the seat bits kept.
            p.operation = (uint8_t)((p.operation | PO_ALLOW_BATTERY) & ~(PO_CHARGING | PO_CLIMATE));
            p.operation2 = (uint8_t)((p.operation2 & ~kWindowBits) | (m_param & kWindowBits));
            break;
        case BC_LIST:
        case BC_PROFILE_SET:
        case BC_TIMER_LIST:
        case BC_TIMER_SET:
        case BC_TIMER_ENABLE:
            // SendArm() is never reached for these (the list handler returns before arming; BC_PROFILE_SET
            // has its own SendProfileSetWrite(); timer ops never call it). Leave the profile untouched so
            // the skip-write path in SendArm() emits nothing even if this were ever reached — these ops must
            // never arm/trigger profile 0.
            break;
    }
    return p;
}

bool VWeGolfBatteryControl::SendArm() {
    bap::egolf::Profile p = ArmedProfile();
    // ⚠ HARD SAFETY CLAMP (see kMaxCurrentHardLimit): NEVER write a maxCurrent above 0x20 — a higher
    // value bricks the car's charging until a factory reset. This is the single chokepoint EVERY
    // profile write passes through, so it also guards the climate/charge path where maxCurrent is
    // preserved verbatim from the read-back (which could be garbled or, in future, out of range).
    if (p.maxCurrent > bap::egolf::kMaxCurrentHardLimit)
        p.maxCurrent = bap::egolf::kMaxCurrentHardLimit;
    m_armed_op  = p.operation;
    m_armed_op2 = p.operation2;
    // Skip-write optimization: for climate/charge the arm usually re-writes the SAME op profile 0
    // already holds, so the ~5-frame RA0 write is a no-op — skip it and let the trigger run the
    // already-correct op. (SET_CURRENT always writes — applying the current IS the command, and it
    // confirms on the write echo. A write still happens if the hard cap changed maxCurrent, i.e. p differs.)
    if (m_op != BC_SET_CURRENT && p.operation == m_profile0.operation &&
        p.operation2 == m_profile0.operation2 && p.maxCurrent == m_profile0.maxCurrent) {
        m_arm_skipped = true;  // no write -> no "49 59 bx" echo coming -> caller triggers immediately
        ESP_LOGI(TAG, "%s arm: profile 0 already op 0x%02x op2 0x%02x — no write needed", OpName(),
                 p.operation, p.operation2);
        return true;
    }
    m_arm_skipped = false;  // a write goes out -> caller waits for its "49 59 bx" echo before triggering
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::egolf::sendProfileWrite(sink, m_txn, bap::egolf::kAsgIdOvms,
                                                     /*recordAddr=*/0, /*startIndex=*/0, p);
    if (!r.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "BatteryControl arm (profile-0 RA0 write) TX FAILED (status %d)", (int)r.status);
        return false;
    }
    if (m_op == BC_SET_CURRENT)
        ESP_LOGI(TAG, "SetChargeCurrent arm: profile 0 maxCurrent 0x%02x -> 0x%02x (%u frames)",
                 m_profile0.maxCurrent, p.maxCurrent, r.framesSent);
    else
        ESP_LOGI(TAG, "%s arm: profile 0 op 0x%02x -> 0x%02x, op2 0x%02x -> 0x%02x written (%u frames)",
                 OpName(), m_profile0.operation, p.operation, m_profile0.operation2, p.operation2,
                 r.framesSent);
    return true;
}

void VWeGolfBatteryControl::LogArmedProfile(const bap::Element& el) {
    // The arm write's own echo ("49 59 bx 00 00 01") is a bare ack without the record, so the OCU's
    // check of the written bits can't run off it. A record for pos 0 the BCU reports to OVMS during the
    // command (a full RA0 list, or a compact RA6 change notification) is compared here instead —
    // logged only, so an unexpected format can never block a start. It arrives just before the arm ack,
    // so CP_ARM_WAIT counts. Only reports answering our write count (addressed to OVMS, SET flag 0x80):
    // a read reply, another client's (e.g. the MIB, id 1) or a late one to our own GET, can still show
    // the profile from before the write. The bare echo (shorter than an array header + one record)
    // holds nothing to compare.
    if (!isTriggerOp() || (m_phase != CP_ARM_WAIT && m_phase != CP_CONFIRM) || el.bodyLen < 6 ||
        !(el.body[0] & 0x80))
        return;
    // A few records are enough to find pos 0 (always first in a full list) and keep the RX task's
    // stack small; a longer array just decodes truncated.
    bap::egolf::Profile profs[4];
    bap::egolf::ArrayResult ares;
    size_t n = bap::egolf::decodeProfileArray(el.body, el.bodyLen, profs, 4, &ares);
    const char* format = ares.recordAddr == 6 ? "RA6" : "RA0";
    for (size_t i = 0; i < n; i++) {
        if (profs[i].position != 0) continue;
        const bool match = profs[i].operation == m_armed_op && profs[i].operation2 == m_armed_op2;
        if (match)
            ESP_LOGI(TAG, "%s: BCU reports profile 0 op 0x%02x op2 0x%02x (%s, lead 0x%02x) — as armed",
                     OpName(), profs[i].operation, profs[i].operation2, format, el.body[0]);
        else
            ESP_LOGW(TAG, "%s: BCU reports profile 0 op 0x%02x op2 0x%02x (%s, lead 0x%02x), armed "
                     "op 0x%02x op2 0x%02x", OpName(), profs[i].operation, profs[i].operation2, format,
                     el.body[0], m_armed_op, m_armed_op2);
        return;
    }
}

bool VWeGolfBatteryControl::SendTrigger(bool on) {
    // OperationMode immediate start/stop of the (for ON, now-armed) global profile:
    // "29 58 00 01" start / "29 58 00 00" stop. The BCU echoes "49 58 <flag>" to confirm.
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::egolf::sendClimate(sink, on);  // generic OperationMode trigger
    if (!r.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "BatteryControl BAP trigger CAN write FAILED (status %d, %u/%u frames)",
                 (int)r.status, r.framesSent, bap::expectedFrames(2));
        return false;
    }
    ESP_LOGI(TAG, "%s %s BAP trigger sent to 0x%08x (%u frames)", OpName(), on ? "START" : "STOP",
             (unsigned)bap::egolf::kCanIdCommand, r.framesSent);
    return true;
}

bool VWeGolfBatteryControl::SendProfileSetWrite() {
    // BC_PROFILE_SET RMW: take the record the BCU handed back (m_prof_base) and overwrite ONLY the
    // fields flagged in m_prof_edit, leaving every other byte — the [RE] middle fields AND the name —
    // exactly as read, so nothing else is clobbered. Emits "29 59 <3x-txn> 00 <pos> 01 <full RA0
    // record>" (asgId 3 = OVMS; recordAddr 0; startIndex = the target position; count 1) — the same
    // full-record array-write the factory MIB uses, just aimed at an arbitrary profile position.
    bap::egolf::Profile p = m_prof_base;
    const ProfileEdit& e = m_prof_edit;
    if (e.fields & ProfileEdit::F_CURRENT) p.maxCurrent        = e.maxCurrent;
    if (e.fields & ProfileEdit::F_MINSOC)  p.minChargeLevel    = e.minChargeLevel;
    if (e.fields & ProfileEdit::F_TGTSOC)  p.targetChargeLevel = e.targetChargeLevel;
    if (e.fields & ProfileEdit::F_TEMP)    p.temperatureRaw    = e.temperatureRaw;
    if (e.fields & ProfileEdit::F_OP)
        // Set ONLY the charge/climate bits from the request; preserve every other operation bit the
        // profile already carries (e.g. PO_ALLOW_BATTERY / operation2) — RMW, don't clobber.
        p.operation = (uint8_t)((p.operation & ~(bap::egolf::PO_CHARGING | bap::egolf::PO_CLIMATE)) |
                                (e.operation & (bap::egolf::PO_CHARGING | bap::egolf::PO_CLIMATE)));

    // ⚠ HARD SAFETY CLAMP (see kMaxCurrentHardLimit): NEVER write a maxCurrent above 0x20 — a higher
    // value bricks the car's charging until a factory reset. Guards both an F_CURRENT value and a
    // preserved/garbled read-back byte, exactly like SendArm().
    if (p.maxCurrent > bap::egolf::kMaxCurrentHardLimit)
        p.maxCurrent = bap::egolf::kMaxCurrentHardLimit;

    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::egolf::sendProfileWrite(sink, m_txn, bap::egolf::kAsgIdOvms,
                                                     /*recordAddr=*/0, /*startIndex=*/m_prof_set_pos, p);
    if (!r.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "SetProfile %u write TX FAILED (status %d)", m_prof_set_pos, (int)r.status);
        return false;
    }
    ESP_LOGI(TAG, "SetProfile %u: op 0x%02x op2 0x%02x cur 0x%02x minSoC %u tgtSoC %u temp 0x%02x written (%u frames)",
             m_prof_set_pos, p.operation, p.operation2, p.maxCurrent, p.minChargeLevel, p.targetChargeLevel,
             p.temperatureRaw, r.framesSent);
    return true;
}

// ---------------------------------------------------------------------------
// Departure-timer TX (handshake + GET + record + enable-mask writes, all on kCanIdCommand / 0x17332501)
// ---------------------------------------------------------------------------

void VWeGolfBatteryControl::SendTimerReads() {
    // Actively GET the enable mask + timer table, besides collecting the HEARTBEAT broadcast (39 53 /
    // 39 5x), which comes only every ~11-13 s. Sent on kCanIdCommand (0x17332501) like every other
    // command — the gatewayed channel that reaches the BCU from our KCAN node.
    //
    // TimerState (func 0x13) answers a BARE GET "19 53" at once [WIRE: 49 53 03 00 within a few ms] and
    // ignores the segmented form below. Only ask while the mask is not cached: the answer is a STATUS
    // 49 53 like the echo of our mask write, so one arriving after a write could confirm a write whose
    // target equals the current mask. Without a cached mask no write is in flight (TimerWriteMaybeStart
    // waits for it).
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    if (!m_timer_mask_seen)
        bap::sendElement(sink, bap::OP_GET, bap::egolf::kLsg, bap::egolf::FUNC_TIMER_STATE, nullptr, 0);

    // Only a list needs the slot records. The BCU also merges a pending GET with the answer to a write
    // [FW], so without one the 49 5x after the record of a SET is its echo.
    if (m_op != BC_TIMER_LIST) return;
    for (uint8_t slot = 1; slot <= kNumTimers; slot++) SendTimerGet(slot);
}

void VWeGolfBatteryControl::SendTimerGet(uint8_t slot) {
    // The slot records (func 0x14..0x16) answer the segmented form of the profile GET, not a bare "19 5x".
    SendSegmentedGet(bap::egolf::funcForTimerSlot(slot));
}

bool VWeGolfBatteryControl::SendTimerRecord() {
    // Timer records are written on kCanIdCommand (0x17332501) — our KCAN node's channel, which the J533
    // gateway BRIDGES to the FCAN bus where the BCU lives. (The MIB writes on 0x17332500, but that id is
    // FCAN-local and NOT bridged, so a 0x17332500 write from KCAN never reaches the BCU — on-car finding.)
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::egolf::sendTimerWrite(sink, m_timer_slot, m_timer_write);
    if (!r.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "timer slot %u record write TX failed (status %d)", m_timer_slot, (int)r.status);
        return false;
    }
    ESP_LOGI(TAG, "timer slot %u record written on 0x%08x (%u frames)", m_timer_slot,
             (unsigned)bap::egolf::kCanIdCommand, r.framesSent);
    return true;
}

bool VWeGolfBatteryControl::SendTimerMask(uint8_t mask) {
    auto sink = [this](const uint8_t* f, uint8_t d) -> bool { return TxFrame(f, d); };
    bap::SendResult r = bap::egolf::sendTimerState(sink, mask);
    if (!r.ok()) {
        m_tx_fail = true;
        ESP_LOGW(TAG, "TimerState write TX failed (mask 0x%x, status %d)", mask, (int)r.status);
        return false;
    }
    ESP_LOGI(TAG, "TimerState mask -> 0x%x written on 0x%08x", mask, (unsigned)bap::egolf::kCanIdCommand);
    return true;
}
