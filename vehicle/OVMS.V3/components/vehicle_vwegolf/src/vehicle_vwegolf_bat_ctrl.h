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

#ifndef __VEHICLE_VWEGOLF_BAT_CTRL_H__
#define __VEHICLE_VWEGOLF_BAT_CTRL_H__

#include "can.h"
#include "ovms_metrics.h"
#include "egolf/battery_control.h"  // BatteryControl (LSG 0x25) BAP command + status codec
#include "egolf/nm.h"               // NM wake frame (OCU layout, spare node)

// The battery-control commands wake the comfort bus with an NM frame from a SPARE (unused) node id
// instead of impersonating the real OCU. On a car with a live OCU, sending the OCU's node-0x67 NM
// frame (same id, different data) left DTCs U001100/U120100 in one developer's car; this path never
// does. The frame uses the OCU's layout and its wake reason for the command (egolf/nm.h). Once the
// battery-control unit (BCU) has answered, the car keeps the bus up itself (the gateway alone holds it
// ~15 s after an active wake), so the wake is only held as a short bridge and then released.
#define VWEGOLF_NM_WAKE_NODE       0x7D  // spare node id (verified unused in captures)
#define VWEGOLF_BATCTRL_WAKE_SECS  20    // max seconds to sustain the NM-wake bridge
#define VWEGOLF_BATCTRL_RETRY_SECS 2     // backstop: re-send a step only if its reply is lost this long
// The profile-array replies are slow: the arm write's ack (49 59 bx) took up to 1.35 s on-car,
// and the 119-byte profile 0 read reply (17 segments at ~50 ms, interleaved with other BCU arrays)
// took 1.85 s. The 1 Hz backstop counts whole ticks, so a 2 s wait can fire
// after only ~1 s and re-send under a reply still arriving. Wait longer (effective 2-3 s) for the profile
// read, the arm ack, and the same write ack a profile edit or a charge current change without a running
// charge waits for (see Ticker1).
#define VWEGOLF_BATCTRL_ARRAY_REPLY_SECS 3
// Lost-reply backstop toggle. 1 = re-send the current step if its reply is lost (robust: replies and
// frames can be dropped on the comfort bus). 0 = single-shot (send each step once, never re-send),
// which distinguishes a slow BCU from a bus-swallowed frame.
#define VWEGOLF_BATCTRL_RETRY_ENABLED 1

// Self-contained e-Golf BatteryControl (LSG 0x25) controller: remote climate (pre-heat /
// pre-cool) AND charge (start/stop, set charge-current).
//
// Climate and charge share the ENTIRE BAP command path — profile 0 is a single scratchpad and
// the immediate trigger acts on whatever op bits it holds. On the car the two CAN run at the same
// time (each is a separate arm+trigger), but this controller serializes the command SEQUENCES (one
// arm+trigger in flight at a time; see BcOp) — they differ only in the arm's op bits and the
// confirm. Owns ALL of that state so vehicle_vwegolf.cpp stays free of BCU logic — it
// only forwards a per-second tick and two RX frames. Independent of the `wakeup` session and its
// 0x5A7 frame that vehicle_vwegolf.cpp uses for the body commands (horn/hazard lights/panic): this
// rides its own spare-node NM wake and never touches that session.
//
// EVENT-DRIVEN: the command is a small state machine advanced by the BCU's own BAP replies
// on 0x17332510, NOT by blind per-tick re-sending. Command() arms the wake bridge and
// returns; the first BCU frame heard sends the channel-open handshake; the handshake ack
// (49 41/49 42) then releases the profile GET; the profile-array reply drives the
// read-modify-write arm + trigger; the OperationMode echo (49 58 <flag>) confirms. Waiting
// for the handshake ack before the GET is REQUIRED: the BCU silently drops a function GET
// that arrives before it has acked registration (confirmed on-car). Ticker1 only (a) holds
// the NM-wake bridge up ~1 Hz and (b) re-sends the current step if its reply is lost
// (VWEGOLF_BATCTRL_RETRY_SECS) — so each step fires the instant its predecessor is
// acknowledged rather than waiting for the next tick, and profile 0 is written exactly once
// (re-writing it on every tick would reset the BCU's start and stretch the confirmation).
//
// THREADING: this state machine is touched from three OVMS tasks — the vehicle CAN-RX task
// (IncomingBapStatus, via IncomingFrameCan3), the events task (Ticker1, the "ticker.1" event),
// and the command task (Climate/Charge/SetChargeCurrent -> Begin). It is deliberately lock-free:
// the flow is event-driven off the ~1 Hz tick and the BCU's replies, so the only overlap is a lost-
// reply retry firing in the same ~ms a reply lands. That can at worst emit a duplicate/garbled RA0
// write, which the BCU rejects and the next retry re-sends — it can NOT exceed the maxCurrent hard
// cap (SendArm clamps a LOCAL Profile copy, so every emitted byte is <= 0x20 regardless of
// interleaving) and is not otherwise harmful. Matches the no-lock ticker-vs-RX convention of the
// other OVMS vehicle modules; add a critical section here if a future op makes a torn read unsafe.
// Exception: the start check (CP_START_CHECK) can be ended by a reply or by the tick with opposite
// results, so EndStartCheck() lets only the first one through.
class VWeGolfBatteryControl {
 public:
    // bus = the KCAN / comfort bus (can3) the BCU lives on. Must outlive this object.
    void SetBus(canbus* bus) { m_bus = bus; }

