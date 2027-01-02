/*
;    Project:       Open Vehicle Monitor System
;	 Subproject:    Integrate VW e-Golf
;
;    (C) 2026  Erick Fuentes <fuentes.erick@gmail.com>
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

#ifndef __VEHICLE_VWEG_H__
#define __VEHICLE_VWEG_H__

#include "can.h"
#include "ovms_command.h"
#include "ovms_config.h"
#include "ovms_log.h"
#include "ovms_metrics.h"
#include "ovms_mutex.h"
#include "vehicle.h"
#ifdef CONFIG_OVMS_COMP_WEBSERVER
#include "ovms_webserver.h"
#endif
#include "vehicle_vwegolf_bat_ctrl.h"  // BatteryControl: remote climate + charge (self-contained)
#include "egolf/variant.h"             // battery variant 190 / 300
#include "egolf/bms.h"                 // battery health values, lifetime counters
#include "egolf/ident.h"               // control unit identification
#include "egolf/charger.h"             // AC charging values (mains, pack, sockets)
#include "egolf/gps.h"                 // GPS values from the infotainment
#include <ctime>
#include <string>

// Poll states — index matches the timing array in poll_pid_t entries.
#define VWEGOLF_OFF 0       // All systems sleeping
#define VWEGOLF_AWAKE 1     // Base systems online
#define VWEGOLF_CHARGING 2  // Base systems online and charging
#define VWEGOLF_ON 3        // All systems online, drivable

// KCAN goes silent within a few seconds of the car sleeping. After this many
// consecutive Ticker1 ticks with no incoming frames, the bus is treated as offline
// and we suppress OCU keepalive transmission to avoid accumulating TX errors.
#define VWEGOLF_BUS_TIMEOUT_SECS 10
// Anti-theft alarm (AlarmTicker): v.e.alarm goes on when both alarm signals have been on for ON_MS, and off when
// the alarm flashing has been off for OFF_MS (or at once when the alarm is no longer set). Neither signal is enough
// alone: "set" is also on while the alarm is only armed. The ignition switched on with the alarm set gives both
// signals for a moment (31 ms seen) until the car has accepted the key, and the flashing for up to 1 s.
#define VWEGOLF_ALARM_ON_MS 1000
#define VWEGOLF_ALARM_OFF_MS 2000

// Car-state model: CHARGING and ON (the states that allow diagnostic polling) are entered only after
// their evidence has held this long. Leaving them, and every other change, happens at once.
#define VWEGOLF_STATE_ENTRY_SECS 30

// `wakeup` session (WakeKcanBus): OVMS holds its NM wake request this long, like the OCU's 10 s
// status wake. The car's gateway keeps the bus up ~15-17 s after an active wake anyway, enough for
// one BCU heartbeat (~13 s). The 0x5A7 frame stops with it.
#define VWEGOLF_WAKE_HOLD_SECS 10
// `wakeup` reports success once the BCU is heard on KCAN; it answers ~0.3 s after the wake frame
// gets through (seen on the car).
#define VWEGOLF_WAKE_ANSWER_MS 3000

// OBD diagnostics on can1 (vehicle_vwegolf_obd.cpp). Opt-in (config xvg obd.enable, default no), read-only
// UDS. can1 is started only while the car is CHARGING, or for `xvg obd read`, and stopped again afterwards.
// Send gate: a request is sent only if a KCAN or FCAN frame and a gateway frame on can1 arrived this recently.
#define VWEGOLF_OBD_GATE_MS 1000
// After the gate closed, it must be open this many poll rounds (seconds) in a row before requests resume.
#define VWEGOLF_OBD_GATE_REOPEN_ROUNDS 3
// Shortest interval in the poll list: after the gate reopens, the list (which starts with all entries due) is
// installed again only once this long has passed since the last request attempt or install.
#define VWEGOLF_OBD_MIN_INTERVAL_MS 60000
// After a can1 start: no request before this time has passed and a gateway frame arrived after it. A start
// into the awake OBD CAN raises the receive error counter for a moment (no acknowledgment can reach the bus
// before the transceiver is enabled), and the ESP32 errata allow the frame after a bus error to be corrupt.
#define VWEGOLF_OBD_SETTLE_MS 2000
// can1 error counters are ignored this long after a start (the start-up errors above stay below 128).
#define VWEGOLF_OBD_ERROR_IGNORE_MS 5000
// When can1 is no longer wanted, the poll list goes at the next poll round; can1 is stopped once it is gone and
// at least this many seconds have passed, so the poller never writes to a stopped bus.
#define VWEGOLF_OBD_STOP_DELAY_SECS 2
// If the poller task has not removed the list by then (stuck or paused), can1 is stopped anyway.
#define VWEGOLF_OBD_STOP_TIMEOUT_SECS 10
// A poll state change queued for the poller but not applied after this many seconds is sent again.
#define VWEGOLF_OBD_STATE_RETRY_SECS 3
// Diagnostic traffic on can1 that OVMS did not send means another tester is on the OBD CAN: no requests
// until this long after its last frame.
#define VWEGOLF_OBD_FOREIGN_HOLD_MS (10 * 60 * 1000)
// The gateway's (J533) frame on the OBD CAN, every 500 ms while it is awake.
#define VWEGOLF_OBD_GATEWAY_ID 0x17F00010
// Battery management system J840 (UDS request / reply ids).
#define VWEGOLF_BMS_TX 0x7E5
#define VWEGOLF_BMS_RX 0x7ED
#define VWEGOLF_BMS_MODE 0x7448  // 1 byte: 0 standby, 1 HV active, 2 balancing, 3/4 ext. charging, ...
// Charging values, read every 60 s: the BMS's energy counter (egolf/bms.h) while the car charges, and on AC also
// (egolf/charger.h) the charger J1050, the HV charge manager J966 (the BCU on KCAN) and the BMS's voltage and current.
#define VWEGOLF_CHARGER_TX 0x744
#define VWEGOLF_CHARGER_RX 0x7AE
#define VWEGOLF_CHGMGR_TX 0x765
#define VWEGOLF_CHGMGR_RX 0x7CF
// Gateway J533 (UDS request / reply ids), read only for `xvg obd ident`.
#define VWEGOLF_GATEWAY_TX 0x710
#define VWEGOLF_GATEWAY_RX 0x77A
// `xvg obd ident`: replies to its requests count as OVMS's own (not another tester) while the session runs and this
// long after it ended (a request still open then is given up within VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS).
#define VWEGOLF_IDENT_REPLY_MS (VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS + 5000)
// A control unit that left this many of these requests in a row without a usable reply is not asked again in this
// charge session. A reply counts as missing this long after its request.
#define VWEGOLF_CHARGE_SILENT_MAX 3
#define VWEGOLF_CHARGE_REPLY_MS 5000
// Longest age of a mains reading for v.c.*, and longest gap the energy sums bridge: two poll intervals plus some
// margin, so a single missed reading changes nothing. After that v.c.* shows the battery side again.
#define VWEGOLF_CHARGE_MAX_AGE_MS 150000
// Battery and mains power count as the same moment (efficiency) if read within this time: one poll round.
#define VWEGOLF_CHARGE_PAIR_MS 15000
// Shortest step of the energy sums: the battery side from the CAN bus comes 10 times per second.
#define VWEGOLF_CHARGE_ENERGY_STEP_MS 10000
// Highest plausible mean power between two readings of the BMS's energy counter, well above what the car can take.
#define VWEGOLF_CHARGE_MAX_KW 100
// Battery health and lifetime counters (egolf/bms.h): read automatically once the car has been CHARGING this long
// without a break, at most once per VWEGOLF_HEALTH_INTERVAL_S (wall clock, also across restarts); a failed
// automatic read is retried once VWEGOLF_HEALTH_RETRY_SECS later in the same charge session.
#define VWEGOLF_HEALTH_CHARGING_SECS 300
#define VWEGOLF_HEALTH_INTERVAL_S (12 * 3600)
#define VWEGOLF_HEALTH_RETRY_SECS 600
// A precise state of health (51E0) is used for v.b.soh while it is at most this old; after that the estimate
// (74CB) takes over, as the battery keeps ageing. The precise value stays visible with its date.
#define VWEGOLF_PRECISE_MAX_AGE_S (183 * 24 * 3600)
// `xvg obd read [wake]`: a read session ends after this long whatever is still open; with `wake` this is also the
// longest OVMS holds the car awake.
#define VWEGOLF_READ_MAX_SECS 60
// A read session whose request has not been sent this long after its start ends (with the send gate's reason):
// normally it goes out after ~7 s (wake, can1 start and settle, gate open 3 rounds).
#define VWEGOLF_READ_SEND_SECS 20
// Minimum time between two reads that wake (or hold) the car, from the start of the last one.
#define VWEGOLF_READ_WAKE_GAP_MS (15 * 60 * 1000)
// All cell voltages and module temperatures while charging: first with the battery health (after
// VWEGOLF_HEALTH_CHARGING_SECS), then every 10 min. The framework checks the cells for deviations from the sixth set
// after a module start on.
#define VWEGOLF_CELLS_SECS 600
// A request (or a read of all cells) without a result after this long is given up (the reply takes well under 1 s).
#define VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS 30000
// Wall-clock times before this (2024-01-01) mean the clock is not set yet (after a power loss, before GPS or the
// network set it): the automatic read waits. Also the lower limit for a valid GPS time from the car.
#define VWEGOLF_CLOCK_VALID_EPOCH 1704067200

// GPS: v.p.gpsmode while the values come from the car (the modem GPS writes its own mode, e.g. "AA").
#define VWEGOLF_GPS_MODE "CAR"
// The modem GPS has priority while its last fix is not older than this (the SIM7670 is asked every 5 s).
#define VWEGOLF_GPS_MODEM_SECS 20
// No lock when no position has arrived for this long, or when the car's GPS time has not advanced for this long (the
// frames are then repeats of an old position).
#define VWEGOLF_GPS_MAX_AGE_MS 5000
// Below this speed (km/h) the GPS course is no usable heading.
#define VWEGOLF_GPS_HEADING_MIN_KPH 5

// Wall-clock time (seconds since 1970) for the battery health schedule; tests can set it.
#ifdef VWEGOLF_NATIVE_TEST
extern time_t vwegolf_test_wall_time;  // 0 = the real clock
#endif
time_t VWeGolfWallTime();

// Milliseconds since boot (FreeRTOS ticks), for the OBD timing. Wraps after ~49 days: compare differences only.
// Name of a car state (VWEGOLF_OFF ... VWEGOLF_ON): xvg.v.state, log and `xvg obd status`.
const char* VWeGolfCarStateName(uint8_t state);

static inline uint32_t VWeGolfNowMs() {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

class OvmsVehicleVWeGolf : public OvmsVehicle {
 public:
    OvmsVehicleVWeGolf();
    ~OvmsVehicleVWeGolf();

    void IncomingFrameCan3(CAN_frame_t* p_frame) override;
    // FCAN (can2, listen-only): 0x191 always, the other charging frames while KCAN sleeps (see the
    // constructor).
    void IncomingFrameCan2(CAN_frame_t* p_frame) override;
    // OBD CAN (can1), only while the OBD diagnostics run (vehicle_vwegolf_obd.cpp).
    void IncomingFrameCan1(CAN_frame_t* p_frame) override;
    // config.changed / config.mounted (param nullptr = all): re-reads the xvg settings.
    void ConfigChanged(OvmsConfigParam* param) override;
    // Battery variant in use (VWEGOLF_VARIANT_190 / _300, or _UNKNOWN), see VariantUpdate().
    int Variant() const { return m_variant.variant; }

    // Poller hooks (vehicle_vwegolf_obd.cpp). PollerStateTicker runs in the poller task at the start of
    // every poll round, before anything is sent: the send gate.
    void PollerStateTicker(canbus* bus) override;
    // Vehicle unload: true only once no PollerStateTicker call is running (see vehicle_vwegolf_obd.cpp).
    bool IsShutdown() override;
    void IncomingPollReply(const OvmsPoller::poll_job_t& job, uint8_t* data, uint8_t length) override;
    void IncomingPollError(const OvmsPoller::poll_job_t& job, int32_t code) override;
    void IncomingPollTxCallback(const OvmsPoller::poll_job_t& job, bool success) override;

    vehicle_command_t CommandHorn();
    vehicle_command_t CommandPanic();
    vehicle_command_t CommandIndicators();
    vehicle_command_t CommandWakeup() override;
    vehicle_command_t CommandClimateControl(bool enable) override;
    // Charge control — shares the BatteryControl (LSG 0x25) command path with climate.
    vehicle_command_t CommandSetChargeCurrent(uint16_t limit) override;  // persistent maxCurrent edit
    vehicle_command_t CommandStartCharge() override;  // immediate charge start (on-car validated)
    vehicle_command_t CommandStopCharge() override;   // immediate charge stop (op-specific; blocked while climate on)
    void SendOcuHeartbeat();
    void SendWakeNm(bool release);  // one NM frame of the `wakeup` session (or its last one)
    bool WakeKcanBus();             // false if the KCAN controller could not be restarted
    void StartWakeHold();           // car already awake: hold it with the NM request (read session)
    void EndWakeSession(const char* why, bool release);

 protected:
    void Ticker1(uint32_t ticker) override;

 private:
    // Decode one frame into metrics. Called for every KCAN frame except 0x191, for every FCAN 0x191,
    // and for the rest of the FCAN charging set while KCAN sleeps — so it must not touch KCAN bus
    // state (idle counter, OCU keepalive).
    void DecodeFrame(CAN_frame_t* p_frame);
    // Program can2's MCP2515 acceptance filter so only the FCAN charging set reaches the CPU.
    void SetFcanFilter();

    // Awake / drivable state, derived from the terminal (0x3C0 KL_15) and READY
    // (0x391) frames in IncomingFrameCan3.
    bool m_kl15_on = false;
    bool m_drivetrain_ready = false;
    // HV electrical system active (0x187 d[1] bit 7 = opendbc Motor_EV_01 HV_Bordnetz_aktiv). While the
    // HV system is up the DC-DC converter supplies the 12V network -> drives v.e.charging12v.
    bool m_hv_active = false;

    // Seconds since the last KCAN (can3) frame arrived. Reset to 0 in IncomingFrameCan3,
    // incremented each second in Ticker1. Bus is alive while < VWEGOLF_BUS_TIMEOUT_SECS.
    // Initialized to timeout so we treat the bus as offline at cold boot.
    uint8_t m_bus_idle_ticks = VWEGOLF_BUS_TIMEOUT_SECS;
    // The same for FCAN (can2): reset in IncomingFrameCan2 for every frame, also while KCAN is awake.
    // FCAN keeps running while the car AC-charges with KCAN asleep.
    uint8_t m_fcan_idle_ticks = VWEGOLF_BUS_TIMEOUT_SECS;

    // Car-state model, from passive evidence only (bus activity, ignition, charging flag). Evaluated
    // once a second from Ticker1; sets xvg.v.state / xvg.v.state.reason, v.e.aux12v and the poll state.
    void UpdateCarState();
    uint8_t m_car_state = VWEGOLF_OFF;
    uint8_t m_car_state_pending = VWEGOLF_OFF;  // CHARGING / ON waiting for VWEGOLF_STATE_ENTRY_SECS
    uint8_t m_car_state_pending_secs = 0;
    OvmsMetricString* m_state_metric = nullptr;         // xvg.v.state
    OvmsMetricString* m_state_reason_metric = nullptr;  // xvg.v.state.reason
    // Reason last published to it (static text, ", pending" appended if set): the text is built only on a change.
    const char* m_state_reason = nullptr;
    bool m_state_reason_pending = false;

    // Seconds since the car's own OCU was last seen: its KN frame 0x17F00067 (every 500 ms while it is
    // awake), an NM frame from its node 0x67 (OVMS never sends as 0x67), or a non-zero 0x5A7. While it
    // is present, OVMS sends no 0x5A7: two senders with different data on one id cause bus errors.
    // Initialized to timeout so cold boot treats the OEM OCU as absent.
    uint8_t m_oem_ocu_idle_ticks = VWEGOLF_BUS_TIMEOUT_SECS;

    // Wake session: NM wake request as the spare node + the 0x5A7 frame (which carries the
    // horn / hazard lights / panic request flags), both once a second from Ticker1, for
    // VWEGOLF_WAKE_HOLD_SECS (longer while `xvg obd read wake` holds it, see m_read_hold). Started only by
    // `wakeup` or `xvg obd read wake`, so OVMS never shows up as a node unasked.
    bool m_wake_session = false;
    uint8_t m_wake_secs = 0;           // seconds since the session started
    bool m_wake_ocu_noted = false;     // "OEM OCU seen" logged for this session
    vwegolf_nm::Sender m_wake_nm{VWEGOLF_NM_WAKE_NODE};
    // BCU status frames (0x17332510) received on KCAN; `wakeup` waits for this to change. Written by
    // the CAN RX task, read by the command's task.
    volatile uint32_t m_kcan_bcu_rx = 0;

    // BatteryControl (LSG 0x25) controller: remote climate AND charge, which share one BAP
    // command path (handshake -> GET profile 0 -> RMW-arm -> trigger). Self-contained (see
    // vehicle_vwegolf_bat_ctrl.h): owns its own spare-node NM wake, independent of the 0x5A7
    // heartbeat above. Ticker1 forwards it a tick; IncomingFrameCan3 forwards it the BCU status
    // (0x17332510) and clima ECU status (0x5EA) frames.
    VWeGolfBatteryControl m_batctrl;

    bool m_horn_requested = false;
    bool m_indicators_requested = false;
    bool m_panic_requested = false;

    // GPS from the car (egolf/gps.h). The CAN RX task only stores the values (m_gps_rx, under m_gps_mutex); GpsTicker
    // publishes them once a second from Ticker1. The metrics run the listeners of ovms_location, which read the
    // config and use the list of locations: that belongs to the events task and must not hold up the CAN RX task.
    void GpsTicker();
    void GpsLost(int satellites = 0);  // no lock, quality 0, position kept; nothing if the modem GPS wrote last
    bool GpsModemTicker();             // once a second; true = the modem GPS has priority
    OvmsMutex m_gps_mutex;
    VWeGolfGpsData m_gps_rx;
    // Events task only:
    int m_gps_modem_secs = VWEGOLF_GPS_MODEM_SECS + 1;  // since the last fix of the modem GPS, counts up to this
    VWeGolfGpsClock m_gps_clock{VWEGOLF_CLOCK_VALID_EPOCH, VWEGOLF_GPS_MAX_AGE_MS};

    // VIN assembly state. Frame 0x6B4 carries the 17-char VIN split across three frames
    // identified by data[0]. We collect all three before committing to the metric.
    uint8_t m_vin_parts_received = 0;
    char m_vin_buf[18] = {};

    // Battery variant (190 / 300), from config xvg variant, the VIN and the stored automatic result (config
    // xvg variant.detected, kept because the VIN is only seen while KCAN is awake). Re-evaluated at start, on
    // config changes and in the Ticker1 after the VIN is complete; sets xvg.b.variant / xvg.b.variant.source.
    // Runs on the events task only (constructor aside), so its state needs no lock.
    void VariantUpdate();
    volatile bool m_variant_vin_ready = false;  // set by the CAN RX task when the VIN is complete
    // Values measured from the car and kept in the config (xvg variant.detected, soh.precise, health.last)
    // belong to one car: config xvg car.id holds the last 6 VIN characters they belong to. A different VIN clears
    // them (the module was moved to another car); settings made by the user are kept.
    void CarIdentityCheck();
    VWeGolfVariantResult m_variant;
    bool m_variant_logged = false;  // first result logged (later ones only on a change)
    OvmsMetricInt* m_variant_metric = nullptr;           // xvg.b.variant
    OvmsMetricString* m_variant_source_metric = nullptr;  // xvg.b.variant.source
    // Regenerative-braking strength, decoded from 0x187 (see IncomingFrameCan3).
    // The e-Golf's five regen levels as a 0..4 scale (least->most): D0 (coast) = 0,
    // D1 = 1, D2 = 2, D3 = 3, B = 4. -1 = N/A (not in gear D or B).
    OvmsMetricInt* m_recup_level = nullptr;

    // Range with a full battery (0x5F5), in miles if the car's display uses miles (0x5F7).
    void UpdateRangeFull();
    void UpdateRangeIdeal();
    uint16_t m_range_full_raw = 0;  // 0 = not received yet
    bool m_range_miles = false;

    // Blower, air recirculation and air direction, from the Climatronic (BAP device 0x01)
    void IncomingClimaStatus(const CAN_frame_t* p_frame);

    // Next inspection, from the service interval display (BAP device 0x12)
    void IncomingServiceStatus(const CAN_frame_t* p_frame);

    // Body signals (comfort bus): window positions, per-door locks, side lights.
    // The door / window frames are driver / passenger based; m_rhd (from 0x32A) maps them to left /
    // right, as the OEM OCU does. Array index: 0 fl, 1 fr, 2 rl, 3 rr.
    bool m_rhd = false;                          // right-hand drive per 0x32A; LHD until the car says so
    OvmsMetricBool* m_rhd_metric = nullptr;      // xvg.v.rhd
    OvmsMetricInt*  m_window[4] = {};            // xvg.v.d.window.*: % open, 0 = closed, -1 = not seen
    OvmsMetricBool* m_door_lock[4] = {};         // xvg.v.d.lock.*: door locked
    int8_t m_lock_mode = -1;                     // 0x583 d[7]: 1 locked, 0 unlocked, -1 not seen yet
    // Anti-theft alarm from 0x583: 1 armed or locked from outside, 0 not armed, -1 not seen yet or not known.
    volatile int8_t m_alarm_armed = -1;
    // v.e.locked = locking mode locked and every door locked (see UpdateLocked in the .cpp).
    void UpdateLocked();
    OvmsMetricBool* m_sidelights = nullptr;      // xvg.v.e.sidelights: side lights (also on with the low beam)
    // Metric index for a driver / passenger based signal. seat: 0 driver, 1 passenger, 2 rear driver
    // side, 3 rear passenger side. LHD: the same; RHD: left and right swapped.
    uint8_t SideIndex(uint8_t seat) const { return m_rhd ? (uint8_t)(seat ^ 1) : seat; }

    // Anti-theft alarm gone off (v.e.alarm). AlarmSignals stores what the car reports (CAN task; AlarmTicker clears it
    // while KCAN is silent), AlarmTicker sets the metric from it (Ticker1).
    void AlarmSignals(bool flashing, bool set);
    void AlarmTicker(bool bus_alive);
    volatile bool m_alarm_flashing = false;  // 0x366 d[1] bit 7: lights flash for the alarm
    volatile bool m_alarm_set = false;       // 0x583 d[3] bit 7: alarm armed or gone off
    volatile uint32_t m_alarm_change_ms = 0;  // when "both on" changed; written before them, read after them

    // `xvg charge profile list` handler: fetch the car's charge profiles (charge locations) via the
    // BatteryControl controller and print them to the writer. Blocks (bounded) while the BCU is woken
    // and answers. Read-only — it never writes a profile.
    void CommandListProfiles(OvmsWriter* writer);
    // `xvg charge profile set` handler: RMW selected fields of one profile (profile 0 = current/minsoc/
    // temp; charge locations 1-3 = flags/current/soc). Blocks (bounded) for the controller's result.
    void CommandSetProfile(OvmsWriter* writer, int argc, const char* const* argv);

    // `xvg windowheat on|off [both|front|rear]`: fire-and-forget remote window heating (like
    // climatecontrol).
    void CommandWindowHeat(OvmsWriter* writer, bool enable, int argc, const char* const* argv);

    // `xvg charge timer ...` handlers. list = read-only; set/enable/disable write to the car
    // (recurring timers only). Each blocks (bounded) for the BatteryControl controller's result.
    void CommandListTimers(OvmsWriter* writer);
    void CommandSetTimer(OvmsWriter* writer, int argc, const char* const* argv);
    void CommandTimerEnable(OvmsWriter* writer, int argc, const char* const* argv, bool enable);
    // Block (bounded) polling the BatteryControl CLI result; true = LIST_READY, else prints the reason.
    bool PollBatCtrlResult(OvmsWriter* writer);

    // ---- OBD diagnostics on can1 (vehicle_vwegolf_obd.cpp) ----
    // can1 is the ESP32's own controller. It is started (ACTIVE) only while it is wanted: obd.enable, no
    // pause, not kept off for the anti-theft alarm (ObdAlarmReason), car CHARGING or a read session
    // (ObdReadAllowsCan1). A stopped can1 keeps its old error flags, and the esp32can bus-off check would then restart
    // it from them: every stop is followed by ClearStatus(), and ObdTicker1 clears flags again if they show up while
    // can1 is off.
    enum ObdCan1 : uint8_t {
        OBD_CAN1_OFF,       // not started by this code (stopped, or never started)
        OBD_CAN1_SETTLING,  // started, waiting VWEGOLF_OBD_SETTLE_MS and a gateway frame
        OBD_CAN1_READY,     // started and settled: requests allowed when the send gate is open
        OBD_CAN1_STOPPING,  // poll list removed, stop after VWEGOLF_OBD_STOP_DELAY_SECS
    };
    enum ObdPause : uint8_t {
        OBD_PAUSE_NONE,
        OBD_PAUSE_MANUAL,  // `xvg obd pause`, until `xvg obd resume`, a module restart or a vehicle module reload
        OBD_PAUSE_ERROR,   // can1 error-passive, until `xvg obd resume` or the car was off
    };
    void ObdInit(OvmsCommand* cmd_xvg);  // metric + commands (constructor)
    void ObdShutdown();                  // destructor: stop can1 if this code started it
    void ObdConfigChanged();             // reads xvg obd.enable, obd.enable.alarm_armed (ObdInit, ConfigChanged)
    void ObdGateTicker(canbus* bus);     // send gate: poll list install / removal (PollerStateTicker)
    // This code started can1 and still runs it (and only then stops it).
    bool ObdOwned() const { return m_obd_can1 != OBD_CAN1_OFF; }
    canbus* ObdCan1Device();             // m_can1, or the can1 device before it was registered
    void ObdReleaseBusyIfStopped();      // can1 run by someone else is free again once it is stopped
    void ObdTicker1();                   // can1 start / stop, pauses (Ticker1, after UpdateCarState)
    void ObdStartCan1();
    void ObdBeginStop(const char* why);
    void ObdStopCan1();
    void ObdSyncPollState();             // resend a poll state change the poller did not get (Ticker1)
    // Send gate: nullptr = open, else why it is closed. Read in the poller task.
    const char* ObdGateClosedReason(uint32_t now) const;
    // xvg obd.enable.alarm_armed = no: why can1 stays off for the anti-theft alarm, nullptr = it may run.
    const char* ObdAlarmReason() const;
    const char* ObdOffReason() const;    // why can1 is not wanted (setting, alarm, pause, car state), nullptr = wanted
    bool ObdForeignActive(uint32_t now) const;
    void ObdCommandStatus(OvmsWriter* writer);
    void ObdCommandPause(OvmsWriter* writer);
    void ObdCommandResume(OvmsWriter* writer);
    void ObdCommandRead(OvmsWriter* writer, bool wake, uint8_t kind = 0);  // kind: ObdReadKind

    // Charge values. Everything here runs in the poller task (CAN frames, poll replies, PollerStateTicker), so the
    // decoders of 0x191 / 0x594 and the replies never write v.c.* at the same time.
    // v.c.voltage / current / power show the mains side while a reading at most VWEGOLF_CHARGE_MAX_AGE_MS old exists
    // (AC charging with the OBD diagnostics on), else the battery side from 0x191 / 0x594.
    enum ChargeRequest : uint8_t {
        CHARGE_REQ_PACK, CHARGE_REQ_CHARGER, CHARGE_REQ_CHGMGR,  // AC charging only
        CHARGE_REQ_COUNTER,                                      // any charging
        CHARGE_REQS
    };
    enum ChargeSource : uint8_t { CHARGE_SRC_NONE, CHARGE_SRC_PACK, CHARGE_SRC_MAINS };
    struct ChargeEnergy {     // one energy sum of the charge session
        double kwh = 0;
        uint32_t ms = 0;      // last sample (0 = none)
        float kw = -1;        // its power, < 0 = not known yet (session start)
    };
    void ChargeInit();                    // metrics (ObdInit)
    void ChargeStarted();                 // 0x594 charging flag set, or seen set for the first time after a restart
    void ChargeEnded();                   // 0x594 charging flag cleared
    bool ChargeMainsFresh() const;        // v.c.* shows the mains side
    void ChargePackSide(float pack_kw);   // 0x191 while charging; pack_kw: positive = charging
    uint8_t ChargeRequestsWanted() const;  // bit mask of ChargeRequest for the poll list
    void ChargeRequestsTicker(uint32_t now);  // each poll round: silent control units, session end
    static int ChargeRequestOf(uint16_t pid);  // ChargeRequest of a request's first DID, -1 = none
    void ChargeReply(uint8_t request, const uint8_t* data, size_t len);
    void ChargeMainsReading(const VWeGolfChargerReading& r);
    void ChargeCounterReading(uint32_t steps);  // v.c.kwh from the BMS's energy counter (1E32)
    bool ChargeCounterFresh() const;
    void ChargeEnergyBegin();             // zero or reload the sums before their first use in a session
    void ChargeEnergyAdd(ChargeEnergy& sum, float kw, uint32_t min_step_ms);
    void ChargeEnergyPublish();
    void ObdBuildPolls(uint8_t charge_requests);
    void ObdBmsModeReply(int mode);
    uint8_t m_charge_source = CHARGE_SRC_NONE;
    uint32_t m_charge_mains_ms = 0;       // last mains reading of this session (0 = none)
    uint32_t m_charge_pack_ms = 0;        // last battery reading from the BMS of this session (0 = none)
    float m_charge_pack_kw = 0;
    uint32_t m_charge_counter_ms = 0;     // last reading of the BMS's energy counter in this session (0 = none)
    uint32_t m_charge_counter_steps = 0;  // its raw value
    double m_charge_counter_kwh = 0;      // v.c.kwh at that moment
    uint8_t m_charge_unanswered[CHARGE_REQS] = {};  // requests in a row without a usable reply
    uint32_t m_charge_sent_ms[CHARGE_REQS] = {};
    uint8_t m_charge_silent = 0;          // bit mask: not asked again in this session
    bool m_charge_dc = false;             // 1DD6 says DC: no charger requests in this session
    uint8_t m_charge_rx[32] = {};         // reply being assembled
    uint8_t m_charge_rx_len = 0;
    ChargeEnergy m_charge_grid;           // v.c.kwh.grid
    ChargeEnergy m_charge_batt;           // v.c.kwh
    double m_charge_total_base = 0;       // v.c.kwh.grid.total at the session start
    bool m_charge_grid_known = false;     // mains sum of this session valid (else v.c.kwh.grid stays undefined)
    bool m_charge_grid_partial = false;   // it misses the time with the alarm armed: not valid until the next charge
    bool m_charge_frame_seen = false;     // a 0x594 frame was decoded since the module started
    bool m_charge_energy_new = false;     // the next charge starts the sums at zero (car seen not charging)
    bool m_charge_energy_loaded = false;  // sums valid (else taken over from the metrics after a restart)
    OvmsMetricString* m_charge_source_metric = nullptr;  // xvg.c.source
    OvmsMetricFloat* m_charge_u1 = nullptr;   // xvg.c.ac.u1
    OvmsMetricFloat* m_charge_u2 = nullptr;   // xvg.c.ac.u2
    OvmsMetricFloat* m_charge_i1 = nullptr;   // xvg.c.ac.i1
    OvmsMetricFloat* m_charge_i2 = nullptr;   // xvg.c.ac.i2
    OvmsMetricFloat* m_charge_p = nullptr;    // xvg.c.ac.p
    OvmsMetricFloat* m_socket_ac = nullptr;   // xvg.c.temp.socket.ac
    OvmsMetricFloat* m_socket_dc = nullptr;   // xvg.c.temp.socket.dc

    // `xvg obd read [wake]` / `xvg obd ident [wake]`: a read session. `read` reads the battery data once, now (the
    // battery health request, then the capacity history, insulation / limits and all cells and modules); `ident` reads
    // the control unit identification. Without `wake` OVMS sends no wake or hold frame: charging, on or awake, it only
    // sends the read requests on can1; asleep, the command refuses. With `wake` (not needed while charging or on): KCAN
    // active -> the car is held awake (wake session) until the reads are done; KCAN idle (asleep, or awake on FCAN
    // only) -> full wake, then the hold; release at the end. The command decides and wakes / holds itself (command
    // task, as `wakeup`), with the guards checked right before; the session then runs in the events task
    // (ObdReadTicker); the requests themselves are the automatic ones (ObdHealthQueue, ObdOneOffQueue, ObdCellsQueue).
    enum ObdReadPhase : uint8_t { READ_NONE, READ_WAKING, READ_RUNNING };
    enum ObdReadRequest : uint8_t {
        READ_REQ_NONE,
        READ_REQ_RESERVED,  // a command is deciding (only one at a time)
        READ_REQ_PLAIN,     // read, nothing else sent
        READ_REQ_WAKE,      // the command woke the car (full wake), session waits for the BCU
        READ_REQ_HOLD,      // the command started holding the awake car
    };
    // What a session reads: the battery data (`xvg obd read`) or the control unit identification (`xvg obd ident`).
    enum ObdReadKind : uint8_t { READ_KIND_BATTERY, READ_KIND_IDENT };
    void ObdReadTicker();                 // events task, start of ObdTicker1
    void ObdReadStart(uint8_t request);
    void ObdReadEnd(const char* result);
    void ObdReadHealthDone(const char* result);  // health result of the session's read: the other parts follow
    void ObdReadCellsDone(const char* result);   // cells result of the session's read
    void ObdReadHistDone(const char* result);    // capacity history result of the session's read
    void ObdReadExtrasDone(const char* result);  // insulation / limits result of the session's read
    void ObdReadCheckDone();                     // all parts in: the read is complete
    void ObdReadAddParts(const char* why);       // the other parts into the result; why = reason for missing ones
    // can1 and requests outside CHARGING: only for a read session, with the car awake or on.
    bool ObdReadAllowsCan1() const {
        return m_read_phase == READ_RUNNING && (m_car_state == VWEGOLF_AWAKE || m_car_state == VWEGOLF_ON);
    }
    volatile uint8_t m_read_request = READ_REQ_NONE;  // command task -> events task
    volatile uint8_t m_read_phase = READ_NONE;        // events task; read by the poller task (gate)
    volatile uint8_t m_read_kind = READ_KIND_BATTERY; // set by the command before it hands the session over
    // The current wake session is held for a read (NM frames past the usual 10 s): set by the command right before it
    // starts or joins the session, cleared whenever the session ends (EndWakeSession).
    bool m_read_hold = false;
    uint32_t m_read_start_ms = 0;
    uint32_t m_read_bcu_before = 0;      // BCU frame count when the wake was sent (answer check; command task)
    uint32_t m_read_wake_ms = 0;         // last time a read woke or held the car (15 min gap; command task)
    const char* m_read_how = "";         // "woken", "car awake", ... (log, status; set by the command)
    uint32_t m_read_first_n = 0;         // first health request number that belongs to this session
    bool m_read_wait_parts = false;      // the session has its health result and waits for the other parts
    uint32_t m_read_first_set = 0;       // first cell set number that belongs to this session
    uint32_t m_read_first_hist = 0;      // first history request number that belongs to this session
    uint32_t m_read_first_extras = 0;    // the same for the insulation / limits request
    char m_read_cells[128] = "";         // the session's cells result, empty until it is in
    char m_read_hist[112] = "";          // the same for the capacity history
    char m_read_extras[96] = "";         // the same for insulation / limits
    bool m_read_done = false;            // the session's read is complete (m_read_result)
    char m_read_result[384] = "";
    // Last finished session, for `xvg obd status` (another task): fixed buffers.
    char m_read_last[416] = "";
    uint32_t m_read_last_ms = 0;

    // Battery health and lifetime counters: one one-off request to the BMS. ObdHealthTicker (Ticker1,
    // events task) decides when a read is wanted and applies results; ObdHealthQueue (ObdGateTicker, poller task)
    // queues the request while the send gate is open and cancels it when the gate closes; the request's callbacks
    // (poller task) only hand the reply over. Its metric and config writes happen in the events task only; the energy
    // totals are also written by the poller task while charging (see ObdCountersApply).
    enum ObdHealthWant : uint8_t { HEALTH_WANT_NONE, HEALTH_WANT_AUTO, HEALTH_WANT_MANUAL };
    enum ObdHealthResult : uint8_t { HEALTH_RESULT_NONE, HEALTH_RESULT_OK, HEALTH_RESULT_FAIL };
    void ObdHealthInit();                // metrics, stored values (ObdInit)
    void ObdHealthTicker();              // Ticker1, after ObdTicker1
    void ObdHealthQueue(const char* gate_closed);  // poller task; gate_closed = ObdGateClosedReason()
    void ObdHealthApply(const std::string& data);
    void ObdCountersApply(const VWeGolfBmsHealth& h);         // lifetime counters of a battery health read
    void ObdParkedApply(const VWeGolfBmsParked& p);           // parked time (74BE) of a battery health read
    static void ObdEnergyTotals(const VWeGolfBmsEnergy& e);   // v.b.energy / coulomb.*.total

    // All 88 cell voltages and 27 module temperatures: 15 one-off requests queued at once, while charging every
    // VWEGOLF_CELLS_SECS, and for `xvg obd read` after its battery health. ObdCellsTicker (Ticker1, events task) decides
    // when a set is wanted and applies it; ObdCellsQueue (ObdGateTicker, poller task) queues the requests, their
    // callbacks collect the replies, and the next round hands the complete set over. A set with a failed request or an
    // implausible value is not used.
    void ObdCellsWant() { __atomic_store_n(&m_cells_want, true, __ATOMIC_SEQ_CST); }
    void ObdCellsQueue(const char* gate_closed);
    void ObdCellsTicker();
    void ObdCellsApply();
    volatile bool m_cells_want = false;               // events task -> poller task
    volatile bool m_cells_inflight = false;           // a set is being read (poller task)
    volatile uint8_t m_cells_result = HEALTH_RESULT_NONE;  // poller task -> events task
    VWeGolfBmsCells m_cells;                          // the set being read; complete when handed over
    uint32_t m_cells_seq = 0;                         // current set: callbacks of an older one do nothing
    volatile uint32_t m_cells_queued_n = 0;           // sets queued so far (poller task)
    uint32_t m_cells_result_n = 0;                    // number of the set the current result belongs to
    uint16_t m_cells_due_secs = VWEGOLF_HEALTH_CHARGING_SECS;  // charging time left until the next set (events task)
    uint32_t m_cells_queued_ms = 0;
    uint8_t m_cells_open = 0;                         // requests without a result
    char m_cells_why[96] = "";                        // why the set failed (poller task, before the result)
    char m_cells_error[96] = "";                      // the same for the status, empty after a success
    volatile uint32_t m_cells_ms = 0;                 // uptime of the last set (status; 0 = none)
    OvmsMetricFloat* m_cell_delta = nullptr;          // xvg.b.cell.delta
    OvmsMetricInt* m_cell_max_num = nullptr;          // xvg.b.cell.max.num
    OvmsMetricInt* m_cell_min_num = nullptr;          // xvg.b.cell.min.num
    OvmsMetricInt* m_module_max_num = nullptr;        // xvg.b.module.max.num
    OvmsMetricInt* m_module_min_num = nullptr;        // xvg.b.module.min.num

    // One one-off request to a control unit (capacity history, insulation / limits, the ident requests): wanted by the
    // events task (Ticker1, read session), queued and given up by ObdOneOffQueue (ObdGateTicker, poller task) once the
    // battery health request is done; its callbacks only hand the reply over; ObdOneOffTake (events task) takes it.
    struct ObdOneOff {
        ObdOneOff(const char* n, const char* w, uint32_t t = VWEGOLF_BMS_TX, uint32_t r = VWEGOLF_BMS_RX)
            : name(n), what(w), tx_id(t), rx_id(r) {}
        const char* const name;          // poll request name ("!v." = removed by the framework on a vehicle unload)
        const char* const what;          // for the log: "capacity history"
        const uint32_t tx_id, rx_id;     // control unit (UDS request / reply id)
        uint16_t pid = 0;                // first DID
        std::string more;                // the further DIDs
        volatile bool want = false;                     // events task -> poller task
        volatile bool inflight = false;                 // queued, no result yet (poller task)
        volatile uint8_t result = HEALTH_RESULT_NONE;   // poller task -> events task
        std::string rx;                  // reply data, written by the poller task before `result` is set
        char why[64] = "";               // why it failed, the same
        uint32_t seq = 0;                // current request: callbacks of an older one do nothing
        volatile uint32_t queued_n = 0;  // requests queued so far (poller task)
        uint32_t result_n = 0;           // number of the request the current result belongs to
        uint32_t queued_ms = 0;
        // Events task (status reads them): automatic read of this charge session done, uptime of the last usable
        // result (0 = none since the module started), why the last read failed (empty after a success).
        bool session = false;
        volatile uint32_t ok_ms = 0;
        char error[96] = "";
        void Want() { __atomic_store_n(&want, true, __ATOMIC_SEQ_CST); }
    };
    void ObdOneOffQueue(ObdOneOff& r, const char* gate_closed);
    void ObdOneOffResult(ObdOneOff& r, void (OvmsVehicleVWeGolf::*apply)(const std::string&),
                         void (OvmsVehicleVWeGolf::*failed)(const char*));
    // Poller task: a one-off request may go out (with the gate open): with the poll list installed (not while the gate
    // waits to resume), or for a read session once the gate has been open the usual rounds (the list's rate limit is
    // about re-sending the list, not these requests).
    bool ObdMaySend() const {
        return m_obd_list_set || (m_read_phase != READ_NONE && m_obd_gate_open_rounds >= VWEGOLF_OBD_GATE_REOPEN_ROUNDS);
    }
    // Events task: a result handed over? Then OK / failed (why in r.why, reply in r.rx); the caller applies it and then
    // calls ObdOneOffDone (ObdOneOffResult does both).
    uint8_t ObdOneOffTake(ObdOneOff& r) const { return Atomic_Get(r.result); }
    static void ObdOneOffDone(ObdOneOff& r) {
        std::string().swap(r.rx);  // frees the reply buffer
        __atomic_store_n(&r.result, (uint8_t)HEALTH_RESULT_NONE, __ATOMIC_SEQ_CST);
    }
    // A wish that can't be served any more (charge ended, read session over, disabled) is dropped.
    void ObdOneOffDropWish(ObdOneOff& r) {
        if (Atomic_Get(r.want) && (!m_obd_enabled || (m_read_phase == READ_NONE && m_car_state != VWEGOLF_CHARGING)))
            __atomic_store_n(&r.want, false, __ATOMIC_SEQ_CST);
    }

    // Capacity history (74CC): queued right after the battery health request (also when that fails) and before the
    // cells. Read with each automatic battery health read, once in a charge session while no history was read since
    // the module started, and for `xvg obd read`. Not kept over a restart.
    void ObdHistInit();                  // metrics (ObdInit)
    void ObdHistTicker();
    void ObdHistApply(const std::string& data);
    void ObdHistFailed(const char* why);
    void ObdHistPublish();               // the % lists from the last read and the battery variant
    ObdOneOff m_hist_req{"!v.xvg.hist", "capacity history"};
    // The numbers of the last read for the status (the lists are in the metrics).
    struct ObdHistSummary {
        int steps = 0;                     // filled quarters
        int first = -1;                    // first quarter where the modules differ; -1 = none
        float last_min = 0, last_max = 0;  // last quarter: lowest and highest module (Ah)
    };
    ObdHistSummary m_hist;
    OvmsMetricVector<float>* m_hist_cap[VWEGOLF_BMS_MODULES] = {};  // xvg.b.hist.cap.mod.01 ... .27
    OvmsMetricVector<float>* m_hist_soh[VWEGOLF_BMS_MODULES] = {};  // xvg.b.hist.soh.mod.01 ... .27
    OvmsMetricVector<float>* m_hist_min = nullptr;   // xvg.b.hist.cap.min
    OvmsMetricVector<float>* m_hist_max = nullptr;   // xvg.b.hist.cap.max
    OvmsMetricInt* m_hist_steps = nullptr;           // xvg.b.hist.steps
    OvmsMetricInt* m_hist_first = nullptr;           // xvg.b.hist.first

    // Insulation resistance and current limits (1E17-1E1E): one request, queued after the history; read with each
    // automatic battery health read and for `xvg obd read`. Not kept over a restart.
    void ObdExtrasInit();                // metrics (ObdInit)
    void ObdExtrasTicker();
    void ObdExtrasApply(const std::string& data);
    void ObdExtrasFailed(const char* why);
    ObdOneOff m_extras_req{"!v.xvg.extras", "insulation and current limits"};
    VWeGolfBmsExtras m_extras;           // last usable reply (status)
    OvmsMetricFloat* m_insulation[4] = {};  // xvg.b.insulation.sys.pos / .bat.pos / .sys.neg / .bat.neg (1E17-1E1A)
    OvmsMetricFloat* m_insulation_min = nullptr;  // xvg.b.insulation.min
    OvmsMetricFloat* m_limit[4] = {};    // xvg.b.limit.charge / .discharge / .charge.pred / .discharge.pred

    // `xvg obd ident [wake]`: software / hardware part numbers of the control units OVMS reads, one request each, only
    // by command (a read session of the "ident" kind). No metrics: log lines and the `xvg obd status` block.
    static const int VWEGOLF_IDENT_UNITS = 4;
    void ObdIdentInit();                 // request DIDs (ObdInit)
    void ObdIdentTicker();               // events task, after ObdExtrasTicker
    void ObdReadIdentDone(int unit, bool answered);
    bool ObdIdentReplyExpected(uint32_t id, uint32_t now) const;  // a reply to an ident request (not another tester)
    ObdOneOff m_ident_req[VWEGOLF_IDENT_UNITS] = {
        {"!v.xvg.ident.bms", "BMS (J840) identification", VWEGOLF_BMS_TX, VWEGOLF_BMS_RX},
        {"!v.xvg.ident.chgmgr", "charge manager (J966) identification", VWEGOLF_CHGMGR_TX, VWEGOLF_CHGMGR_RX},
        {"!v.xvg.ident.charger", "charger (J1050) identification", VWEGOLF_CHARGER_TX, VWEGOLF_CHARGER_RX},
        {"!v.xvg.ident.gateway", "gateway (J533) identification", VWEGOLF_GATEWAY_TX, VWEGOLF_GATEWAY_RX}};
    char m_ident_text[VWEGOLF_IDENT_UNITS][96] = {};  // last result per unit (status; "" = not read in the last run)
    volatile uint32_t m_ident_ms = 0;    // uptime of the last finished ident session (status, reply check; 0 = none)
    uint32_t m_read_first_ident[VWEGOLF_IDENT_UNITS] = {};  // first request number of each unit in this session
    bool m_read_ident[VWEGOLF_IDENT_UNITS] = {};            // the session has this unit's result
    uint8_t m_read_ident_ok = 0;                            // units that answered in this session
    void ObdHealthFailed(const char* why);
    void ObdHealthPublish();             // SOH metrics from the last read, the precise value and the variant
    void ObdHealthForget();              // drop the stored values of another car (CarIdentityCheck)
    void VariantCapacityEvidence(float capacity_ah);  // capacity > 80 Ah: stores "300 capacity"
    volatile uint8_t m_health_want = HEALTH_WANT_NONE;      // events / command task -> poller task
    volatile bool m_health_inflight = false;                // request queued, no result yet (poller task)
    volatile uint8_t m_health_result = HEALTH_RESULT_NONE;  // poller task -> events task
    uint8_t m_health_req_kind = HEALTH_WANT_NONE;  // what the request in flight was for (poller task)
    std::string m_health_rx;     // reply data, written by the poller task before m_health_result is set
    int32_t m_health_rx_err = 0;  // error code of a failed request (NRC > 0, POLLSINGLE_* < 0)
    const char* m_health_cancelled = nullptr;  // the failed request was cancelled: why the gate closed
    bool m_health_timed_out = false;           // the failed request got no result within the timeout
    uint32_t m_health_queued_ms = 0;           // when the request in flight was queued (poller task)
    // Number of the current request (poller task). Its callbacks carry their number and do nothing if it is no
    // longer the current one: a request given up after the timeout can't hand over a late result.
    uint32_t m_health_seq = 0;
    // Requests queued so far (poller task), and the number of the request the current result belongs to: a read
    // session takes the first result of a request queued after it started (an automatic one counts too).
    volatile uint32_t m_health_queued_n = 0;
    uint32_t m_health_result_n = 0;
    uint16_t m_health_chg_secs = 0;    // seconds in CHARGING without a break
    uint8_t m_health_attempts = 0;     // automatic attempts in this charge session
    uint16_t m_health_retry_at = 0;    // m_health_chg_secs when the retry is due (0 = no retry)
    time_t m_health_last = 0;          // wall clock of the last successful read (config xvg health.last)
    uint32_t m_health_last_ms = 0;     // uptime of the last successful read of this boot (status; 0 = none)
    // Texts read by `xvg obd status` (another task) while the events task may rewrite them: fixed buffers, so a
    // concurrent read can at worst see a mixed text, never a freed one.
    char m_health_error[64] = "";      // why the last read failed, empty after a success
    float m_health_capacity_ah = 0;    // pack capacity of the last successful read of this boot (m_health_last_ms)
    bool m_precise_valid = false;      // a precise SOH was ever read (config xvg soh.precise)
    float m_precise_soh = 0;
    char m_precise_date[16] = "";      // YYYY-MM-DD or "unknown"
    bool m_soh_precise_used = false;   // v.b.soh shows the precise value (ObdHealthPublish), for the status text
    OvmsMetricFloat* m_soh_vw = nullptr;               // xvg.b.soh.vw
    OvmsMetricFloat* m_soh_precise = nullptr;          // xvg.b.soh.precise
    OvmsMetricString* m_soh_precise_date = nullptr;    // xvg.b.soh.precise.date
    OvmsMetricString* m_soh_source = nullptr;          // xvg.b.soh.source
    OvmsMetricVector<float>* m_cell_cap = nullptr;     // xvg.b.c.cap
    OvmsMetricVector<float>* m_cell_soh = nullptr;     // xvg.b.c.soh
    OvmsMetricFloat* m_cycles = nullptr;               // xvg.b.cycles
    OvmsMetricFloat* m_consumption = nullptr;          // xvg.b.consumption.avg
    OvmsMetricFloat* m_share_regen = nullptr;          // xvg.b.energy.share.regen
    OvmsMetricFloat* m_share_ac = nullptr;             // xvg.b.energy.share.ac
    OvmsMetricFloat* m_share_ccs = nullptr;            // xvg.b.energy.share.ccs
    OvmsMetricFloat* m_hours_ac = nullptr;             // xvg.b.time.charged.ac
    OvmsMetricFloat* m_hours_dc = nullptr;             // xvg.b.time.charged.dc
    OvmsMetricInt* m_contactor_hv = nullptr;           // xvg.b.contactor.hv
    OvmsMetricInt* m_contactor_ccs = nullptr;          // xvg.b.contactor.ccs
    OvmsMetricFloat* m_parked = nullptr;               // xvg.b.time.parked
    OvmsMetricFloat* m_parked_full = nullptr;          // xvg.b.time.parked.full
    OvmsMetricFloat* m_parked_share = nullptr;         // xvg.b.time.parked.full.share
    OvmsMetricFloat* m_parked_empty = nullptr;         // xvg.b.time.parked.empty
    OvmsMetricFloat* m_parked_cold = nullptr;          // xvg.b.time.parked.cold
    OvmsMetricFloat* m_parked_hot = nullptr;           // xvg.b.time.parked.hot
    OvmsMetricVector<float>* m_parked_state = nullptr;  // xvg.b.time.parked.state
    volatile uint32_t m_parked_ms = 0;  // uptime of the last usable 74BE (status; 0 = none since the module started)
    char m_parked_error[64] = "";       // why the last 74BE was not used, empty after a usable one

    bool m_obd_enabled = false;                    // config xvg obd.enable
    bool m_obd_alarm_armed_ok = true;              // config xvg obd.enable.alarm_armed: also while the alarm is armed
    bool m_obd_ticker_busy = false;                // PollerStateTicker running (atomic access only)
    volatile uint8_t m_obd_can1 = OBD_CAN1_OFF;    // ObdCan1
    volatile uint8_t m_obd_pause = OBD_PAUSE_NONE;  // ObdPause
    bool m_obd_can1_busy = false;    // can1 run by someone else (shell, script): hands off until the car is off
    bool m_obd_start_failed = false; // can1 start failed: no retry until the car was off
    bool m_obd_stopped_by_us = false; // can1 last stopped by this code (and not started by anyone since)
    uint8_t m_obd_stop_secs = 0;
    uint8_t m_obd_state_retry_secs = 0;
    uint32_t m_obd_start_ms = 0;
    // Last frame times (ms, 0 = none yet). Written by IncomingFrameCan1/2/3, which run in the poller task
    // (as PollerStateTicker does); read and cleared by ObdTicker1 (events task) and the obd commands.
    volatile uint32_t m_obd_kcan_ms = 0;
    volatile uint32_t m_obd_fcan_ms = 0;
    volatile uint32_t m_obd_gw_ms = 0;
    volatile uint32_t m_obd_foreign_ms = 0;  // last frame on can1 from someone else
    volatile uint32_t m_obd_foreign_id = 0;
    bool m_obd_foreign_logged = false;       // ObdTicker1: "another tester" episode in progress
    // Frames on can1 that are neither ours, the gateway's nor diagnostic: counted, not a pause. The first
    // VWEGOLF_OBD_OTHER_LOG_IDS different ids are logged once each.
    static const uint8_t VWEGOLF_OBD_OTHER_LOG_IDS = 10;
    uint32_t m_obd_other_frames = 0;
    uint32_t m_obd_other_id = 0;
    uint32_t m_obd_other_logged[VWEGOLF_OBD_OTHER_LOG_IDS] = {};
    uint8_t m_obd_other_logs = 0;
    uint8_t m_obd_mode_lost_ticks = 0;  // can1 seen not ACTIVE while owned (2 in a row = changed from outside)
    // Poller task state.
    bool m_obd_list_set = false;             // poll list installed (= gate open)
    // The installed poll list: the poller keeps the pointer, so it is rebuilt only while no list is installed.
    // At most one entry per charge request (the BMS mode alone takes the pack request's place), + end marker.
    OvmsPoller::poll_pid_t m_obd_polls[CHARGE_REQS + 1] = {};
    uint8_t m_obd_polls_charge = 0;          // the charge requests in it (bit mask)
    uint32_t m_obd_charge_polls_ms = 0;      // last round with requests to the charger units in the list
    uint8_t m_obd_gate_open_rounds = 0;
    const char* m_obd_gate_reason = "not started";
    // Counters for `xvg obd status`.
    uint32_t m_obd_tx = 0, m_obd_tx_fail = 0, m_obd_replies = 0, m_obd_nrc = 0;
    uint32_t m_obd_starts = 0, m_obd_stops = 0, m_obd_gate_closes = 0;
    uint32_t m_obd_last_reply_ms = 0;
    uint32_t m_obd_last_req_ms = 0;  // last request attempt or list install (poller task)
    OvmsMetricInt* m_bms_mode = nullptr;  // xvg.b.bms.mode

#ifdef VWEGOLF_NATIVE_TEST
 public:
    uint8_t test_bus_idle_ticks() const { return m_bus_idle_ticks; }
    uint8_t test_car_state() const { return m_car_state; }
    uint8_t test_obd_can1() const { return m_obd_can1; }
    uint8_t test_obd_pause() const { return m_obd_pause; }
    bool test_obd_can1_owned() const { return ObdOwned(); }
    bool test_obd_can1_busy() const { return m_obd_can1_busy; }
    bool test_obd_start_failed() const { return m_obd_start_failed; }
    uint8_t test_obd_other_logs() const { return m_obd_other_logs; }
    void test_obd_set_ticker_busy(bool busy) { m_obd_ticker_busy = busy; }
    void test_obd_pause_cmd(OvmsWriter* w = nullptr) { ObdCommandPause(w); }
    void test_obd_resume_cmd(OvmsWriter* w = nullptr) { ObdCommandResume(w); }
    void test_obd_status_cmd(OvmsWriter* w) { ObdCommandStatus(w); }
    void test_obd_read_cmd(OvmsWriter* w, bool wake = false) { ObdCommandRead(w, wake); }
    uint8_t test_read_phase() const { return m_read_phase; }
    uint8_t test_read_request() const { return m_read_request; }
    void test_set_read_request(uint8_t r) { m_read_request = r; }
    bool test_wake_session() const { return m_wake_session; }
    bool test_health_inflight() const { return m_health_inflight; }
    bool test_cells_inflight() const { return m_cells_inflight; }
    bool test_hist_inflight() const { return m_hist_req.inflight; }
    bool test_extras_inflight() const { return m_extras_req.inflight; }
    void test_obd_ident_cmd(OvmsWriter* w, bool wake = false) { ObdCommandRead(w, wake, READ_KIND_IDENT); }
    // An ident request of an earlier run still open (given up after VWEGOLF_HEALTH_REQUEST_TIMEOUT_MS).
    void test_ident_busy(int unit) {
        m_ident_req[unit].inflight = true;
        m_ident_req[unit].queued_ms = VWeGolfNowMs();
    }
    uint8_t test_charge_silent() const { return m_charge_silent; }
    uint8_t test_health_want() const { return m_health_want; }
    VWeGolfBatteryControl& test_batctrl() { return m_batctrl; }
    void test_set_timer_cmd(OvmsWriter* w, int argc, const char* const* argv) { CommandSetTimer(w, argc, argv); }
    int test_fcan_filter_sets() const { return m_test_fcan_filter_sets; }
    int m_test_fcan_filter_sets = 0;  // SetFcanFilter() calls
#endif
};

#endif  // __VEHICLE_VWEG_H__