    // Register the metrics fed by the BCU's passive status broadcasts (PlugState 0x10, ChargeState
    // 0x11, ClimateState 0x12). Call once from the vehicle constructor.
    void InitStatusMetrics();

    // Entry points — each arms the wake bridge and kicks the first wake, then returns immediately
    // (true = request accepted); the sequence runs event-driven as the BCU responds. Only ONE command
    // runs at a time (see BcOp): a new one is refused (false, with a notification) while another is
    // still in flight, like the OCU's work queue. On the car climate and charge can be active together.
    bool Climate(bool enable);             // remote pre-heat / pre-cool  (on-car validated). Cabin only:
                                           // the arm clears the window heater bits, as the OCU does.
    // Window heating, the OCU's separate StartWindowHeating sequence: profile 0 armed op 0x04 / op2 =
    // `windows` (PO2_WINDOW_HEATER_FRONT / _REAR mask, no climate bit), then the same 29 58 trigger.
    // Both windows = the OCU's own arm [WIRE: rear powered, runs alongside cabin climate; on one car the
    // car switches the windscreen off after ~5 s]. One window = TEST: the OCU never arms just one, so whether the BCU
    // starts only that heater, and whether OFF stops only that one (the BCU has a single seat/window
    // heater state), is unknown.
    bool WindowHeat(bool enable, uint8_t windows);
    bool Charge(bool enable);              // remote charge start / stop  (on-car validated on a 2020 e-Golf.
                                           // The immediate charge trigger has no factory reference — the
                                           // car's own UI only edits timers. Gated no-arm->no-trigger like
                                           // climate. STOP is op-specific: OFF arms the pure-charge op
                                           // first, so it's blocked while climate is on.)
    bool SetChargeCurrent(uint16_t amps);  // set the charge-current limit (persistent settings edit via
                                           // profile-0 RMW, NO trigger). Amps are clamped to 2-32
                                           // (0x20 hard cap, see .cpp).

    // Charge mode of the last ChargeState (bap::egolf::ChargeModeValue), 0xFF = none received yet. Kept while the
    // bus sleeps, like the other charge values. RX task.
    uint8_t ChargeMode() const { return m_chs_mode; }

    // Read-only: fetch the full charge-profile array (all "charge locations", profiles 0-3) and
    // publish them for the CLI. Runs the same wake -> handshake -> profile-array GET path as the
    // climate/charge commands but STOPS at the read — it never arms, triggers, or writes a profile,
    // so it is safe on any car. Refused (returns false) if another command is already in flight.
    bool ListProfiles();

    // Result of the most recent ListProfiles(). The RX task publishes LIST_READY/LIST_FAILED; the
    // command task polls this. LIST_PENDING while the read is in flight, LIST_NONE for other ops.
    enum ListState : uint8_t { LIST_NONE = 0, LIST_PENDING, LIST_READY, LIST_FAILED };
    ListState ListStatus() const { return m_list_state; }

    // Copy the profiles captured by the last successful ListProfiles() into out[0..maxOut). Returns
    // the number written. Meaningful once ListStatus() == LIST_READY.
    uint8_t GetProfiles(bap::egolf::Profile* out, uint8_t maxOut) const;

    // One profile-field edit for SetProfile(): a bitmask of the fields to change plus their new values.
    // The RMW reads the whole record back and overwrites ONLY the flagged fields, so every unmodeled
    // byte and the name are preserved verbatim. Which fields apply is per-profile and enforced by the
    // CLI (profile 0 = current/minSoC/temp; charge locations 1-3 = flags/current/targetSoC); this struct
    // itself just carries whatever the caller flagged.
    struct ProfileEdit {
        enum Field : uint8_t {
            F_CURRENT = 0x01,  // maxCurrent (amps; hard-clamped <= 0x20 on write)
            F_MINSOC  = 0x02,  // minChargeLevel %   (profile 0 "Optionen" only)
            F_TGTSOC  = 0x04,  // targetChargeLevel % (charge locations only)
            F_TEMP    = 0x08,  // temperatureRaw     (profile 0 "Optionen" only)
            F_OP      = 0x10,  // operation charge/climate bits (charge locations only)
        };
        uint8_t fields = 0;               // OR of Field bits actually being written
        uint8_t maxCurrent = 0;
        uint8_t minChargeLevel = 0;
        uint8_t targetChargeLevel = 0;
        uint8_t temperatureRaw = 0;
        uint8_t operation = 0;            // desired PO_CHARGING/PO_CLIMATE bits (with F_OP)
    };

    // Write one or more fields of charge profile `pos` (0 = global "Optionen", 1.. = charge locations)
    // via a full-record read-modify-write: read the profile array, overwrite only the fields flagged in
    // `edit`, keep every other byte (incl. the name), and write it back — NO trigger (this is a settings
    // edit, not a start). Confirmed on the BCU's write echo. Reports via ListStatus()/LIST_*. Refused
    // (false) while another command is in flight or if `edit.fields` is empty. maxCurrent is hard-clamped
    // to 0x20 regardless of the requested value (a higher value bricks the car's charging).
    bool SetProfile(uint8_t pos, const ProfileEdit& edit);

    // Profiles ("charge locations") are a VARIABLE-length array (global "Optionen" + N named
    // locations); cap the read at what the 224-byte status reassembler can hold. NOT the timer count.
    static constexpr uint8_t kMaxProfiles = 8;
    // Departure timers are a fixed slot family (func 0x14..). A DIFFERENT data model from profiles:
    // each timer binds to a profile by refId. The e-Golf exposes **3** slots (funcs 0x14/0x15/0x16) —
    // its UI + every capture only ever show timers 1-3 (slot 4 / func 0x17 never broadcasts). See
    // egolf::Timer / funcForTimerSlot.
    static constexpr uint8_t kNumTimers = 3;

    // ---- Departure timers (xvg charge timer ...) ------------------------------------------------
    // All read/publish through the same wake->handshake path as the profile ops and report via
    // ListStatus()/LIST_* (one command in flight at a time; refused with false while busy).
    //
    // Read-only: collect the 3 timer slots + the TimerState enable mask (from the BCU's periodic
    // HEARTBEAT/STATUS broadcast on 0x17332510). Publishes LIST_READY when collected.
    bool ListTimers();
    // Write a recurring departure timer into `slot` (1..3) and enable it. `t` is a full 8-byte record
    // (date bytes 0xFF for recurring; weekday mask; refId = the bound profile 1..3). The record is
    // written on 0x17332501 (our KCAN command id). Only once the car reports the slot with these values
    // is it enabled via an RMW of the mask, so a lost or refused record can't enable the old timer.
    bool SetTimer(uint8_t slot, const bap::egolf::Timer& t);
    // After a failed or timed out SetTimer(): write how far it came, i.e. what the car's timer now is, into out and
    // return true. False if the record was never sent, or after another command.
    bool TimerSetFailureText(char* out, size_t cap) const;
    // Enable/disable a slot: RMW the TimerState mask only (no record write).
    bool EnableTimer(uint8_t slot, bool enable);
    // Copy the timers captured by the last ListTimers() into out[0..min(maxOut,kNumTimers)); sets
    // enabledMask and seen[i] (whether slot i broadcast a record). Meaningful once LIST_READY.
    uint8_t GetTimers(bap::egolf::Timer* out, uint8_t maxOut, uint8_t& enabledMask, bool* seen) const;
    // Whether the TimerState enable mask was actually read this command. If false, enabledMask is the
    // reset default (0) and must NOT be shown as "all disabled" — the enable state is simply unknown.
    bool TimerMaskSeen() const { return m_timer_mask_seen; }
    // After a failed command: if the BCU rejected it with a BAP error, write "rejected by the battery
    // control unit: <name> (error 0xNN)" into out and return true. Used for the failure notification
    // and by the CLI commands.
    bool RejectionText(char* out, size_t cap) const;

    // Per-second tick, forwarded from OvmsVehicleVWeGolf::Ticker1. Holds the NM-wake bridge
    // and backstops lost replies. bus_alive = KCAN has had live traffic within the timeout.
    void Ticker1(bool bus_alive);

    // Feed the BatteryControl BAP status frame (0x17332510) — this DRIVES the state machine
    // (channel open, profile read + arm, command confirmation, HVAC state).
    void IncomingBapStatus(const CAN_frame_t* p_frame);
    // The same BCU status frame heard on FCAN (can2, listen-only) while KCAN sleeps, e.g. during AC
    // charging. PASSIVE only: status metrics and the timer cache, never the command state machine. Uses
    // its own reassembler (both buses carry the BCU while KCAN is awake; sharing one would mix them).
    void IncomingFcanBapStatus(const CAN_frame_t* p_frame);
    // Feed the clima ECU status frame (0x5EA) — the HVAC conditioning bit.
    void IncomingClimaEcuStatus(const CAN_frame_t* p_frame);

    // Abort an in-flight climate wake (e.g. `xvg offline`): release the NM bridge.
    void Abort() { m_phase = CP_IDLE; m_wake_hold = 0; }

    // Terminal 15 on. Remote starts (climate, window heating, charge) are refused then.
    static bool IgnitionOn();

    // True while a command holds its NM wake (the vehicle's `wakeup` session then sends no NM of its own).
    bool WakeActive() const { return m_wake_hold > 0; }

 private:
    // What the in-flight command is doing. Climate and charge share the ENTIRE BCU command path
    // (handshake -> GET profile 0 -> RMW-arm profile 0 -> trigger) because profile 0 is a single
    // shared scratchpad and the immediate trigger acts on whatever op bits it currently holds — so
    // only ONE can be in flight at a time; they differ only in the arm's op bits and the confirm.
    enum BcOp : uint8_t {
        BC_CLIMATE = 0,   // arm PO_CLIMATE  -> trigger start/stop; confirm 49 58 -> ms_v_env_hvac
        BC_CHARGE,        // arm PO_CHARGING -> trigger start/stop; confirm 49 58 (charge state via 0x594)
        BC_SET_CURRENT,   // RMW maxCurrent only, NO trigger (settings edit); confirm on the write echo
        BC_LIST,          // read-only: capture the whole profile array (all charge locations); NO write
        BC_PROFILE_SET,   // RMW selected fields of one profile (pos 0..3), NO trigger; confirm on echo
        BC_TIMER_LIST,    // read-only: collect the 3 departure timers + enable mask; NO write
        BC_TIMER_SET,     // write one timer record (29 5x on 0x17332501), confirm it, then RMW-enable it
        BC_TIMER_ENABLE,  // RMW the TimerState enable mask only (enable/disable a slot); confirm on echo
        BC_WINDOW_HEAT,   // arm op 0x04 / op2 windows (m_param) -> trigger start/stop; confirm from the heater state
    };

    // Shared entry: reset command state, select the op, kick the wake. enable = on/off for
    // climate/charge/heat (ignored/true for set-current); param = clamped amps for BC_SET_CURRENT, the
    // PO2_WINDOW_HEATER_* mask for BC_WINDOW_HEAT.
    bool Begin(BcOp op, bool enable, uint16_t param);
    // Name of an op / of the in-flight op, for log lines and notifications.
    static const char* OpName(BcOp op);
    const char* OpName() const { return OpName(m_op); }
    // A command is in flight. CP_DONE counts: its outcome (failure alert, list / timer result) is only
    // published by the next Ticker1, and a new command would overwrite it. A command always holds the wake
    // bridge until Ticker1 ends it, so a phase left without one can't block later commands.
    bool Busy() const { return m_phase != CP_IDLE && m_wake_hold > 0; }
    bool Refuse(BcOp op, const char* why);  // "<op> refused: <why>" as log + alert (xvg.climate / xvg.charge); false
    // Refuse a remote command (climate / window heating / charge / charge current) while another is in
    // flight.
    bool RefuseBusy(BcOp op);
    static const char* AlertSubtype(BcOp op);
    // Entry for the remote commands: start it, or while busy, accept a repeat of the very command in flight
    // without starting it again (e.g. the scheduled climate restart re-sends ON every 10 s until v.e.hvac is
    // on), and refuse any other one with RefuseBusy().
    bool StartRemote(BcOp op, bool enable, uint16_t param);
    // Ops that arm profile 0 and fire the OperationMode trigger. Climate and charge are confirmed by the
    // 49 58 echo; window heating by the ClimateState heater state (see HeatConfirmMaybe).
    static bool isTriggerOp(BcOp op) {
        return op == BC_CLIMATE || op == BC_CHARGE || op == BC_WINDOW_HEAT;
    }
    bool isTriggerOp() const { return isTriggerOp(m_op); }
    bool isStart() const { return isTriggerOp() && m_enable; }
    // The in-flight command fires the trigger: climate / charge, or a charge current change while charging.
    bool SendsTrigger() const { return isTriggerOp() || (m_op == BC_SET_CURRENT && m_apply); }
    bool isHeatOp() const { return m_op == BC_WINDOW_HEAT; }
    // Window heating: the ClimateState heater bits (byte 6) of the windows the command asks for.
    uint8_t HeatBits() const;
    // Window heating in CP_CONFIRM, on each ClimateState: confirm a start once the BCU's seat / window
    // heater state runs with at least one requested heater on, a stop once none of them runs any more.
    // The 49 58 echo can't confirm these: during climate the BCU answered a windscreen start with 01 at
    // once although no heater came on. The OCU confirms them from the heater state too.
    void HeatConfirmMaybe(uint8_t heaterState, uint8_t heaters);
    // Partial-start note (see kHeatNoteSecs): a ClimateState removes the heaters that came on since,
    // Ticker1 counts down and sends it.
    void HeatNoteUpdate(uint8_t heaterState, uint8_t heaters);
    void HeatNoteTick();

    // Command progress. The BCU's replies advance it; Ticker1 only holds the wake + backstops.
    enum ClimatePhase : uint8_t {
        CP_IDLE = 0,   // no command in flight
        CP_WAKE,       // waking the bus, waiting to first hear the BCU's BAP layer
        CP_HANDSHAKE,  // sent the channel-open handshake, waiting for its ack (49 41/49 42) before
                       // issuing any function GET — the BCU DROPS a GET sent before registration acks
        CP_PROFILE,    // ON: requested the profile array, waiting to read + arm profile 0
        CP_START_CHECK,  // start that needs mains power: PlugState requested, waiting for plugged +
                       // locked before anything is written (StartCheckBegin)
        CP_ARM_WAIT,   // arm write sent, waiting for its "49 59 bx" echo BEFORE the trigger — else the
                       // trigger races the (multi-frame) write and runs the STALE profile-0 op
        CP_TIMER_RECORD,  // timer record sent, waiting for the car to report the slot with its values
                          // BEFORE the enable mask — else a lost record enables the old timer
        CP_CONFIRM,    // trigger sent, waiting for the BCU's "49 58 <flag>" confirmation (window
                       // heating: for the heater state in ClimateState; timers: for the mask echo)
        CP_DONE,       // confirmed; NM bridge releasing
    };

    void SendNmWake();     // one NM frame with the command's wake request (m_nm)
    void SendNmRelease();  // the last NM frame: wake request withdrawn
    static vwegolf_nm::Reason NmReason(BcOp op, bool enable);  // the OCU's wake reason for a command
    bool TxFrame(const uint8_t* frame, uint8_t dlc);  // one BAP frame -> BCU command id (0x17332501)
    bool SendHandshake();   // channel-open GETs "19 42" + "19 41"
    bool SendSegmentedGet(uint8_t func);  // GET "80 04 19 <0x40|func> <asgTxn> 00 00 04"
    bool SendProfileGet();  // GET ProfilesArray "19 59" (reply drives the arm)
    void SendPlugGet();     // GET PlugState "19 50"
    // m_profile0 with the changes of the in-flight op: what SendArm() writes.
    bap::egolf::Profile ArmedProfile() const;
    bool SendArm();         // RA0 read-modify-write: arm the global profile 0 for the in-flight op
    void ArmAndAdvance();   // SendArm(), then on to the write echo or the trigger. Refuses a start with
                            // the ignition on
    // Check before the start of an operation that needs mains power, as the OCU does, once profile 0 is
    // read and before it is written: cable plugged in and locked. Requests the PlugState for kStartCheckMs;
    // if the car reports none, the start goes out unchecked and the BCU decides (error 0x42). Everything
    // else goes straight to ArmAndAdvance().
    void StartCheckBegin();
    void StartCheckPlug(const uint8_t* body, uint16_t len);  // RX: a PlugState in CP_START_CHECK
    void StartCheckTick();                                   // Ticker1 in CP_START_CHECK
    bool EndStartCheck(ClimatePhase next);  // CP_START_CHECK -> next; false if it has already ended
    void FailStart(const char* cause);  // FailCommand() with the reason for the alert (static text)
    // Log-only check of a pos-0 record (RA0 / RA6) the BCU reports to OVMS while a trigger op is in flight,
    // against what SendArm() wrote. Never gates the trigger: the arm echo itself carries no record.
    void LogArmedProfile(const bap::Element& el);
    bool SendTrigger(bool on);  // OperationMode immediate "29 58 00 <flag>"
    bool SendProfileSetWrite();  // BC_PROFILE_SET: apply m_prof_edit onto m_prof_base and write it back

    // Departure-timer TX (all on kCanIdCommand / 0x17332501, like every other command — see TxFrame).
    void SendTimerReads();          // GET the mask while it is not cached, for a list also the slots
    void SendTimerGet(uint8_t slot);  // GET one slot's record
    bool SendTimerRecord();         // write m_timer_write into m_timer_slot (29 5x)
    bool SendTimerMask(uint8_t mask);  // write the TimerState enable mask (29 53)
    // Keep the persistent timer cache current from ANY timer status/broadcast frame (func 0x13 mask /
    // 0x14..17 record). Called for every such frame on 0x17332510, even with no command in flight, so a
    // later set/list can act on the cache immediately instead of waiting ~13 s for a fresh broadcast.
    void UpdateTimerCache(const bap::Element& el);
    // Timer STATUS/HEARTBEAT handler: drive the in-flight timer command off the (already-updated) cache.
    // RX task only.
    void HandleTimerStatus(const bap::Element& el);
    // CP_TIMER_RECORD: compare a report of the slot with the record written; equal -> write the mask.
    void TimerRecordMaybeConfirm(const bap::Element& el);
    // Ambient BCU broadcasts, from either bus: the timer cache and the status properties below.
    void HandleAmbientStatus(const bap::Element& el);

    // ---- Passive BCU status: PlugState 0x10 / ChargeState 0x11 / ClimateState 0x12 ----------------
    // Every status / heartbeat (and the copies inside a GetAll reply) updates the metrics; a change also
    // logs one line, and an abort transition notifies. RX task only, except ClearStatus (Ticker1).
    // `kind` = "status" / "hb" / "getall", for the log line.
    void HandleStatusProperty(uint8_t func, const uint8_t* body, uint16_t len, const char* kind);
    void HandleClimateState(const uint8_t* body, uint16_t len, const char* kind, bool changed);
    void HandleChargeState(const uint8_t* body, uint16_t len, const char* kind, bool changed);
    void HandlePlugState(const uint8_t* body, uint16_t len, const char* kind, bool changed);
    // Bus asleep: the BCU is silent. Climate metrics read "no data" / off (climate can't run asleep);
    // plug / charge metrics keep their last values, since charging continues with the bus asleep.
    void ClearStatus();
    // Climate / seat + window heating abort notifications are held for kAbortHoldSecs (see HeldAbort).
    // HoldAbort runs on each ClimateState (RX task): starts, updates or drops the held notification.
    // SendHeldAbort runs in Ticker1 and sends it once it has been held long enough.
    struct HeldAbort {
        uint8_t state = 0xFF;   // abort value held back, 0xFF = none
        bool stopped = false;   // the session was running ("stopped"), else "not started"
        uint8_t secs = 0;       // seconds held so far
    };
    void HoldAbort(HeldAbort& h, bool heater, uint8_t prev, uint8_t now);
    void SendHeldAbort(HeldAbort& h, bool heater);
    // Whether the BCU's ClimateState currently owns v.e.hvac (fresh, and describing a BCU climate
    // session rather than "ignition on" / "init"); otherwise the clima ECU's 0x5EA bit decides.
    bool BapClimateAuthoritative() const;
    // Window heating with the heater state already as requested, by a ClimateState received since the
    // command began (the wake GetAll carries one): a STOP while it is not running, a START while all the
    // requested heaters run. The OCU checks the heater state after the wake the same way and finishes
    // such a command without arming or triggering. An older ClimateState is not used: a lost one (it is a
    // multi-frame message) could leave a stale state behind.
    bool HeaterAlreadyAsRequested() const;
    // If BC_TIMER_LIST and the cache holds the mask + every slot, publish it (instant list). CP_PROFILE only.
    void TimerListMaybeComplete();
    // If BC_TIMER_SET/ENABLE and the enable mask is cached, start the write: SET the record, ENABLE the
    // mask. CP_PROFILE only; no-op until the mask is known.
    void TimerWriteMaybeStart();
    // RMW the enable mask for the target slot and go to CP_CONFIRM.
    void StartTimerMask();
    // RX path: the command has failed for good. Call it when the failure texts are final.
    void FailCommand();
    bool isTimerOp() const {
        return m_op == BC_TIMER_LIST || m_op == BC_TIMER_SET || m_op == BC_TIMER_ENABLE;
    }
    bool isCliOp() const {  // reports via m_list_state (polled by the CLI), no user notification
        return m_op == BC_LIST || m_op == BC_PROFILE_SET || isTimerOp();
    }
    // NB timers use the SAME command id as climate/charge/profiles: kCanIdCommand (0x17332501). That id
    // is the comfort/"bus-4" channel our KCAN node uses, and the J533 gateway BRIDGES it to the FCAN bus
    // where the BCU lives (on-car: our 0x17332501 writes are forwarded to FCAN and answered; the MIB's
    // 0x17332500 is FCAN-LOCAL and NOT bridged, so a 0x17332500 write from us on KCAN never reaches the
    // BCU — confirmed on-car). We must never transmit on the MIB's 0x17332500 from KCAN.

    canbus* m_bus = nullptr;
    // Reassembles the BatteryControl FSG status stream (0x17332510). Sized to hold the full
    // profile-array telegram (49 59): the ON path GETs it to read the global profile and arm it.
    // The observed 4-profile array is 141 bytes / 21 frames; 224 covers a 5-profile / long-name
    // list with headroom (an over-length array simply fails to reassemble -> no arm -> no trigger).
    bap::AssemblerSetT<2, 224, 4> m_bap_asm;

    bap::egolf::Profile    m_profile0;   // global "Optionen" profile (pos 0), read back for the arm
    bap::egolf::TxnCounter m_txn;        // rolling array-write transaction id (BCU echoes it)

    // SetProfile() pending edit: the target position, the field deltas, and the record read back as the
    // RMW base (kept separate from m_profile0, which is the arm path's pos-0 read-back).
    uint8_t             m_prof_set_pos = 0;
    ProfileEdit         m_prof_edit;
    bap::egolf::Profile m_prof_base;

    // ListProfiles() results: all profiles from the last read-only fetch. The RX task fills these and
    // publishes m_list_state; the command task polls m_list_state, then copies via GetProfiles().
    bap::egolf::Profile m_profiles[kMaxProfiles];   // captured profiles (valid when LIST_READY)
    uint8_t m_profile_count = 0;                    // number of valid entries in m_profiles[]
    // m_list_state is the shared CLI-command result signal (RX publishes, the command task polls): it
    // reports the outcome of the console read/write ops — ListProfiles, ListTimers, Set/Enable
    // timer. LIST_PENDING while in flight, LIST_READY on success, LIST_FAILED on failure/timeout. The
    // remote ops (climate/charge/set-current) don't use it; they notify instead.
    volatile ListState m_list_state = LIST_NONE;

    // Departure-timer PERSISTENT cache: m_timers/m_timer_seen/m_timer_mask are filled from ANY timer
    // status/broadcast on 0x17332510 (UpdateTimerCache), always, and are NOT reset per command or on
    // sleep — so set/list use them immediately. Only a failed SET / ENABLE forgets the mask (SET: also its
    // slot), since the write may have arrived unseen. The car broadcasts on every change (incl. a one-shot
    // firing, which wakes the bus), so the cache self-corrects; "not seen" means only never-yet-heard.
    // The m_timer_* write fields carry the pending SET/ENABLE.
    bap::egolf::Timer m_timers[kNumTimers];         // cached timer records (valid when seen[i])
    bool     m_timer_seen[kNumTimers]  = {};        // slot i has broadcast a record at least once
    uint8_t  m_timer_mask       = 0;                // cached TimerState enable mask (bits 0..3)
    bool     m_timer_mask_seen  = false;            // the enable mask has been cached at least once
    uint8_t  m_timer_slot       = 0;                // SET/ENABLE target slot (1..3)
    bap::egolf::Timer m_timer_write;                // SET: the record to write
    uint8_t  m_timer_target_mask = 0;               // the enable mask we wrote (confirm when it echoes)
    // SET: how far the record came, for TimerSetFailureText().
    enum TimerRecordState : uint8_t {
        TR_NOT_SENT = 0,
        TR_SENT,           // sent, not confirmed: the car has the old or the new record
        TR_REFUSED,        // the only one sent was refused with a BAP error: the car keeps the old record [FW]
        TR_OTHER_PROFILE,  // reported with the new time and days but with m_timer_car_profile
        TR_STORED,         // reported as written
    };
    TimerRecordState m_timer_record = TR_NOT_SENT;
    uint8_t  m_timer_car_profile = 0;               // the profile the car reported (TR_OTHER_PROFILE)
    bool     m_timer_retried    = false;            // the record was sent more than once
    bool     m_timer_resent     = false;            // the record was sent again and is not answered yet...
    uint32_t m_timer_resend_ms  = 0;                // ...last at this time
    uint8_t  m_timer_other_answers = 0;             // re-sent records answered with another profile

    // Passive status state. m_status_seen[] holds each property's last body (index 0 = PlugState,
    // 1 = ChargeState, 2 = ClimateState) for change detection; len 0 = log the next one regardless
    // (reset at the start of each command and on sleep). The *_state members are the last decoded
    // values (0xFF = none yet), used for the abort-transition notifications and v.e.hvac; the climate
    // one resets on sleep, the charge / plug ones persist across sleep (charging continues asleep).
    static constexpr uint8_t kClimateFreshSecs = 30;  // ClimateState heartbeat is ~13 s
    // No status property heard on either bus for this long = the BCU is asleep -> ClearStatus().
    static constexpr uint8_t kStatusSilentSecs = 30;
    uint8_t  m_status_age         = 0xFF;  // seconds since the last status property (any bus)
    bap::AssemblerT<128, 4> m_fcan_asm;    // FCAN copy of the BCU stream (GetAll = 79 bytes)
    struct StatusSeen { uint8_t raw[12]; uint8_t len; };
    StatusSeen m_status_seen[3]   = {};
    // When each property's own status / heartbeat last completed (BapNowMs, same index as
    // m_status_seen; valid while m_status_heard[i]). A GetAll that started before it carries an older
    // value for that property and is not used for it. Cleared by ClearStatus().
    uint32_t m_status_ms[3]       = {};
    bool     m_status_heard[3]    = {};
    uint8_t  m_cs_state           = 0xFF;  // last climateState ("power reduction" while climating = running)
    uint8_t  m_hs_state           = 0xFF;  // last seatheaterWindowState (resets on sleep like m_cs_state)
    uint8_t  m_hs_heaters         = 0;     // heater bits (byte 6) of that ClimateState (resets with it)
    bool     m_cs_since_begin     = false; // a ClimateState arrived since the current command began
    uint8_t  m_cs_age             = 0xFF;  // seconds since the last ClimateState (saturates at 255)
    // An abort value is notified only if the state does not turn back into "running" within this time;
    // one that does is only logged. Longer than one ClimateState heartbeat (~13 s), so the BCU has
    // repeated the state.
    static constexpr uint8_t kAbortHoldSecs = 15;
    HeldAbort m_cs_abort;                  // climate state machine
    HeldAbort m_hs_abort;                  // seat / window heating state machine
    uint8_t  m_chs_state          = 0xFF;  // last chargeState
    uint8_t  m_chs_mode           = 0xFF;  // last chargeMode
    uint8_t  m_plug_lock_state    = 0xFF;  // last plug lockState
    bool     m_status_cleared     = false; // ClearStatus() done since the last status property

    OvmsMetricString* m_ms_climate_state       = nullptr;  // xvg.v.env.climate.state
    OvmsMetricString* m_ms_climate_heaterstate = nullptr;  // xvg.v.env.climate.heaterstate
    OvmsMetricString* m_ms_climate_mode        = nullptr;  // xvg.v.env.climate.mode
    OvmsMetricString* m_ms_climate_heaters     = nullptr;  // xvg.v.env.climate.heaters
    OvmsMetricString* m_ms_climate_raw         = nullptr;  // xvg.v.env.climate.raw
    OvmsMetricBool*   m_ms_front_window        = nullptr;  // xvg.v.env.heated_front_window
    OvmsMetricBool*   m_ms_rear_window         = nullptr;  // xvg.v.env.heated_rear_window
    OvmsMetricString* m_ms_charge_mode         = nullptr;  // xvg.v.c.bcu.mode
    OvmsMetricString* m_ms_charge_state        = nullptr;  // xvg.v.c.bcu.state
    OvmsMetricString* m_ms_charge_raw          = nullptr;  // xvg.v.c.bcu.raw
    OvmsMetricInt*    m_ms_charge_remaining    = nullptr;  // xvg.v.c.bcu.remaining (minutes, -1 = none)
    OvmsMetricString* m_ms_charge_startreason  = nullptr;  // xvg.v.c.bcu.startreason
    OvmsMetricString* m_ms_plug_state          = nullptr;  // xvg.v.c.plug.state
    OvmsMetricString* m_ms_plug_supply         = nullptr;  // xvg.v.c.plug.supply
    OvmsMetricString* m_ms_plug_lock           = nullptr;  // xvg.v.c.plug.lock
    OvmsMetricString* m_ms_plug_lockerror      = nullptr;  // xvg.v.c.plug.lockerror

    ClimatePhase m_phase       = CP_IDLE;
    BcOp    m_op            = BC_CLIMATE;  // which operation the in-flight command performs
    uint8_t m_param         = 0;      // BC_SET_CURRENT: clamped amps; BC_WINDOW_HEAT: window mask
    uint8_t m_armed_op      = 0;      // operation / operation2 profile 0 holds after SendArm() (written
    uint8_t m_armed_op2     = 0;      // or already there), for LogArmedProfile()
    bool    m_enable        = false;  // requested on/off for the in-flight command
    bool    m_bcu_seen      = false;  // BCU (0x17332510) heard since this command's wake
    bool    m_have_profile0 = false;  // global profile 0 read back this command cycle (the arm gate)
    bool    m_arm_skipped   = false;  // SendArm() skipped the write (op already correct) -> no echo coming
    bool    m_apply         = false;  // BC_SET_CURRENT while charging: re-fire the start after the write
                                      // so the RUNNING charge picks up the new current (else it ignores it)
    static constexpr uint32_t kStartCheckMs   = 5000;  // wait for the lock
    static constexpr uint32_t kUnpluggedMinMs = 1000;  // "unplugged" doesn't count before
    uint32_t m_check_start_ms = 0;    // start of CP_START_CHECK (BapNowMs)
    bool    m_seen_unlocked = false;  // last PlugState in CP_START_CHECK: plugged in, not locked
    const char* m_start_cause = nullptr;  // why OVMS did not send the start (FailStart)
    bool    m_no_power      = false;  // last PlugState since the command began: plugged in, no supply
    bool    m_confirmed     = false;  // command done (49 58 echo, write echo, or the heater state for heating)
    bool    m_processing    = false;  // BCU sent Processing "39 58" for our trigger (CP_CONFIRM)
    bool    m_refused       = false;  // a START was processed and then reported failed (49 58 00)
    bool    m_trigger_answered = false;  // window heating: the BCU answered the trigger (49 58 <flag>)
    // A partial window heating start is noted only if the missing heaters are still off a little later:
    // a second heater can come on after the first. The note outlives the command (it does not hold
    // up the next one); a new window heating command drops it, the noted heating stopping sends it at once.
    static constexpr uint8_t kHeatNoteSecs = 10;
    uint8_t m_heat_note_secs    = 0;  // seconds until the note goes out, 0 = none pending
    uint8_t m_heat_note_on      = 0;  // requested heaters (ClimateState bits) that came on
    uint8_t m_heat_note_missing = 0;  // requested heaters still off
    bool    m_error         = false;  // BCU returned a BAP ERROR response to the request
    int16_t m_error_code    = -1;     // that error's code (first body byte), -1 = none sent
    bool    m_tx_fail       = false;  // a CAN write failed and the BCU was never heard
    uint8_t m_wake_hold     = 0;      // Ticker1 countdown for the NM-wake bridge (seconds)
    uint8_t m_phase_secs    = 0;      // seconds in the current phase (lost-reply backstop timer)
    uint8_t m_collect_secs  = 0;      // BC_TIMER_LIST: seconds spent collecting the timer broadcast
    vwegolf_nm::Sender m_nm{VWEGOLF_NM_WAKE_NODE};  // NM wake frames of the in-flight command
};

#endif  // __VEHICLE_VWEGOLF_BAT_CTRL_H__
