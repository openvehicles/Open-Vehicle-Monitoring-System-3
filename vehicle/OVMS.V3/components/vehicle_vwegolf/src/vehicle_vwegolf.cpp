/*
;    Project:       Open Vehicle Monitor System
;	 Subproject:    Integrate VW e-Golf
;
;    Changes:
;    February 7 2026: Initial Implementation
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

#include <cstdio>   // snprintf / sscanf — format the profile/timer list rows, parse HH:MM
#include <cstdlib>  // atoi — parse timer slot / profile args
#include <cstring>  // strchr / strlen — tokenize the weekday list
#include "vehicle_vwegolf.h"
#include "bap/bap.h"
#ifndef VWEGOLF_NATIVE_TEST
#include "mcp2515.h"  // FCAN (can2) hardware acceptance filter
#endif

#undef TAG
#define TAG "v-vwegolf"

// 11-bit ranges (0x5F5, 0x5F7): 0x7FD-0x7FF are placeholders, sent in the first frame after a wake (2046 km).
static constexpr uint16_t RANGE_PLACEHOLDER = 0x7FD;

OvmsVehicleVWeGolf::OvmsVehicleVWeGolf() {
    ESP_LOGI(TAG, "Start vehicle module: VW e-Golf");

    // init configs:
    MyConfig.RegisterParam("xvg", "VW e-Golf", true, true);

    // Regenerative-braking strength (numeric, cheap to transmit). Decoded from the
    // gear-selector frame 0x187 in IncomingFrameCan3. -1 until first seen in D/B.
    m_recup_level = MyMetrics.InitInt("xvg.v.recup", SM_STALE_MIN, -1);

    // Body signals from the comfort bus (decoded in DecodeFrame). Windows and per-door locks
    // can't change while the car sleeps, so they go stale slowly: a window left open while parked
    // stays visible. Metric names must be literals (OvmsMetric keeps the pointer).
    m_window[0]    = MyMetrics.InitInt("xvg.v.d.window.fl", SM_STALE_HIGH, -1, Percentage);
    m_window[1]    = MyMetrics.InitInt("xvg.v.d.window.fr", SM_STALE_HIGH, -1, Percentage);
    m_window[2]    = MyMetrics.InitInt("xvg.v.d.window.rl", SM_STALE_HIGH, -1, Percentage);
    m_window[3]    = MyMetrics.InitInt("xvg.v.d.window.rr", SM_STALE_HIGH, -1, Percentage);
    m_door_lock[0] = MyMetrics.InitBool("xvg.v.d.lock.fl", SM_STALE_HIGH, false);
    m_door_lock[1] = MyMetrics.InitBool("xvg.v.d.lock.fr", SM_STALE_HIGH, false);
    m_door_lock[2] = MyMetrics.InitBool("xvg.v.d.lock.rl", SM_STALE_HIGH, false);
    m_door_lock[3] = MyMetrics.InitBool("xvg.v.d.lock.rr", SM_STALE_HIGH, false);
    m_sidelights     = MyMetrics.InitBool("xvg.v.e.sidelights", SM_STALE_MID, false);
    m_rhd_metric     = MyMetrics.InitBool("xvg.v.rhd", SM_STALE_NONE, false);

    // Car state (UpdateCarState): re-evaluated every second, so it never goes stale. Starts OFF until a
    // bus shows activity.
    m_state_metric        = MyMetrics.InitString("xvg.v.state", SM_STALE_NONE, "off");
    m_state_reason_metric = MyMetrics.InitString("xvg.v.state.reason", SM_STALE_NONE, "KCAN and FCAN silent");
    StandardMetrics.ms_v_env_aux12v->SetValue(false);

    // Battery variant (VariantUpdate): unknown until the config, the stored result or the VIN names it.
    m_variant_metric        = MyMetrics.InitInt("xvg.b.variant", SM_STALE_NONE, VWEGOLF_VARIANT_UNKNOWN);
    m_variant_source_metric = MyMetrics.InitString("xvg.b.variant.source", SM_STALE_NONE, "unknown");
    // The base class reads the config before this object exists (ConfigChanged), so evaluate it here.
    VariantUpdate();

    // The J533 gateway rebroadcasts the powertrain/HV frames the module reads — gear (0x187),
    // VIN (0x6B4), SoC, speed — onto KCAN (CAN3) with the comfort/clima traffic, so KCAN has
    // everything while it is awake, except pack current/voltage (0x191): some cars send that only on
    // FCAN. Confirmed in drive captures: gear and VIN both appear on KCAN. CAN1 (OBD) is
    // diagnostic-only, inaccessible while asleep.
    RegisterCanBus(3, CAN_MODE_ACTIVE, CAN_SPEED_500KBPS);  // KCAN — comfort / clima

    // FCAN (CAN2), listen-only, for 0x191 and as a fallback for charging: the car keeps AC charging
    // with KCAN asleep, and FCAN then still carries the BCU status (0x17332510) and the charge /
    // battery frames, with the same payloads as on KCAN (seen on the car). Listen mode never
    // transmits, so it can't wake or disturb the bus. FCAN runs ~900 frames/s; the MCP2515 hardware
    // filter passes only that set (~70/s), see SetFcanFilter(). 0x191 is always taken from here,
    // the other frames only while KCAN is idle (IncomingFrameCan2).
    RegisterCanBus(2, CAN_MODE_LISTEN, CAN_SPEED_500KBPS);
    SetFcanFilter();
    // A can2 restart resets the MCP2515 and turns its filter off (mcp2515::Start()): a shell
    // `can can2 start` or the CAN bus watchdog's Reset(). Unfiltered, FCAN loads the CPU with ~900
    // frames/s. Every restart ends with "power.can2.on", which is queued and so runs after Start() has
    // finished: set the filter again there. For a deliberately unfiltered capture,
    // `can can2 setaccfilter` (no arguments) clears it without a restart.
    MyEvents.RegisterEvent(TAG, "power.can2.on", [this](std::string, void*) { SetFcanFilter(); });

    // The climate controller drives the BCU over the KCAN (comfort) bus.
    m_batctrl.SetBus(m_can3);
    // BCU status metrics (xvg.v.env.climate.*, xvg.v.env.heated_front_window, xvg.v.c.bcu.*,
    // xvg.v.c.plug.*), fed passively from the BCU's PlugState / ChargeState / ClimateState broadcasts.
    m_batctrl.InitStatusMetrics();

    OvmsCommand* cmd_vweg = MyCommandApp.RegisterCommand("xvg", "VW e-Golf controls");
    cmd_vweg->RegisterCommand("offline", "Stop sending OCU keepalive (diagnostic)", [this](...) {
        EndWakeSession("xvg offline", false);
        m_batctrl.Abort();  // also release any in-flight climate NM-wake bridge
        ESP_LOGI(TAG, "OCU keepalive stopped");
    });

    // Remote window heating, separate from cabin climate (`climatecontrol on|off`), the way the OCU
    // runs it: it arms profile 0 for the window heaters and fires the same immediate trigger.
    // Both windows follows the OCU firmware; front / rear alone is an experiment.
    OvmsCommand* cmd_wh = cmd_vweg->RegisterCommand("windowheat", "Remote window heating");
    cmd_wh->RegisterCommand("on", "Start window heating",
                            [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
                                CommandWindowHeat(writer, true, argc, argv);
                            },
                            "[both|front|rear]", 0, 1);
    cmd_wh->RegisterCommand("off", "Stop window heating",
                            [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
                                CommandWindowHeat(writer, false, argc, argv);
                            },
                            "[both|front|rear]", 0, 1);

    // Charge-profile / departure-timer management. `xvg charge profile list` dumps the car's charge
    // profiles ("charge locations"); `xvg charge timer ...` lists and sets the 3 departure timers.
    OvmsCommand* cmd_charge  = cmd_vweg->RegisterCommand("charge", "Charge profile / timer management");
    OvmsCommand* cmd_profile = cmd_charge->RegisterCommand("profile", "Charge profiles (charge locations)");
    cmd_profile->RegisterCommand(
        "list", "List the vehicle's charge profiles",
        [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
            CommandListProfiles(writer);
        });
    // `set` writes selected fields of ONE profile (read-modify-write, no charge/climate trigger). The
    // valid fields differ per profile: profile 0 "Optionen" = current / minsoc / temp; charge locations
    // 1-3 = flags / current / soc. min 3 args (profile + one field/value); max 7 (profile + 3 pairs).
    // (Window heating is no longer a profile setting: the climate arm clears it, see `xvg windowheat`.)
    cmd_profile->RegisterCommand(
        "set", "Set fields of a charge profile",
        [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
            CommandSetProfile(writer, argc, argv);
        },
        "<profile 0-3> <field value>...  (0: current/minsoc/temp; 1-3: flags/current/soc)", 3, 7);

    // Departure timers (recurring). list = read-only; set/enable/disable write to the car
    // (on 0x17332501, like climate/charge). A timer binds to a charge profile by index -> its target SoC.
    OvmsCommand* cmd_timer = cmd_charge->RegisterCommand("timer", "Departure timers");
    cmd_timer->RegisterCommand(
        "list", "List the vehicle's departure timers",
        [this](int, OvmsWriter* writer, OvmsCommand*, int, const char* const*) {
            CommandListTimers(writer);
        });
    cmd_timer->RegisterCommand(
        "set", "Set a recurring departure timer",
        [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
            CommandSetTimer(writer, argc, argv);
        },
        "<slot 1-3> <HH:MM> <days> <profile 1-3>", 4, 5);
    cmd_timer->RegisterCommand(
        "enable", "Enable a departure timer",
        [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
            CommandTimerEnable(writer, argc, argv, true);
        },
        "<slot 1-3>", 1, 1);
    cmd_timer->RegisterCommand(
        "disable", "Disable a departure timer",
        [this](int, OvmsWriter* writer, OvmsCommand*, int argc, const char* const* argv) {
            CommandTimerEnable(writer, argc, argv, false);
        },
        "<slot 1-3>", 1, 1);

    // OBD diagnostics on can1 (opt-in): `xvg obd ...`, xvg.b.bms.mode.
    ObdInit(cmd_vweg);
}

OvmsVehicleVWeGolf::~OvmsVehicleVWeGolf() {
#ifdef CONFIG_OVMS_COMP_WEBSERVER
    MyWebServer.DeregisterPage("/xvg/battmon");
#endif
    ObdShutdown();
    GpsLost();
    MyEvents.DeregisterEvent(TAG);
    MyCommandApp.UnregisterCommand("xvg");
    ESP_LOGI(TAG, "Stop vehicle module: VW e-Golf");
}

class OvmsVehicleVWeGolfInit {
 public:
    OvmsVehicleVWeGolfInit();
} MyOvmsVehicleVWeGolfInit __attribute__((init_priority(9000)));

OvmsVehicleVWeGolfInit::OvmsVehicleVWeGolfInit() {
    ESP_LOGI(TAG, "Registering Vehicle: VW e-Golf (9000)");
    MyVehicleFactory.RegisterVehicle<OvmsVehicleVWeGolf>("VWEG", "VW e-Golf");
}

void OvmsVehicleVWeGolf::SetFcanFilter() {
#ifdef VWEGOLF_NATIVE_TEST
    m_test_fcan_filter_sets++;  // the filter itself is hardware only
#else
    // NB mcp2515::Start() disables the filters, so this must run after the bus is started: once from
    // the constructor, and again after every restart ("power.can2.on", see the constructor).
    mcp2515* bus = (mcp2515*)m_can2;
    if (bus == nullptr) {
        ESP_LOGW(TAG, "can2 not available: FCAN charging fallback has no hardware filter");
        return;
    }
    mcp2515_filter_config_t cfg = {};
    // Mask 0 / filters 0-1 (RX buffer 0): the BCU status id, extended, exact match.
    const uint32_t bcu = bap::egolf::kCanIdStatus;  // 0x17332510
    cfg.mask[0].b.sid = 0x7FF;
    cfg.mask[0].b.eid = 0x3FFFF;
    cfg.filter[0].b.sid = (bcu >> 18) & 0x7FF;
    cfg.filter[0].b.eid = bcu & 0x3FFFF;
    cfg.filter[0].b.exide = 1;
    cfg.filter[1] = cfg.filter[0];
    // Mask 1 / filters 2-5 (RX buffer 1): standard ids with the low nibble don't-care. The EID mask
    // stays 0, so data bytes 0-1 are not compared. On FCAN each pattern matches only wanted frames:
    // 0x13x = 0x131, 0x19x = 0x191, 0x59x = 0x594 + 0x59E, 0x5Cx = 0x5CA (seen on the car). Range
    // (0x5F5) doesn't fit, so it only updates while KCAN is awake.
    cfg.mask[1].b.sid = 0x7F0;
    cfg.filter[2].b.sid = 0x130;
    cfg.filter[3].b.sid = 0x190;
    cfg.filter[4].b.sid = 0x590;
    cfg.filter[5].b.sid = 0x5C0;
    if (bus->SetAcceptanceFilter(cfg) != ESP_OK)
        ESP_LOGW(TAG, "FCAN hardware filter not set: all FCAN frames reach the software filter");
#endif
}

void OvmsVehicleVWeGolf::IncomingFrameCan2(CAN_frame_t* p_frame) {
    m_fcan_idle_ticks = 0;  // FCAN activity counts for the car state even while KCAN is awake
    m_obd_fcan_ms = VWeGolfNowMs();  // OBD send gate

    // 0x191 is always taken from FCAN: not every car has it on KCAN. The rest is the charging
    // fallback. While KCAN is awake it carries those frames itself, so they are ignored here then:
    // nothing is decoded twice, and KCAN alone drives the BCU commands.
    if (p_frame->MsgID != 0x191 && m_bus_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS) return;
    switch (p_frame->MsgID) {
        case 0x131:  // SOC
        case 0x191:  // BMS current / voltage / power (and charge current / power while charging)
        case 0x594:  // HV charge management: charging, type, time to full
        case 0x59E:  // pack temperature
        case 0x5CA:  // energy content
            DecodeFrame(p_frame);
            break;
        case 0x17332510:  // BCU status: passive only, never the KCAN command path
            m_batctrl.IncomingFcanBapStatus(p_frame);
            break;
        default:
            break;  // the hardware filter normally drops everything else
    }
}

void OvmsVehicleVWeGolf::IncomingFrameCan3(CAN_frame_t* p_frame) {
    m_bus_idle_ticks = 0;
    m_obd_kcan_ms = VWeGolfNowMs();  // OBD send gate
    if (p_frame->MsgID == bap::egolf::kCanIdStatus) m_kcan_bcu_rx++;  // `wakeup` waits for the BCU

    if (p_frame->MsgID == 0x191) return;  // taken from FCAN (IncomingFrameCan2)
    DecodeFrame(p_frame);
}

void OvmsVehicleVWeGolf::DecodeFrame(CAN_frame_t* p_frame) {
    uint8_t* d = p_frame->data.u8;

    uint8_t tmp_u8 = 0;
    uint16_t tmp_u16 = 0;
    uint32_t tmp_u32 = 0;
    float tmp_f32 = 0.0F;

    switch (p_frame->MsgID) {
        // TODO: Need to move to verify
        case 0xFD:  // Vehicle speed from ESP module. 16-bit LE in d[4:5], factor 0.01 km/h.
        {
            tmp_u16 = ((uint16_t)(d[4]) >> 0) | ((uint16_t)(d[5]) << 8);
            tmp_f32 = ((float)tmp_u16) * 0.01F;
            StandardMetrics.ms_v_pos_speed->SetValue(tmp_f32);
            // ESP_LOGV(TAG, "0x00FD speed=%.2f km/h", tmp_f32);
            break;
        }
        case 0x131:  // State of charge. d[3] * 0.5%. 0xFE = "not ready" sentinel (127%).
        {
            if (d[3] == 0xFE) break;
            tmp_f32 = ((float)d[3]) * 0.5F;
            StandardMetrics.ms_v_bat_soc->SetValue(tmp_f32);
            UpdateRangeIdeal();
            // ESP_LOGV(TAG, "0x0131 soc=%.1f%%", tmp_f32);
            break;
        }
        case 0x187: {  // Gear selector (PRNDL) + regen-brake stage.
            const uint8_t gear_nibble = d[2] & 0x0F;
            // ESP_LOGV(TAG, "0x187 gear nibble=%d", gear_nibble);
            // Drive mode (Normal/Eco/Eco+) is NOT derived here — B is a gear/regen
            // selection, not a Charisma drive profile. ms_v_env_drivemode is set from
            // the Charisma active profile in frame 0x386 (below).
            if (gear_nibble == 2) {
                // Park
                StandardMetrics.ms_v_env_gear->SetValue(0);
            } else if (gear_nibble == 3) {
                // Reverse
                StandardMetrics.ms_v_env_gear->SetValue(-1);
            } else if (gear_nibble == 4) {
                // Neutral
                StandardMetrics.ms_v_env_gear->SetValue(0);
            } else if (gear_nibble == 5) {
                // Drive
                StandardMetrics.ms_v_env_gear->SetValue(1);
            } else if (gear_nibble == 6) {
                // B mode
                StandardMetrics.ms_v_env_gear->SetValue(1);
            }

            // Regenerative-braking (recuperation) strength. The e-Golf has five
            // regen levels: D0 (coast, no regen), D1, D2, D3, and B (max). D0..D3
            // are selected with the paddles while in gear D; B is its own gear.
            // Exposed as a 0..4 strength (least->most) on xvg.v.recup.
            //
            // State is in this frame's d[1] high nibble; the top bit is always set
            // in operation, so mask it off (rc = low 3 bits). In gear D:
            //   0 = D0 coast (just shifted into D, no stage selected)
            //   1 = D1, 2 = D2, 3 = D3  (paddle regen stages)
            //   5 = D0 with recuperation switched off by the driver (also coast)
            // In gear B rc reads 0, but the gear itself means max regen.
            const uint8_t rc = (d[1] >> 4) & 0x7;

            // d[1] bit 7 (frame bit 15) = HV electrical system active. opendbc vw_mqb.dbc names this
            // frame Motor_EV_01 (sent by the BEV motor ECU) and the bit HV_Bordnetz_aktiv; it matches
            // the "top bit always set in operation" observed here. The DC-DC converter runs whenever
            // the HV system is up, so Ticker1 uses this for v.e.charging12v.
            m_hv_active = (d[1] & 0x80) != 0;
            int recup = -1;                                 // N/A unless in D or B
            if (gear_nibble == 6) {
                recup = 4;                                  // B — max regen
            } else if (gear_nibble == 5) {
                recup = (rc >= 1 && rc <= 3) ? rc : 0;      // D1/D2/D3, else D0 (coast)
            }
            m_recup_level->SetValue(recup);
            // ESP_LOGV(TAG, "0x187 gear=%u rc=%u recup=%d", gear_nibble, rc, recup);
            break;
        }
        case 0x191:  // BMS current, voltage, power.
        {
            // Startup sentinel: d[2]=0xFF decodes to I=2047 A and V=1023.5 V. Discard it.
            if (d[2] == 0xFF) break;

            // Current: 12-bit, factor 1 A. The raw field is charge-positive; negate to
            // the OVMS convention (ms_v_bat_current is output=positive, i.e. discharge
            // positive / charge negative): I = 2047 - raw.
            tmp_u16 = ((uint16_t)(d[1] & 0xf0) >> 4) | ((uint16_t)(d[2]) << 4);
            tmp_f32 = 2047.0F - (float)tmp_u16;
            StandardMetrics.ms_v_bat_current->SetValue(tmp_f32);

            // Voltage: 12-bit, factor 0.25 V.
            tmp_u16 = ((uint16_t)(d[3])) | ((uint16_t)(d[4] & 0xf) << 8);
            tmp_f32 = ((float)tmp_u16) * 0.25F;
            StandardMetrics.ms_v_bat_voltage->SetValue(tmp_f32);

            // Power = V * I, following the output=positive current sign above
            // (ms_v_bat_power is output=positive: positive = driving, negative = charging).
            tmp_f32 = (StandardMetrics.ms_v_bat_voltage->AsFloat() *
                       StandardMetrics.ms_v_bat_current->AsFloat()) /
                      1000.0F;
            StandardMetrics.ms_v_bat_power->SetValue(tmp_f32);

            // Report the DC pack-side current/power as the charge current/power. The comfort
            // bus carries no AC charger-side telemetry — a scan of all ~214 KCAN ids during a
            // full charge found no AC line voltage, AC current, or charger-input power frame;
            // the only live charge measurement is the DC pack side here (0x5AC byte 3 mirrors it
            // as integer amps). ms_v_charge_voltage is likewise the pack voltage (set in 0x594).
            // Sign flips to the charge convention: ms_v_charge_current / ms_v_charge_power are
            // positive while charging, whereas ms_v_bat_current / ms_v_bat_power are output-
            // positive (negative while charging). Without this the app's charge screen shows 0 A.
            // The charging flag is driven by 0x594; when it clears we zero these there.
            // While mains readings come in over the OBD diagnostics, v.c.* shows those instead.
            if (StandardMetrics.ms_v_charge_inprogress->AsBool()) {
                if (!ChargeMainsFresh()) {
                    StandardMetrics.ms_v_charge_current->SetValue(
                        -StandardMetrics.ms_v_bat_current->AsFloat());
                    StandardMetrics.ms_v_charge_power->SetValue(
                        -StandardMetrics.ms_v_bat_power->AsFloat());
                }
                ChargePackSide(-StandardMetrics.ms_v_bat_power->AsFloat());
            }
            // ESP_LOGV(TAG, "0x0191 I=%.1fA V=%.2fV", StandardMetrics.ms_v_bat_current->AsFloat(),
                     // StandardMetrics.ms_v_bat_voltage->AsFloat());
            break;
        }
        // case 0x3D6: //Ladezustand
        //   {
        //     ESP_LOGD(TAG, "chargeState: %x", ((d[6] & 0x30)>>4));
        //     if(((d[6] & 0x30)>>4) == 0x0)
        //     {
        //       StdMetrics.ms_v_charge_state->SetValue("stopped");
        //       ESP_LOGV(TAG, "charging stopped");
        //     }
        //     if(((d[6] & 0x30)>>4) == 0x1)
        //     {
        //       StdMetrics.ms_v_charge_state->SetValue("charging");
        //       ESP_LOGV(TAG, "charging");
        //     }
        //     if(((d[6] & 0x30)>>4) == 0x2)
        //     {
        //       StdMetrics.ms_v_charge_state->SetValue("init");
        //       ESP_LOGV(TAG, "charging init");
        //     }
        //     if(((d[6] & 0x30)>>4) == 0x3)
        //     {
        //       StdMetrics.ms_v_charge_state->SetValue("error");
        //       ESP_LOGV(TAG, "charging error");
        //     }

        //   break;
        //   }
        // GPS (egolf/gps.h): stored here, published by GpsTicker.
        case 0x484:  // precision and heading
        {
            OvmsMutexLock lock(&m_gps_mutex);
            m_gps_rx.precision = VWeGolfGpsDecodePrecision(p_frame->data.u64);
            break;
        }
        case 0x485:  // altitude and UTC time
        {
            OvmsMutexLock lock(&m_gps_mutex);
            m_gps_rx.altitude = VWeGolfGpsDecodeAltitude(p_frame->data.u64);
            m_gps_rx.utc = VWeGolfGpsDecodeUtc(p_frame->data.u64);
            break;
        }
        case 0x486:  // position, satellites and fix type
        {
            OvmsMutexLock lock(&m_gps_mutex);
            m_gps_rx.position = VWeGolfGpsDecodePosition(p_frame->data.u64);
            m_gps_rx.received = true;
            m_gps_rx.received_ms = VWeGolfNowMs();
            break;
        }
        case 0x386:  // Drive mode (Charisma / Fahrprofilauswahl active profile).
        {
            // d[5] = active drive profile: 0x02 = Normal, 0x05 = Eco, 0x08 = Eco+
            // (matches the MIB CharismaProfiles enum auto_normal=2/efficiency=5/range=8).
            // Mapped to ms_v_env_drivemode as 1 = Normal, 2 = Eco, 3 = Eco+, matching the
            // sibling VW e-Up module's v.e.drivemode encoding (1=STD, 2=ECO, 3=ECO+).
            switch (d[5]) {
                case 0x02:
                    StandardMetrics.ms_v_env_drivemode->SetValue(1);
                    break;
                case 0x05:
                    StandardMetrics.ms_v_env_drivemode->SetValue(2);
                    break;
                case 0x08:
                    StandardMetrics.ms_v_env_drivemode->SetValue(3);
                    break;
                default:
                    // Unknown profile value (0x00 = inactive when not drivable) — leave
                    // the last known drive mode.
                    break;
            }
            // ESP_LOGV(TAG, "0x0386 drivemode raw=0x%02x", d[5]);
            break;
        }
        case 0x366:  // Blinkmodi_02: why the turn signal lights flash.
        {
            // d[1] bit 7: the anti-theft alarm has gone off. Steady during the alarm, it does not follow the
            // flashing. Locking (d[1] bit 5), unlocking (d[1] bit 4), the hazard lights (d[2] bit 4) and the panic
            // button of the key fob (d[2] bit 1) have their own bits.
            AlarmSignals((d[1] & 0x80) != 0, m_alarm_set);
            break;
        }
        case 0x583:  // ZV_02: central locking and door open states.
        {
            // d[7] bits 7:6: locking mode, 0x80 = locked, 0x40 = unlocked, for the fob, keyless entry
            // and the interior central-lock button; other values not seen on-car, mode left as is.
            // The mode stays locked when one door is unlocked by pulling its inside handle, so
            // v.e.locked also checks every door's own lock bit (UpdateLocked).
            // d[2] lock bits (BCM firmware analysis; bits 4 / 5 seen on another e-Golf only), "requested"
            // about 0.3 s before "confirmed": bit 2 / bit 0 locked from inside (also ignition switched on
            // after a fob lock; bit 0 clears while a door is unlocked by its inside handle), bit 3 / bit 1
            // locked from outside, bit 5 / bit 4 the same with safelock, bit 6 only the driver side
            // unlocked (single fob press), bit 7 tailgate unlocked or open. Bit 1 alone reads a car locked
            // from inside as unlocked.
            // d[3] bit 7: anti-theft alarm armed or triggered. Set about 30 s after locking from outside.
            // d[3] bits 4:0 (1 = open): tailgate, rear passenger side, rear driver side, passenger,
            // driver. d[6] bit 2 / bit 4: rear door driver side / passenger side locked. Driver /
            // passenger based like the window frames (OEM OCU); SideIndex() maps them to left / right.
            if ((d[7] & 0xC0) == 0x80)
                m_lock_mode = 1;
            else if ((d[7] & 0xC0) == 0x40)
                m_lock_mode = 0;
            // The alarm state for the OBD diagnostics (ObdAlarmReason). Locked from outside counts as armed
            // at once, before the alarm bit is set. Unlocked or locked from inside: not armed.
            const bool obd_allowed = ObdAlarmReason() == nullptr;
            if ((d[2] & 0x0A) || (d[3] & 0x80))
                m_alarm_armed = 1;
            else if ((d[7] & 0xC0) == 0x40 || (d[2] & 0x05))
                m_alarm_armed = 0;
            else
                m_alarm_armed = -1;
            // Close the send gate now, not at the next poll round (up to 1 s later): queued requests are cancelled.
            // Frames are decoded in the poller task, as PollerStateTicker runs.
            if (obd_allowed && ObdAlarmReason() != nullptr) PollerStateTicker(m_can1);
            {
                OvmsMetricBool* const door[4] = {StdMetrics.ms_v_door_fl, StdMetrics.ms_v_door_fr,
                                                 StdMetrics.ms_v_door_rl, StdMetrics.ms_v_door_rr};
                for (uint8_t seat = 0; seat < 4; seat++)
                    door[SideIndex(seat)]->SetValue(((d[3] >> seat) & 0x1) != 0);
            }
            StdMetrics.ms_v_door_trunk->SetValue((d[3] & 0x10) >> 4);
            m_door_lock[SideIndex(2)]->SetValue((d[6] & 0x04) != 0);
            m_door_lock[SideIndex(3)]->SetValue((d[6] & 0x10) != 0);
            UpdateLocked();
            AlarmSignals(m_alarm_flashing, (d[3] & 0x80) != 0);  // d[3] bit 7: alarm armed or gone off
            // ESP_LOGV(TAG, "0x0583 lock=0x%02x fl=%u fr=%u rl=%u rr=%u trunk=%u", d[7],
                     // d[3] & 0x1, (d[3] & 0x2) >> 1, (d[3] & 0x4) >> 2, (d[3] & 0x8) >> 3,
                     // (d[3] & 0x10) >> 4);
            break;
        }
        case 0x594:  // HV charge management
        {
            // 0x594 => AC/DC charging, is climate timer active or not, plug connected (secured or
            // not), programmed cabin temp, charging active, time until HV battery full in 5min
            // steps
            tmp_u16 = ((uint16_t)(d[1] & 0xf0) >> 4) | ((uint16_t)(d[2] & 0x1f) << 4) |
                      0;  // Faktor 5 Offset 0, Minimum 0, Maximum 2545 [5min] Initial 2550
            tmp_u16 = (uint16_t)tmp_u16;
            tmp_u16 = (((int16_t)tmp_u16) * 5);
            StdMetrics.ms_v_charge_duration_full->SetValue(
                tmp_u16,
                Minutes);  // working          // Estimated time remaing for full charge [min]

            tmp_u8 = ((uint8_t)(d[2] & 0x60) >> 5) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 3 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            if (tmp_u8 == 0x1) {
                StdMetrics.ms_v_charge_timermode->SetValue(true);  // True if timer enabled
            } else {
                StdMetrics.ms_v_charge_timermode->SetValue(false);  // false if timer disabled
            }

            {
                bool was_charging = StdMetrics.ms_v_charge_inprogress->AsBool();
                bool is_charging = (d[3] & 0x20) != 0;  // bit 5 of d[3]
                StdMetrics.ms_v_charge_inprogress->SetValue(is_charging);
                // Before the charge state changes, so the charge notifications have the right energy values.
                // v.c.charging is kept over a module restart, so the first frame after one counts as a start too.
                if (is_charging && (!was_charging || !m_charge_frame_seen)) ChargeStarted();
                m_charge_frame_seen = true;
                if (!is_charging) {
                    if (was_charging) ChargeEnded();
                    m_charge_energy_new = true;
                }
                if (is_charging) {
                    StdMetrics.ms_v_charge_state->SetValue("charging");
                    if (!ChargeMainsFresh())
                        StdMetrics.ms_v_charge_voltage->SetValue(
                            StandardMetrics.ms_v_bat_voltage->AsFloat());
                } else if (was_charging) {
                    // Only flag "stopped" on a genuine charging->not-charging transition, NOT on
                    // every idle frame. Writing "stopped" unconditionally means the first idle
                    // 0x594 after any OVMS (re)start changes ms_v_charge_state from "" to
                    // "stopped", which the vehicle framework reports as a charge-stop — a spurious
                    // "Not charging" alert every time the parked/unplugged car is powered off.
                    // Leaving charge_state untouched when never charging avoids it; CommandStat
                    // still renders "Not charging" for an empty/plug-less state.
                    StdMetrics.ms_v_charge_state->SetValue("stopped");
                    // Charge ended: 0x191 stops mirroring the pack current into the charge
                    // metrics, so zero them here or the app keeps showing the last charge value.
                    StdMetrics.ms_v_charge_current->SetValue(0);
                    StdMetrics.ms_v_charge_power->SetValue(0);
                }
                // The charge start/stop push notifications are emitted by the vehicle framework
                // off the ms_v_charge_state transitions above (OvmsVehicle::NotifyChargeState);
                // calling NotifyChargeStart()/NotifyChargeStopped() here too would double-notify.
            }

            tmp_u16 = ((uint16_t)(d[3] & 0xc0) >> 6) | ((uint16_t)(d[4] & 0x7f) << 2) |
                      0;  // Faktor 50 Offset 0, Minimum 0, Maximum 25450 [W] Initial 25500
            tmp_u16 = (uint16_t)tmp_u16;
            tmp_u16 = (((int16_t)tmp_u16) * 50);  // maximum charging power

            tmp_u8 = ((uint8_t)(d[4] & 0x80) >> 7) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            if (tmp_u8 == 0x1) {
                // parking climate control timer set
            } else {
                // parking climate control timer not set
            }

            tmp_u8 = ((uint8_t)(d[5] & 0x1) << 0) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            if (tmp_u8 == 0x1) {
                // error charging plug
            } else {
                // no error charging plug
            }

            tmp_u8 = ((uint8_t)(d[5] & 0x2) >> 1) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            if (tmp_u8 == 0x1) {
                // error charging plug lock
            } else {
                // no error charging plug lock
            }

            tmp_u8 = ((uint8_t)(d[5] & 0xc) >> 2) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 3 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            // Active HV mode, NOT the cable: 0 idle (also after a finished charge with the cable
            // still plugged in), 1 AC charging, 2 DC charging, 3 parking climate (also without a
            // cable). So it only sets the charge type; the charge port comes from the plug status
            // in d[6] below.
            switch (tmp_u8) {
                case 0x1: {
                    StdMetrics.ms_v_charge_type->SetValue("type2");
                    break;
                }
                case 0x2: {
                    StdMetrics.ms_v_charge_type->SetValue("ccs");
                    break;
                }
                default:
                    break;
            }

            tmp_u8 = ((uint8_t)(d[5] & 0x10) >> 4) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            if (tmp_u8 == 0x1) {
                // vehicle connected to power grid
            } else {
                // vehicle not connected to power grid
            }

            tmp_u8 = ((uint8_t)(d[5] & 0x60) >> 5) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 3 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            switch (tmp_u8) {
                case 0x0: {
                    // no HV request
                    break;
                }
                case 0x1: {
                    // charging request
                    break;
                }
                case 0x2: {
                    // conditioning request
                    break;
                }
                case 0x3: {
                    // climatisation request
                    break;
                }
            }

            // tmp_u8 =
            // ((uint8_t) (d[5] & 0x80) >> 7) |
            // 0; // Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // tmp_u8 = (uint8_t) tmp_u8;
            // if(tmp_u8 == 0x1)
            // {
            //   // no conditioning cabin request
            // }
            // else
            // {
            //   //conditioning cabin request
            // }

            tmp_u8 = ((uint8_t)(d[6] & 0xc) >> 2) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 3 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            switch (tmp_u8) {
                case 0x0: {
                    // no conditioning request
                    break;
                }
                case 0x1: {
                    // instant conditioning request
                    break;
                }
                case 0x2: {
                    // timed conditioning request
                    break;
                }
                case 0x3: {
                    // error conditioning request
                    break;
                }
            }

            tmp_u8 = ((uint8_t)(d[6] & 0x30) >> 4) |
                     0;  // Faktor 1 Offset 0, Minimum 0, Maximum 3 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;
            // Plug status: charge port "open" = a cable is plugged in, locked or not. The framework's
            // status display gates on ms_v_door_chargeport — without it, the "Not charging" fallback
            // always shows regardless of charge_inprogress.
            switch (tmp_u8) {
                case 0x0: {
                    // plug status init (the first 0x594 after a wake): keep the last state
                    break;
                }
                case 0x1: {
                    // no plug detected
                    StdMetrics.ms_v_door_chargeport->SetValue(false);
                    break;
                }
                case 0x2:    // plug detected but not locked (also while the lock moves)
                case 0x3: {  // plug detected and locked
                    StdMetrics.ms_v_door_chargeport->SetValue(true);
                    break;
                }
            }
            // StdMetrics.ms_v_charge_state;                  // charging, topoff, done, prepare,
            // timerwait, heating, stopped StdMetrics.ms_v_charge_substate;               //
            // scheduledstop, scheduledstart, onrequest, timerwait, powerwait, stopped, interrupted

            tmp_u8 = ((uint8_t)(d[7] & 0x1F) << 0) |
                     0;  // Faktor 0.5 Offset 15.5, Minimum 15.5, Maximum 29.5 [°C] Initial 30.5
            tmp_u8 = (uint8_t)tmp_u8;
            tmp_f32 = ((float)tmp_u8) * 0.5F + 15.5F;
            StandardMetrics.ms_v_env_cabinsetpoint->SetValue(
                tmp_f32);  // working            // Cabin setpoint temperature [°C]

            tmp_u8 = ((uint8_t)(d[7] & 0x20) >> 5) |
                     0;                /// Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;  // 0x0 no rear window heating 0x1 rear window heating
            // if(tmp_u8 == 0x1)
            // {
            //   //
            // }
            // else
            // {
            //   //
            // }

            tmp_u8 = ((uint8_t)(d[7] & 0x40) >> 6) |
                     0;                /// Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            tmp_u8 = (uint8_t)tmp_u8;  // 0x0 no hv bat conditioning 0x1 hv bat conditioning
            // if(tmp_u8 == 0x1)
            // {
            //   //
            // }
            // else
            // {
            //   //
            // }

            // Bit 7 is the BCU's front window heating request, not the heater state, so it is not
            // decoded: xvg.v.env.heated_front_window comes from the BCU's ClimateState (0x12).

            // ESP_LOGV(TAG, "0x0594 charging=%d timer=%d type=%s setpoint=%.1f°C",
                     // StdMetrics.ms_v_charge_inprogress->AsBool(),
                     // StdMetrics.ms_v_charge_timermode->AsBool(),
                     // StdMetrics.ms_v_charge_type->AsString().c_str(),
                     // StdMetrics.ms_v_env_cabinsetpoint->AsFloat());

            break;
        }
        case 0x59E:  // BMS battery pack temperature. Factor 0.5°C, offset -40°C.
        {
            // 0xFE/0xFF are startup sentinels (decode to 87/87.5°C). Discard them.
            if (d[2] >= 0xFE) break;
            tmp_f32 = ((float)d[2]) * 0.5F - 40.0F;
            StandardMetrics.ms_v_bat_temp->SetValue(tmp_f32);
            // ESP_LOGV(TAG, "0x059E bat_temp=%.1f°C", tmp_f32);
            break;
        }
        case 0x5A7:
        {
            // OEM OCU heartbeat: any non-zero payload means the car's OCU is still active.
            // Reset the idle counter so we don't wake while our heartbeat would collide with it.
            if (d[0] | d[1] | d[2] | d[3] | d[4] | d[5] | d[6] | d[7]) m_oem_ocu_idle_ticks = 0;
            break;
        }
        case 0x17F00067:  // the OCU's KN frame, every 500 ms while it is awake
        case 0x1B000067:  // NM from the OCU's node (OVMS never sends as node 0x67)
            m_oem_ocu_idle_ticks = 0;
            break;
        case 0x5CA:  // HV battery energy content. 11-bit, factor 50 Wh → kWh.
        {
            // Near-max raw value (upper 7 bits of d[2] all set) is a startup sentinel
            // that decodes to ~102 kWh — well above the physical 35.8 kWh capacity.
            if ((d[2] & 0x7F) == 0x7F) break;
            tmp_u16 = ((uint16_t)(d[1] & 0xf0) >> 4) | ((uint16_t)(d[2] & 0x7f) << 4);
            tmp_f32 = ((float)tmp_u16) * 50.0F / 1000.0F;
            StandardMetrics.ms_v_bat_capacity->SetValue(tmp_f32);
            // ESP_LOGV(TAG, "0x05CA bat_capacity=%.1f kWh", tmp_f32);
            break;
        }
        case 0x5EA:  // Clima ECU status: cabin temperature and HVAC conditioning bit.
        {
            // HVAC conditioning state (d[3] bit 3) is owned by the climate controller;
            // forward it there. Done before the cabin-temp sentinel guard so HVAC always
            // tracks even when the temperature reads the startup sentinel.
            m_batctrl.IncomingClimaEcuStatus(p_frame);

            // Cabin temperature: 10-bit, factor 0.1°C, offset -40°C.
            // Near-max raw value is a startup sentinel decoding to ~62°C. Discard it.
            tmp_u16 = ((uint16_t)(d[6] & 0xfc) >> 2) | ((uint16_t)(d[7] & 0xf) << 6);
            if (tmp_u16 >= 0x3FE) break;
            tmp_f32 = ((float)tmp_u16) * 0.1F - 40.0F;
            StandardMetrics.ms_v_env_cabintemp->SetValue(tmp_f32);
            // ESP_LOGV(TAG, "0x05EA clima_cabin=%.1f°C d3=%02x", tmp_f32, d[3]);
            break;
        }
        case 0x5F5:  // Reichweite_01: range at the current average consumption
        {
            // Estimated range (matches instrument cluster display): 11-bit, always in km.
            tmp_u16 = ((uint16_t)(d[3] & 0xe0) >> 5) | ((uint16_t)(d[4]) << 3);
            if (tmp_u16 >= RANGE_PLACEHOLDER) break;
            StandardMetrics.ms_v_bat_range_est->SetValue((float)tmp_u16);

            // Range with a full battery: 11-bit, in the distance unit of the display (0x5F7).
            tmp_u16 = ((uint16_t)(d[0])) | ((uint16_t)(d[1] & 0x7) << 8);
            if (tmp_u16 >= RANGE_PLACEHOLDER) break;
            m_range_full_raw = tmp_u16;
            UpdateRangeFull();
            break;
        }
        case 0x5F7:  // Reichweite_02: range as displayed
        {
            // d[0] bit 6: distance unit of the display, 1 = miles. Not valid while the displayed range (bits 7-17) is a
            // placeholder.
            tmp_u16 = (d[0] >> 7) | ((uint16_t)(d[1]) << 1) | ((uint16_t)(d[2] & 0x3) << 9);
            if (tmp_u16 >= RANGE_PLACEHOLDER) break;
            m_range_miles = (d[0] & 0x40) != 0;
            UpdateRangeFull();
            break;
        }
        case 0x65A:  // BCM_01: bonnet/hood open.
        {
            // d[3] bit 7: bonnet switch, set as soon as the release pops the bonnet and clear when it is
            // closed (the bit the OEM OCU reads). d[4] bit 0 (MHWIVSchalter) is set exactly 10 s later and
            // stayed set after closing with the ignition off, so it is not used.
            StdMetrics.ms_v_door_hood->SetValue((d[3] & 0x80) != 0);
            // ESP_LOGV(TAG, "0x065A hood=%u", (d[3] & 0x80) != 0);
            break;
        }
        case 0x66E:  // InnenTemp: cabin interior temperature sensor.
        {
            // 0xFE is the ECU's "not ready" sentinel (decodes to 77°C). Discard it.
            if (d[4] == 0xFE) break;
            tmp_f32 = ((float)d[4]) * 0.5F - 50.0F;
            StandardMetrics.ms_v_env_cabintemp->SetValue(tmp_f32);
            // ESP_LOGV(TAG, "0x066E cabin_temp=%.1f°C", tmp_f32);
            break;
        }
        // 0x6B0 / 0x6B5 decode temperature sensors not yet mapped to a metric — no-op handlers, left
        // commented out (decode intact) until someone wires them to a metric:
        // case 0x6B0:  // FS temperature sensor (windshield/front area).
        // {
        //     tmp_f32 = ((float)d[4]) * 0.5F - 40.0F;
        //     ESP_LOGV(TAG, "0x06B0 fs_temp=%.1f°C", tmp_f32);
        //     break;
        // }
        case 0x6B4: {
            // This message contains the VIN in 3 parts, with the first byte identifying the frame.
            // We only set the VIN after all three parts have been received. Once the VIN has been
            // set, we ignore future VIN frames.
            uint8_t frame_idx = d[0];
            // ESP_LOGV(TAG, "0x6B4 frame_idx=%d parts=0x%02x", frame_idx, m_vin_parts_received);
            if (m_vin_parts_received == 0x07) {
                // We've already received three VIN frames and set the VIN in the metrics.
                break;
            } else if (frame_idx == 0) {
                m_vin_buf[0] = d[5];
                m_vin_buf[1] = d[6];
                m_vin_buf[2] = d[7];
                m_vin_parts_received |= 0x01;
            } else if (frame_idx == 1) {
                memcpy(&m_vin_buf[3], &d[1], 7);
                m_vin_parts_received |= 0x02;
            } else if (frame_idx == 2) {
                memcpy(&m_vin_buf[10], &d[1], 7);
                m_vin_parts_received |= 0x04;
            }

            if (m_vin_parts_received == 0x07) {
                // Set the VIN now that we've received all three parts.
                m_vin_buf[17] = '\0';
                StandardMetrics.ms_v_vin->SetValue(m_vin_buf);
                // Evaluated in Ticker1, not here: this is the CAN RX task, and VariantUpdate may write the
                // config (flash) and runs on the events task otherwise (ConfigChanged).
                __atomic_store_n(&m_variant_vin_ready, true, __ATOMIC_SEQ_CST);
            }
            break;
        }
        // case 0x6B5:  // Ambient temperature: solar sensor and outside air.
        // {
        //     tmp_u16 = ((uint16_t)(d[6])) | ((uint16_t)(d[7] & 0x7) << 8);
        //     ESP_LOGV(TAG, "0x06B5 solar_sensor=%.1f°C", ((float)tmp_u16) * 0.1F - 40.0F);
        //     tmp_u16 = ((uint16_t)(d[2])) | ((uint16_t)(d[3] & 0x3) << 8);
        //     ESP_LOGV(TAG, "0x06B5 air_sensor=%.1f°C", ((float)tmp_u16) * 0.1F - 40.0F);
        //     break;
        // }
        case 0x6B7:  // AussenTemp gefiltert Kilometerstand
        {
            tmp_u32 =
                ((uint32_t)(d[0] & 0xff) << 0) | ((uint32_t)(d[1] & 0xff) << 8) |
                ((uint32_t)(d[2] & 0xf) << 16) |
                0;  // odometer Faktor 1 Offset 0, Minimum 0, Maximum 1045873 [km] Initial 1045874
            tmp_u32 = (uint32_t)tmp_u32;
            // tmp_f32 = ((float)tmp_u32)*1.0F;
            StandardMetrics.ms_v_pos_odometer->SetValue(tmp_u32);  // working
            // ESP_LOGV(TAG, "0x06B7 odo=%u km", tmp_u32);

            // Park time: 17-bit field at bit offset 20, factor 1 s.
            // d[2] bits [7:4] → result bits [3:0], d[3] → [11:4], d[4] bits [4:0] → [16:12].
            // The car's counter pins just below the 17-bit max (~36.4 h; seen on-car at 0x1FFFC,
            // not 0x1FFFF), and every KCAN wake (e.g. a departure timer) re-sends that pinned value.
            // A reading in the top band that is below the current metric is the clamp, not a real
            // reset -- skip it so OVMS's native (uncapped) counter keeps running. A higher one is
            // still taken (e.g. after an OVMS reboot mid-park); a real reset restarts near 0.
            tmp_u32 = ((uint32_t)(d[2] & 0xf0) >> 4) | ((uint32_t)(d[3]) << 4) |
                      ((uint32_t)(d[4] & 0x1f) << 12);
            if (tmp_u32 < 0x1FF00 ||
                tmp_u32 > (uint32_t)StandardMetrics.ms_v_env_parktime->AsInt()) {
                StandardMetrics.ms_v_env_parktime->SetValue(tmp_u32);
                // ESP_LOGV(TAG, "0x06B7 parktime=%u", tmp_u32);
            }

            // Outside temperature filtered by the cluster (the value the dashboard shows): byte 7, raw x 0.5 - 50 °C.
            // Byte 6 bit 7 marks it invalid (set on the first frame after a wake); raw 0xFD-0xFF = unsupported /
            // invalid / error. Like the OEM telematics unit, use it only while terminal 15 is on; while it is off,
            // v.e.temp comes from the unfiltered sensor value in 0x5E1.
            if (m_kl15_on && !(d[6] & 0x80) && d[7] < 0xFD)
                StandardMetrics.ms_v_env_temp->SetValue(d[7] * 0.5F - 50.0F);
            break;
        }
        case 0x5E1:  // Klima_Sensor_02: outside temperature sensor, unfiltered
        {
            // Byte 0, raw x 0.5 - 50 °C; 0xFD-0xFF = unsupported / invalid / error. Used for v.e.temp while terminal
            // 15 is off, as the OEM telematics unit does (the filtered 0x6B7 value while it is on).
            if (p_frame->FIR.B.DLC < 1) break;
            if (!m_kl15_on && d[0] < 0xFD)
                StandardMetrics.ms_v_env_temp->SetValue(d[0] * 0.5F - 50.0F);
            break;
        }
        case 0x391:  // OBD_01: drivetrain READY status
        {
            // d[7] bit 5 is OBD_Driving_Cycle: it goes high only once the drivetrain is fully
            // up and the car is ready to drive; it stays clear during charging, remote climate
            // and while the ignition is merely on but not yet READY. The frame keeps
            // broadcasting after the ignition goes off and the bit stays latched high for
            // several seconds into the power-down, so it is combined with KL_15 for v.e.on
            // rather than used on its own. if only ignition is turned on again this bit is cleared.
            // (d[5] carries the accelerator pedal position, OBD_Abs_Pedal_Pos - not mapped.)
            m_drivetrain_ready = (d[7] & 0x20) != 0;
            StandardMetrics.ms_v_env_on->SetValue(m_kl15_on && m_drivetrain_ready);
            // ESP_LOGV(TAG, "0x391 READY=%u", m_drivetrain_ready);
            break;
        }
        case 0x3B1:  // DC_Hybrid_01: DC-DC converter (charges the 12V battery and supplies the 12V consumers)
        {
            // Output current: bits 12-21, factor 1 A, offset -511 A. Output voltage: d[4], factor 0.1 V.
            // The first three frames after a wake carry a placeholder voltage (0xFE). The current has one (1022) only in
            // the first of them and then reads 0 A, so the frame counts only if both are real.
            tmp_u16 = (d[1] >> 4) | ((uint16_t)(d[2] & 0x3f) << 4);
            if (d[4] >= 0xFD || tmp_u16 >= 0x3FD) break;
            const float volts = d[4] * 0.1F;
            const float amps = (float)tmp_u16 - 511;
            StdMetrics.ms_v_charge_12v_voltage->SetValue(volts);
            StdMetrics.ms_v_charge_12v_current->SetValue(amps);
            StdMetrics.ms_v_charge_12v_power->SetValue(volts * amps);
            break;
        }
        case 0x3D0:  // TSG_FT_01: driver's door
        case 0x3D1:  // TSG_BT_01: passenger's door
        case 0x3CE:  // TSG_HFS_01: rear door, driver side
        case 0x3CF:  // TSG_HBFS_01: rear door, passenger side
        {
            // d[3]: window position in 0.5 % steps (0 = closed, ~200 = fully open). d[4] bit 7: position
            // valid (clear in the first frames after a wake: keep the last value); bit 2: window at its
            // closed stop (the rear windows read 2 there). d[0] bit 1: door locked, front doors only (the
            // rear frames' bit stays 0 even when locked; the rear locks come from 0x583).
            if (p_frame->FIR.B.DLC < 5) break;
            const uint8_t seat = p_frame->MsgID == 0x3D0 ? 0 : p_frame->MsgID == 0x3D1 ? 1
                               : p_frame->MsgID == 0x3CE ? 2 : 3;
            const uint8_t idx = SideIndex(seat);
            if (seat < 2) {
                m_door_lock[idx]->SetValue((d[0] & 0x02) != 0);
                UpdateLocked();
            }
            if (d[4] & 0x80) {
                const int pct = (d[4] & 0x04) ? 0 : (d[3] + 1) / 2;
                m_window[idx]->SetValue(pct > 100 ? 100 : pct);
            }
            break;
        }
        case 0x3D5:  // Licht_Anf_01: light requests
        {
            // d[1] bit 7: low beam, also when the automatic headlights switch it on. Not set for the daytime lights.
            // d[2] bit 6: side lights, on with the low beam too.
            if (p_frame->FIR.B.DLC < 3) break;
            StdMetrics.ms_v_env_headlights->SetValue((d[1] & 0x80) != 0);
            m_sidelights->SetValue((d[2] & 0x40) != 0);
            break;
        }
        case 0x32A:  // LH_EPS_01: steering
        {
            // d[5] bits 1-2: steering side. 1 = left-hand drive (seen on-car), 2 = right-hand drive (OEM
            // OCU firmware; confirmed on a UK RHD car: the driver's window showed as fr). Other
            // values keep the last known side.
            if (p_frame->FIR.B.DLC < 6) break;
            const uint8_t side = (d[5] >> 1) & 0x3;
            if (side == 1 || side == 2) {
                m_rhd = side == 2;
                m_rhd_metric->SetValue(m_rhd);
            }
            break;
        }
        case 0x3C0:  // clamp status received
        {
            // the following are from d[2]
            // KL_S Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // KL_15 Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // KL_X Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // KL_50 Startanforderung Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // Remotestart Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // KL_Infotainment Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // Remotestart_KL15_Anf Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // Remotestart_Motor_Start Faktor 1 Offset 0, Minimum 0, Maximum 1 [] Initial 0
            // KL_15 (terminal 15 = ignition) means the car is awake and switched on by the
            // user; drivable (v.e.on) additionally requires the drivetrain to report READY.
            m_kl15_on = (d[2] & 0x02) != 0;
            StandardMetrics.ms_v_env_awake->SetValue(m_kl15_on);
            StandardMetrics.ms_v_env_on->SetValue(m_kl15_on && m_drivetrain_ready);
            // ESP_LOGV(TAG, "0x3C0 KL_15=%u KL_S=%u", m_kl15_on, d[2] & 0x01);
            break;
        }
        case 0x17332510: {
            // BatteryControl (BCU, node 0x25) BAP status stream, extended 29-bit frame.
            // The climate controller reassembles it and reads the authoritative HVAC state
            // and command confirmation from the OperationMode echo ("49 58 <flag>").
            m_batctrl.IncomingBapStatus(p_frame);
            break;
        }
        case 0x17330110:  // Climatronic (BAP)
            IncomingClimaStatus(p_frame);
            break;
        case 0x17331210:  // service interval display (BAP)
            IncomingServiceStatus(p_frame);
            break;
        default: {
            // only for debug log ALL Incoming frames As i didn't know what frames are coming in
            // after wakeup had to log all only all unknown ESP_LOGI(TAG, "T26: timestamp: %.24i
            // 3R29 %12x %02x %02x %02x %02x %02x %02x %02x %02x",
            // StandardMetrics.ms_m_monotonic->AsInt(), p_frame->MsgID, d[0], d[1], d[2], d[3],
            // d[4], d[5], d[6], d[7]);
            break;
        }
    }
}

// v.b.range.full. Called for 0x5F5 and for 0x5F7, which follows it 0.1 s later: after a change of the display unit
// the value is right again with that frame.
void OvmsVehicleVWeGolf::UpdateRangeFull() {
    if (m_range_full_raw == 0) return;
    StdMetrics.ms_v_bat_range_full->SetValue((float)m_range_full_raw, m_range_miles ? Miles : Kilometers);
    UpdateRangeIdeal();
}

// v.b.range.ideal: the part of the full range for the current SOC. Also follows the SOC while the car charges with
// KCAN asleep (0x131 then comes from FCAN, the range frames don't).
void OvmsVehicleVWeGolf::UpdateRangeIdeal() {
    if (!StdMetrics.ms_v_bat_range_full->IsDefined() || !StdMetrics.ms_v_bat_soc->IsDefined()) return;
    StdMetrics.ms_v_bat_range_ideal->SetValue(StdMetrics.ms_v_bat_range_full->AsFloat() *
                                              StdMetrics.ms_v_bat_soc->AsFloat() / 100);
}

// Status or heartbeat of a BAP function of device lsg that fits in one frame. Longer messages are not handled.
static bool BapShortStatus(const CAN_frame_t* p_frame, uint8_t lsg, bap::Element& el) {
    const uint8_t len = p_frame->FIR.B.DLC;
    return len <= 8 && bap::isShortFrame(p_frame->data.u8[0]) && bap::decodeElement(p_frame->data.u8, len, el) &&
           el.lsg == lsg && (el.opcode == bap::OP_STATUS || el.opcode == bap::OP_HEARTBEAT);
}

// v.e.cabinfan / v.e.cabinintake / v.e.cabinvent: the state of the climate panel. Sent at once on a change and every
// 24 s as a heartbeat.
void OvmsVehicleVWeGolf::IncomingClimaStatus(const CAN_frame_t* p_frame) {
    enum : uint8_t { LSG = 0x01, FUNC_RECIRCULATION = 0x10, FUNC_BLOWER = 0x1C, FUNC_AIR_DIRECTION = 0x1E };
    bap::Element el;
    if (!BapShortStatus(p_frame, LSG, el) || el.bodyLen < 1) return;
    const uint8_t* b = el.body;
    switch (el.func) {
        case FUNC_BLOWER:  // step 1-7 of the panel, 0 = off
            if (b[0] <= 7) StdMetrics.ms_v_env_cabinfan->SetValue((b[0] * 100 + 3) / 7);
            break;
        case FUNC_RECIRCULATION:  // bit 0: air recirculation
            StdMetrics.ms_v_env_cabinintake->SetValue((b[0] & 0x01) ? "recirc" : "fresh");
            break;
        case FUNC_AIR_DIRECTION:  // one byte each for windscreen, face and feet (0 = off), then flags
        {
            if (el.bodyLen < 4) break;
            static const char* const names[3] = {"screen", "face", "feet"};
            std::string vent;
            for (int i = 0; i < 3; i++) {
                if (b[i] == 0) continue;
                if (!vent.empty()) vent += ",";
                vent += names[i];
            }
            // Byte 3 bit 0: the car controls the direction. It can be set along with a direction; that one counts then.
            if (vent.empty() && (b[3] & 0x01)) vent = "auto";
            StdMetrics.ms_v_env_cabinvent->SetValue(vent);
            break;
        }
    }
}

// v.e.serv.range / v.e.serv.time: the next inspection, as on the service screen of the car (every 11 s).
void OvmsVehicleVWeGolf::IncomingServiceStatus(const CAN_frame_t* p_frame) {
    enum : uint8_t { LSG = 0x12, FUNC_DISTANCE = 0x12, FUNC_TIME = 0x13 };
    bap::Element el;
    if (!BapShortStatus(p_frame, LSG, el) || el.bodyLen < 3) return;
    if (el.func != FUNC_DISTANCE && el.func != FUNC_TIME) return;
    const bool distance = el.func == FUNC_DISTANCE;

    // Status 2 = due in, 3 = overdue by. Undefined (0) and not calculated yet (1) keep the last value.
    const uint8_t status = distance ? el.body[0] >> 4 : el.body[0];
    int value = bap::getLe16(el.body + 1);
    if ((status != 2 && status != 3) || value > 0x7FF) return;
    if (status == 3) value = -value;

    if (distance) {
        // 100 km or 100 miles, as set for the display
        StdMetrics.ms_v_env_service_range->SetValue(value * 100, (el.body[0] & 0x01) ? Miles : Kilometers);
        return;
    }
    // Days. The metric is a point in time: noon of that day, so it stays the same until the car counts down.
    const time_t now = VWeGolfWallTime();
    if (now < VWEGOLF_CLOCK_VALID_EPOCH) return;
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_mday += value;
    tm.tm_hour = 12;
    tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    StdMetrics.ms_v_env_service_time->SetValue(mktime(&tm));
}

// v.e.locked: the locking mode (0x583 d[7]) is locked and every door reports itself locked. On a car
// locked from inside, pulling a door's inside handle unlocks only that door while the mode stays
// locked (seen on the car); the mode alone would then still read "locked".
void OvmsVehicleVWeGolf::UpdateLocked() {
    if (m_lock_mode < 0) return;
    bool locked = m_lock_mode == 1;
    for (OvmsMetricBool* door : m_door_lock)
        locked = locked && door->AsBool();
    StdMetrics.ms_v_env_locked->SetValue(locked);
}

void OvmsVehicleVWeGolf::AlarmSignals(bool flashing, bool set) {
    if ((flashing && set) != (m_alarm_flashing && m_alarm_set)) m_alarm_change_ms = VWeGolfNowMs();
    m_alarm_flashing = flashing;
    m_alarm_set = set;
}

// v.e.alarm, see VWEGOLF_ALARM_ON_MS for the rule. The framework sends the events vehicle.alarm.on / .off and the
// alerts when it changes. The time is measured, not counted in ticks: ticks can come late and then right after each
// other. The car keeps KCAN awake during an alarm (BCM firmware analysis), so a silent KCAN means no alarm.
void OvmsVehicleVWeGolf::AlarmTicker(bool bus_alive) {
    const bool was_on = StandardMetrics.ms_v_env_alarm->AsBool();
    bool on = false;
    if (!bus_alive) {
        AlarmSignals(false, false);  // old values must not count after the next wake
    } else {
        // In this order, as the CAN task can change them: signals, time stamp, current time.
        const bool set = m_alarm_set;
        const bool both = m_alarm_flashing && set;
        const uint32_t since = m_alarm_change_ms;
        const uint32_t ms = VWeGolfNowMs() - since;
        if (both)
            on = was_on || ms >= VWEGOLF_ALARM_ON_MS;
        else
            on = was_on && set && ms < VWEGOLF_ALARM_OFF_MS;
    }
    if (on != was_on) ESP_LOGI(TAG, "Anti-theft alarm %s", on ? "has gone off" : "has stopped");
    StandardMetrics.ms_v_env_alarm->SetValue(on);
}

// ---------------------------------------------------------------------------
// Periodic tickers
// ---------------------------------------------------------------------------

void OvmsVehicleVWeGolf::ConfigChanged(OvmsConfigParam* param) {
    if (param && param->GetName() != "xvg") return;
    ObdConfigChanged();
    VariantUpdate();
}

void OvmsVehicleVWeGolf::VariantUpdate() {
    const std::string config = MyConfig.GetParamValue("xvg", "variant", "auto");
    const std::string stored = MyConfig.GetParamValue("xvg", "variant.detected", "");
    const VWeGolfVariantResult from_vin =
        VWeGolfVariantFromVin(m_vin_parts_received == 0x07 ? m_vin_buf : nullptr);
    std::string stored_source;
    const int stored_variant = VWeGolfVariantStoredParse(stored, stored_source);
    const bool stored_by_capacity = stored_source == VWeGolfVariantSourceName(VWeGolfVariantSource::Capacity);
    const VWeGolfVariantResult r = VWeGolfVariantResolve(config, from_vin, stored_variant, stored_by_capacity);

    // Keep what the VIN says for the time after a module restart: 0x6B4 is sent on KCAN only, which may stay
    // asleep for hours (AC charging). Written only when it changes, and never over a 300 proven by capacity.
    if (from_vin.variant != VWEGOLF_VARIANT_UNKNOWN && !stored_by_capacity) {
        const std::string detected = VWeGolfVariantStoredText(from_vin.variant, from_vin.source);
        if (stored != detected) MyConfig.SetParamValue("xvg", "variant.detected", detected);
    }

    m_variant_metric->SetValue(r.variant);
    m_variant_source_metric->SetValue(VWeGolfVariantSourceName(r.source));
    const bool changed = !m_variant_logged || r.variant != m_variant.variant || r.source != m_variant.source;
    const bool variant_changed = r.variant != m_variant.variant;
    m_variant = r;
    m_variant_logged = true;
    if (!changed) return;
    if (r.variant == VWEGOLF_VARIANT_UNKNOWN)
        ESP_LOGI(TAG, "Battery variant unknown (set it with: config set xvg variant 190|300)");
    else if (r.source == VWeGolfVariantSource::Stored)
        ESP_LOGI(TAG, "Battery variant %d (stored from an earlier %s)", r.variant, stored_source.c_str());
    else
        ESP_LOGI(TAG, "Battery variant %d (%s)", r.variant, VWeGolfVariantSourceName(r.source));
    // The state of health depends on the nominal capacity.
    if (variant_changed) {
        ObdHealthPublish();
        ObdHistPublish();
    }
}

void OvmsVehicleVWeGolf::CarIdentityCheck() {
    if (m_vin_parts_received != 0x07 || strlen(m_vin_buf) != 17) return;
    const std::string id(m_vin_buf + 11, 6);  // VIN characters 12-17: the production serial
    const std::string stored = MyConfig.GetParamValue("xvg", "car.id", "");
    if (stored == id) return;
    if (!stored.empty()) {
        ESP_LOGW(TAG, "Different car (VIN ...%s, values were from ...%s): stored battery values cleared",
                 id.c_str(), stored.c_str());
        MyConfig.DeleteInstance("xvg", "variant.detected");
        MyConfig.DeleteInstance("xvg", "soh.precise");
        MyConfig.DeleteInstance("xvg", "health.last");
        ObdHealthForget();
    }
    // No car stored yet (first VIN, or values from before this check existed): they are taken as this car's.
    MyConfig.SetParamValue("xvg", "car.id", id.c_str());
}

void OvmsVehicleVWeGolf::VariantCapacityEvidence(float capacity_ah) {
    if (capacity_ah <= VWEGOLF_VARIANT_300_MIN_AH) return;
    // An explicit setting still wins, but this one contradicts the measurement (the SOH would read above 100 %).
    if (MyConfig.GetParamValue("xvg", "variant", "auto") == "190")
        ESP_LOGW(TAG, "xvg variant is set to 190, but the battery reports %.1f Ah: only a 300 has more than %.0f Ah. "
                      "Check the setting (config set xvg variant auto)",
                 capacity_ah, VWEGOLF_VARIANT_300_MIN_AH);
    const std::string proof = VWeGolfVariantStoredText(VWEGOLF_VARIANT_300, VWeGolfVariantSource::Capacity);
    if (MyConfig.GetParamValue("xvg", "variant.detected", "") != proof) {
        ESP_LOGI(TAG, "Battery capacity %.1f Ah: only a 300 has more than %.0f Ah", capacity_ah,
                 VWEGOLF_VARIANT_300_MIN_AH);
        MyConfig.SetParamValue("xvg", "variant.detected", proof);
    }
    VariantUpdate();
}

// The modem GPS (`modem enable.gps`) writes the same metrics without looking at other sources; v.p.gpsmode tells who
// wrote last: "" = the modem GPS has been stopped, "NN" = it has no fix (most of the time it writes nothing then).
// True until the last fix of the modem is too old, also if it reports "no fix" since.
bool OvmsVehicleVWeGolf::GpsModemTicker() {
    const std::string mode = StandardMetrics.ms_v_pos_gpsmode->AsString();
    if (mode.empty())
        m_gps_modem_secs = VWEGOLF_GPS_MODEM_SECS + 1;
    else if (mode != VWEGOLF_GPS_MODE && mode != "NN")
        m_gps_modem_secs = StandardMetrics.ms_v_pos_gpsmode->Age();
    else if (m_gps_modem_secs <= VWEGOLF_GPS_MODEM_SECS)
        m_gps_modem_secs++;
    return m_gps_modem_secs <= VWEGOLF_GPS_MODEM_SECS;
}

void OvmsVehicleVWeGolf::GpsLost(int satellites) {
    if (StandardMetrics.ms_v_pos_gpsmode->AsString() != VWEGOLF_GPS_MODE) return;
    StandardMetrics.ms_v_pos_satcount->SetValue(satellites);
    StandardMetrics.ms_v_pos_gpssq->SetValue(0);
    StandardMetrics.ms_v_pos_gpslock->SetValue(false);
}

void OvmsVehicleVWeGolf::GpsTicker() {
    const bool modem_has_fix = GpsModemTicker();
    VWeGolfGpsData gps;
    uint32_t now;
    bool stopped;
    {
        OvmsMutexLock lock(&m_gps_mutex);
        now = VWeGolfNowMs();
        gps = m_gps_rx;
        stopped = now - gps.received_ms > VWEGOLF_GPS_MAX_AGE_MS;
        if (stopped) m_gps_rx.received = false;
    }
    if (!gps.received) return;
    // Frames stopped (the infotainment is off or the car is asleep): once, so that the metrics can go stale.
    if (stopped) {
        GpsLost();
        m_gps_clock.Reset();
        return;
    }
    const VWeGolfGpsClock::State clock = m_gps_clock.Update(gps.utc, now);

    if (modem_has_fix) return;

    // Repeats of an old position must not replace a newer one. If a car sends no valid time at all, the position is
    // still published, but without a lock.
    const VWeGolfGpsPosition& pos = gps.position;
    if (pos.HasFix() && clock != VWeGolfGpsClock::State::Stalled) {
        StandardMetrics.ms_v_pos_latitude->SetValue(pos.latitude);
        StandardMetrics.ms_v_pos_longitude->SetValue(pos.longitude);
    }
    StandardMetrics.ms_v_pos_gpsmode->SetValue(VWEGOLF_GPS_MODE);
    if (!pos.HasFix() || clock != VWeGolfGpsClock::State::Running) {
        GpsLost(pos.satellites);
        return;
    }

    // Order: ovms_location takes over the position when v.p.gpstime changes, and trusts it while v.p.gpssq is good. So
    // the position (above) comes first, then the time, the quality and the lock. A falling quality comes before the
    // time, otherwise the first bad position would still be trusted.
    const VWeGolfGpsPrecision& prec = gps.precision;
    StandardMetrics.ms_v_pos_satcount->SetValue(pos.satellites);
    if (pos.fix == VWEGOLF_GPS_FIX_3D) StandardMetrics.ms_v_pos_altitude->SetValue(gps.altitude);
    if (prec.valid && StandardMetrics.ms_v_pos_speed->AsFloat() >= VWEGOLF_GPS_HEADING_MIN_KPH)
        StandardMetrics.ms_v_pos_direction->SetValue(prec.heading);
    if (prec.hdop > 0) StandardMetrics.ms_v_pos_gpshdop->SetValue(prec.hdop);
    const int quality = VWeGolfGpsQuality(pos.satellites, prec.hdop);
    const bool falling = quality < StandardMetrics.ms_v_pos_gpssq->AsInt();
    if (falling) StandardMetrics.ms_v_pos_gpssq->SetValue(quality);
    StandardMetrics.ms_v_pos_gpstime->SetValue(gps.utc);
    if (!falling) StandardMetrics.ms_v_pos_gpssq->SetValue(quality);
    StandardMetrics.ms_v_pos_gpslock->SetValue(true);
}

void OvmsVehicleVWeGolf::Ticker1(uint32_t ticker) {
    OvmsVehicle::Ticker1(ticker);

    // VIN completed on the RX task since the last tick (see the 0x6B4 decode).
    if (Atomic_Get(m_variant_vin_ready)) {
        __atomic_store_n(&m_variant_vin_ready, false, __ATOMIC_SEQ_CST);
        CarIdentityCheck();
        VariantUpdate();
    }

    // Count consecutive seconds of KCAN silence. IncomingFrameCan3 resets this to 0
    // whenever a frame arrives, so it measures how long since the last activity.
    if (m_bus_idle_ticks < 254) m_bus_idle_ticks++;
    if (m_fcan_idle_ticks < 254) m_fcan_idle_ticks++;
    if (m_oem_ocu_idle_ticks < 254) m_oem_ocu_idle_ticks++;

    bool bus_alive = m_bus_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS;
    bool just_went_idle = (m_bus_idle_ticks == VWEGOLF_BUS_TIMEOUT_SECS);
    ESP_LOGV(TAG, "Ticker1: bus_idle=%u alive=%d wake=%d", m_bus_idle_ticks, bus_alive,
             m_wake_session);

    // When the bus goes silent the car is asleep: clear the awake / drivable state as a
    // backstop in case the terminal frames stopped before signalling the off transition.
    if (!bus_alive) {
        m_kl15_on = false;
        m_drivetrain_ready = false;
        StandardMetrics.ms_v_env_awake->SetValue(false);
        StandardMetrics.ms_v_env_on->SetValue(false);
        // Regen level (xvg.v.recup) is a driving concept — clear it to N/A once the
        // car is off/asleep so it doesn't linger on the last D/B value (the gear
        // frame 0x187 stops broadcasting when the car sleeps).
        m_recup_level->SetValue(-1);
        m_hv_active = false;  // 0x187 stopped: HV system / DC-DC is down
        // Locked from inside, then locked with the fob: not known if this wakes KCAN, so "not armed" ends here.
        if (m_alarm_armed == 0 && m_lock_mode == 1) m_alarm_armed = -1;
    }

    AlarmTicker(bus_alive);  // v.e.alarm

    // 12V charging status (v.e.charging12v). The e-Golf has no alternator: the 12V battery is charged
    // only by the DC-DC converter, which runs while the HV system is up. Sources, OR'ed:
    //   - 0x187 HV-system-active bit (driving / READY, and whenever the motor ECU broadcasts it)
    //   - HV charging in progress (CCS DC keeps KCAN silent, so 0x187 can be absent while charging)
    //   - remote climate running (needs the HV system; the blower runs off the 12V side)
    // Needed by OVMS Power Management, which otherwise sees "never charging" and powers the modem off.
    StandardMetrics.ms_v_env_charging12v->SetValue(
        m_hv_active || StandardMetrics.ms_v_charge_inprogress->AsBool() ||
        StandardMetrics.ms_v_env_hvac->AsBool());

    // DC-DC converter output (0x3B1, KCAN only): the last values stay while KCAN sleeps during a charge, because the
    // converter keeps running. Without a charge it is off, so the last current must not stay.
    if (!bus_alive && !StandardMetrics.ms_v_env_charging12v->AsBool() &&
        StandardMetrics.ms_v_charge_12v_current->AsFloat() != 0) {
        StandardMetrics.ms_v_charge_12v_current->SetValue(0);
        StandardMetrics.ms_v_charge_12v_power->SetValue(0);
    }

    GpsTicker();
    UpdateCarState();
    ObdTicker1();  // can1 on / off for the OBD diagnostics, from the new car state

    // `wakeup` session: once a second, the NM wake request (unless a battery-control command holds its
    // own) and the 0x5A7 frame (not while the car's own OCU is present). Ends after
    // VWEGOLF_WAKE_HOLD_SECS with a release frame, or when the bus has gone idle. Do NOT clear metrics
    // here — decoders own them; stale-expire handles freshness. (Clearing charge_inprogress would
    // falsely show "not charging" during CCS DC, which keeps KCAN silent while actively charging.)
    // A read session (`xvg obd read wake`) keeps the session going past VWEGOLF_WAKE_HOLD_SECS until its reads are
    // done, never longer than VWEGOLF_READ_MAX_SECS.
    if (m_wake_session) {
        if (m_wake_secs < 255) m_wake_secs++;
        if (just_went_idle) {
            EndWakeSession("KCAN idle", false);
        } else if ((m_wake_secs >= VWEGOLF_WAKE_HOLD_SECS && !m_read_hold) || m_wake_secs >= VWEGOLF_READ_MAX_SECS) {
            EndWakeSession("hold time over", bus_alive);
        } else if (bus_alive) {
            if (!m_batctrl.WakeActive()) SendWakeNm(false);
            if (m_oem_ocu_idle_ticks >= VWEGOLF_BUS_TIMEOUT_SECS) {
                SendOcuHeartbeat();
            } else if (!m_wake_ocu_noted) {
                m_wake_ocu_noted = true;
                ESP_LOGI(TAG, "Wake session: the car's OCU is active, no 0x5A7 from OVMS");
            }
        }
    }

    // Drive the climate controller's wake + retry-until-confirmed state machine. It is
    // self-contained (spare-node NM wake on KCAN, independent of the OCU heartbeat above)
    // and owns ms_v_env_hvac, including clearing it when the bus sleeps.
    m_batctrl.Ticker1(bus_alive);
}

const char* VWeGolfCarStateName(uint8_t state) {
    switch (state) {
        case VWEGOLF_AWAKE: return "awake";
        case VWEGOLF_CHARGING: return "charging";
        case VWEGOLF_ON: return "on";
        default: return "off";
    }
}

// Car-state model, from passive evidence only. It sends nothing: the state only tells later code when
// diagnostic requests may be sent (CHARGING; the other states only for `xvg obd read`).
//   CHARGING  charging flag (0x594, from KCAN or, while KCAN sleeps, FCAN) and a bus still active: the
//             flag alone stays set after a silent stop by design (CCS keeps KCAN silent while charging)
//   ON        ignition on (KL15 from 0x3C0; READY not required)
//   AWAKE     any frame on KCAN or FCAN within VWEGOLF_BUS_TIMEOUT_SECS
//   OFF       both buses silent (the car is asleep)
// CHARGING and ON are entered only after their evidence has held for VWEGOLF_STATE_ENTRY_SECS (start-up
// frames, flapping). Leaving them is immediate, so polling stops as soon as charging ends or the
// ignition goes off, well before the car sleeps. Switching between the two goes through AWAKE.
void OvmsVehicleVWeGolf::UpdateCarState() {
    const bool kcan = m_bus_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS;
    const bool fcan = m_fcan_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS;

    uint8_t want;
    const char* reason;
    if (StandardMetrics.ms_v_charge_inprogress->AsBool() && (kcan || fcan)) {
        want = VWEGOLF_CHARGING;
        reason = kcan ? "charging, KCAN" : "charging, FCAN (KCAN asleep)";
    } else if (m_kl15_on && kcan) {
        want = VWEGOLF_ON;
        reason = "ignition on";
    } else if (kcan || fcan) {
        want = VWEGOLF_AWAKE;
        reason = kcan ? "KCAN active" : "FCAN active (KCAN asleep)";
    } else {
        want = VWEGOLF_OFF;
        reason = "KCAN and FCAN silent";
    }

    uint8_t next = want;
    if ((want == VWEGOLF_CHARGING || want == VWEGOLF_ON) && want != m_car_state) {
        if (want != m_car_state_pending) {
            m_car_state_pending = want;
            m_car_state_pending_secs = 0;
        }
        if (++m_car_state_pending_secs < VWEGOLF_STATE_ENTRY_SECS)
            next = VWEGOLF_AWAKE;  // not yet; leaves the other polling state at once
    }
    const bool pending = next != want;
    if (!pending) {
        m_car_state_pending = VWEGOLF_OFF;
        m_car_state_pending_secs = 0;
    }

    const bool changed = next != m_car_state;
    if (changed) {
        ESP_LOGI(TAG, "Car state: %s -> %s (%s%s)", VWeGolfCarStateName(m_car_state), VWeGolfCarStateName(next),
                 reason, pending ? ", pending" : "");
        m_car_state = next;
        m_state_metric->SetValue(VWeGolfCarStateName(next));
        PollSetState(next);  // queued for the poller task; ObdSyncPollState resends it if it got lost
    }
    if (reason != m_state_reason || pending != m_state_reason_pending) {
        m_state_reason = reason;
        m_state_reason_pending = pending;
        std::string text(reason);
        if (pending) text += ", pending";
        if (text != m_state_reason_metric->AsString()) {
            if (!changed) ESP_LOGI(TAG, "Car state: %s (%s)", VWeGolfCarStateName(next), text.c_str());
            m_state_reason_metric->SetValue(text);
        }
    }
    // Every second, not only on a change: the standard metric goes stale after 120 s otherwise.
    StandardMetrics.ms_v_env_aux12v->SetValue(m_car_state != VWEGOLF_OFF);
}

// ---------------------------------------------------------------------------
// Vehicle commands
// ---------------------------------------------------------------------------

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandHorn() {
    m_horn_requested = true;
    return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandIndicators() {
    m_indicators_requested = true;
    return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandPanic() {
    m_panic_requested = true;
    return Success;
}

static uint32_t WakeNowMs() {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

bool OvmsVehicleVWeGolf::WakeKcanBus() {
    // Reset the KCAN controller to clear any stuck frame from its TX buffers. A stale frame left
    // from the prior session occupies the slot; on a sleeping bus it can never drain (no ACK), so
    // the wake frame queues behind it and never produces dominant bits. Stop/Start preserves mode
    // and speed.
    if (m_can3->Reset() != ESP_OK) {
        ESP_LOGE(TAG, "Wakeup: could not restart the KCAN controller");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // NM wake request as the spare node, reason "status" (egolf/nm.h): 7D 00 41 87 44 00 00 00.
    // The first frame on a sleeping bus is never acknowledged (the driver drops it once error-passive),
    // but its retries wake the transceivers, so the same frame 50 ms later gets through.
    ESP_LOGI(TAG, "Wakeup: NM wake as node 0x%02X", VWEGOLF_NM_WAKE_NODE);
    m_wake_nm.Start(vwegolf_nm::REASON_STATUS, WakeNowMs());
    SendWakeNm(false);
    vTaskDelay(pdMS_TO_TICKS(50));
    SendWakeNm(false);

    m_wake_secs = 0;
    m_wake_ocu_noted = false;
    m_wake_session = true;
    return true;
}

void OvmsVehicleVWeGolf::StartWakeHold() {
    // The car is awake already (KCAN active): no controller reset and no wake burst. Starts a wake session as
    // `wakeup` does, without its wake burst: Ticker1 then sends the NM request (spare node, reason "status") and,
    // while the car's own OCU is silent, the usual 0x5A7 frame once a second, until the session is released.
    // A session already running (e.g. a `wakeup`) is joined: its time starts again from here.
    if (m_wake_session) {
        m_wake_secs = 0;
        return;
    }
    ESP_LOGI(TAG, "Wake hold: NM request as node 0x%02X", VWEGOLF_NM_WAKE_NODE);
    m_wake_nm.Start(vwegolf_nm::REASON_STATUS, WakeNowMs());
    SendWakeNm(false);
    m_wake_secs = 0;
    m_wake_ocu_noted = false;
    m_wake_session = true;
}

void OvmsVehicleVWeGolf::SendWakeNm(bool release) {
    uint8_t data[8];
    if (release)
        m_wake_nm.Release(WakeNowMs(), data);
    else
        m_wake_nm.Frame(WakeNowMs(), data);
    m_can3->WriteExtended(m_wake_nm.Id(), 8, data, pdMS_TO_TICKS(50));
}

void OvmsVehicleVWeGolf::EndWakeSession(const char* why, bool release) {
    if (!m_wake_session) return;
    m_wake_session = false;
    // Whatever ended it: a read no longer holds anything (and must not end a later session as its own).
    m_read_hold = false;
    // Withdraw the wake request, as the OCU does, unless a battery-control command still holds it.
    if (release && !m_batctrl.WakeActive()) SendWakeNm(true);
    ESP_LOGI(TAG, "Wake session ended: %s", why);
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandWakeup() {
    if (m_bus_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS) {
        ESP_LOGI(TAG, "Wakeup: KCAN already active");
        return Success;
    }
    const uint32_t bcu_before = m_kcan_bcu_rx;
    if (!WakeKcanBus()) return Fail;

    // Report success only once the battery-control unit is heard on KCAN: other nodes also wake
    // briefly from a wake frame that never got through.
    for (int waited = 0;; waited += 100) {
        if (m_kcan_bcu_rx != bcu_before) {
            ESP_LOGI(TAG, "Wakeup: BCU answered within %d ms", waited + 100);
            return Success;
        }
        if (waited >= VWEGOLF_WAKE_ANSWER_MS) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGW(TAG, "Wakeup failed: no answer from the BCU within %d ms", VWEGOLF_WAKE_ANSWER_MS);
    EndWakeSession("no answer", false);
    return Fail;
}

void OvmsVehicleVWeGolf::SendOcuHeartbeat() {
    // The OCU's 0x5A7 (Licht_Anf_01), sent once a second from Ticker1 during a `wakeup` session, like
    // the OCU's own 1 s cycle. All zero unless a horn / hazard lights / panic request is pending.
    // Hard gate: the car's OCU sends 0x5A7 too. Two senders with different data on one id cause bus
    // errors, so stand down until the OEM OCU has been silent for >= VWEGOLF_BUS_TIMEOUT_SECS.
    if (m_oem_ocu_idle_ticks < VWEGOLF_BUS_TIMEOUT_SECS) {
        return;
    }

    uint8_t tmp_u8 = 0;

    uint8_t data[8] = {0};

    // Horn
    if (m_horn_requested) {
        tmp_u8 = 1;
        data[6] = (((uint8_t)tmp_u8) >> 0) & 0x1;
        m_horn_requested = false;
        ESP_LOGI(TAG, "Horn");
    }

    // Hazard lights
    if (m_indicators_requested) {
        tmp_u8 = 1;
        data[6] = (((uint8_t)tmp_u8) << 3) & 0x8;
        m_indicators_requested = false;
        ESP_LOGI(TAG, "Hazard lights");
    }

    // Panic alarm
    if (m_panic_requested) {
        tmp_u8 = 1;
        data[6] = (((uint8_t)tmp_u8) << 4) & 0x10;
        m_panic_requested = false;
        ESP_LOGI(TAG, "PanicAlarm!");
    }

    m_can3->WriteStandard(0x5A7, 8, data);
    ESP_LOGV(TAG, "Heartbeat 0x5A7: %02x %02x %02x %02x %02x %02x %02x %02x", data[0], data[1],
             data[2], data[3], data[4], data[5], data[6], data[7]);
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandClimateControl(bool enable) {
    // Delegated to the self-contained BatteryControl controller (vehicle_vwegolf_bat_ctrl.cpp):
    // spare-node NM wake + BAP command over KCAN, independent of the OCU 0x5A7 heartbeat.
    if (!enable) {
        // Stop the scheduled climate restart, as OvmsVehicle::CommandClimateControl does (this override
        // replaces it): otherwise the restart switches climate back on within 10 s. Also when the OFF
        // itself is refused as busy, so the restart doesn't keep switching it on.
        m_climate_restart = false;
        m_climate_restart_ticker = 0;
    } else if (VWeGolfBatteryControl::IgnitionOn()) {
        // Refused, but only until the ignition is off: the schedule keeps trying, every 10 s. Its repeats
        // (from the events task, unlike a user's command) don't alert again. Not in READY: the framework
        // cancels the schedule then.
        m_climate_retry = !StandardMetrics.ms_v_env_on->AsBool();
        if (m_climate_restart && MyEvents.IsEventsTask()) {
            ESP_LOGI(TAG, "Climate not started: the ignition is on (scheduled, trying again)");
            return Fail;
        }
    }
    return m_batctrl.Climate(enable) ? Success : Fail;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandSetChargeCurrent(uint16_t limit) {
    // Persistent charge-current-limit edit: RMW profile 0's maxCurrent (clamped to 2-32 A). This is a
    // settings change the car honors on its next charge — it does NOT start a charge. Shares the
    // BatteryControl command path with climate (one command in flight at a time).
    return m_batctrl.SetChargeCurrent(limit) ? Success : Fail;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandStartCharge() {
    // Arm profile 0 for charge + immediate OperationMode trigger. Validated on-car (2020 e-Golf).
    // The immediate charge trigger has no factory reference — the factory MIB only edits departure
    // timers — so this drives Function 0x18 directly.
    return m_batctrl.Charge(true) ? Success : Fail;
}

OvmsVehicle::vehicle_command_t OvmsVehicleVWeGolf::CommandStopCharge() {
    // Op-specific stop (see VWeGolfBatteryControl::Charge): OFF arms the pure-charge op first, so it
    // is refused while climate is on (that arm would kill climate — stop climate first).
    return m_batctrl.Charge(false) ? Success : Fail;
}

bool OvmsVehicleVWeGolf::PollBatCtrlResult(OvmsWriter* writer) {
    // Block the command task (bounded) while the BatteryControl controller wakes the BCU and completes.
    // Poll a fixed number of iterations (independent of tick advancement, so it always terminates); the
    // controller declares failure at its wake-window cap, so wait a little past it.
    const int poll_ms = 250;
    const int max_iters = ((VWEGOLF_BATCTRL_WAKE_SECS + 2) * 1000) / poll_ms;
    VWeGolfBatteryControl::ListState st = VWeGolfBatteryControl::LIST_PENDING;
    for (int i = 0; i < max_iters; i++) {
        st = m_batctrl.ListStatus();
        if (st == VWeGolfBatteryControl::LIST_READY || st == VWeGolfBatteryControl::LIST_FAILED)
            break;
        vTaskDelay(pdMS_TO_TICKS(poll_ms));
    }
    if (st == VWeGolfBatteryControl::LIST_READY) return true;
    // Still pending: the tick that ends the command did not run while we waited (a command run over MQTT can
    // block it, see VWeGolfBatteryControl::Begin). It ends the command later; say what is known now.
    const bool timed_out = st != VWeGolfBatteryControl::LIST_FAILED;
    char rejected[96], timer[192];
    const bool has_rejected = !timed_out && m_batctrl.RejectionText(rejected, sizeof(rejected));
    const bool has_timer    = m_batctrl.TimerSetFailureText(timer, sizeof(timer));
    if (timed_out) writer->puts("Timed out waiting for the vehicle.");
    if (has_rejected) writer->printf("The command was %s.\n", rejected);
    if (has_timer) {
        writer->puts(timer);
        writer->puts("See 'xvg charge timer list'.");
    }
    if (!timed_out && !has_rejected && !has_timer) writer->puts("The vehicle did not respond (no data / not confirmed).");
    return false;
}

void OvmsVehicleVWeGolf::CommandListProfiles(OvmsWriter* writer) {
    // Kick a read-only profile fetch and block (bounded) for the result. The controller wakes the
    // BCU, handshakes, GETs the profile array, and publishes it — NO profile is written.
    if (!m_batctrl.ListProfiles()) {
        writer->puts("Charge-profile read unavailable — another command is in progress. Try again.");
        return;
    }
    writer->puts("Reading charge profiles from the vehicle (waking it if asleep)...");
    if (!PollBatCtrlResult(writer)) return;

    // Profiles are a variable-length array — read up to kMaxProfiles (the reassembler's practical cap).
    bap::egolf::Profile profs[VWeGolfBatteryControl::kMaxProfiles];
    uint8_t n = m_batctrl.GetProfiles(profs, VWeGolfBatteryControl::kMaxProfiles);
    writer->printf("Charge profiles (%u):\n", (unsigned)n);
    // Flags column is wide enough for "chg cli bat fw rw".
    writer->printf("  #  %-16s  Op    %-17s  MaxA  MinSoC  TgtSoC  Temp\n", "Name", "Flags");
    for (uint8_t i = 0; i < n; i++) {
        const bap::egolf::Profile& p = profs[i];
        // Operation flags — the WIRE-confirmed bits: charge / climate / climatise-on-battery, plus the
        // operation2 front (fw) and rear (rw) window heater bits, so a window-heating arm can be checked.
        char flags[24];
        int fl = snprintf(flags, sizeof(flags), "%s%s%s%s%s",
                          (p.operation & bap::egolf::PO_CHARGING)      ? "chg " : "",
                          (p.operation & bap::egolf::PO_CLIMATE)       ? "cli " : "",
                          (p.operation & bap::egolf::PO_ALLOW_BATTERY) ? "bat " : "",
                          (p.operation2 & bap::egolf::PO2_WINDOW_HEATER_FRONT) ? "fw " : "",
                          (p.operation2 & bap::egolf::PO2_WINDOW_HEATER_REAR)  ? "rw " : "");
        if (fl > 0) flags[fl - 1] = '\0';  // drop the trailing space
        if (flags[0] == '\0') { flags[0] = '-'; flags[1] = '\0'; }

        // A 0 byte = "not set for this profile". minChargeLevel (MinSoC) is meaningful on the global
        // profile 0; targetChargeLevel (TgtSoC) on the charge locations 1-3 — the raw bytes reproduce
        // that split, so both columns are shown and the inapplicable one reads '-'.
        char maxc[8], minc[8], tgtc[8], temp[10];
        if (p.maxCurrent)        snprintf(maxc, sizeof(maxc), "%uA",  p.maxCurrent);        else snprintf(maxc, sizeof(maxc), "-");
        if (p.minChargeLevel)    snprintf(minc, sizeof(minc), "%u%%", p.minChargeLevel);    else snprintf(minc, sizeof(minc), "-");
        if (p.targetChargeLevel) snprintf(tgtc, sizeof(tgtc), "%u%%", p.targetChargeLevel); else snprintf(tgtc, sizeof(tgtc), "-");
        // Temperature is valid only in the car's setpoint range (raw 0x37..0xC8 = 15.5..30.0 C).
        if (p.temperatureRaw >= 0x37 && p.temperatureRaw <= 0xC8)
            snprintf(temp, sizeof(temp), "%.1fC", bap::egolf::rawToTemp(p.temperatureRaw));
        else snprintf(temp, sizeof(temp), "-");

        writer->printf("  %u  %-16s  0x%02x  %-17s  %-4s  %-6s  %-6s  %s\n",
                       (unsigned)p.position, p.name[0] ? p.name : "(unnamed)", p.operation, flags,
                       maxc, minc, tgtc, temp);
    }
}

// ---------------------------------------------------------------------------
// Departure-timer CLI (xvg charge timer ...)
// ---------------------------------------------------------------------------

// Case-insensitive whole-string compare (small, avoids depending on strcasecmp availability).
static bool vwe_ciequal(const char* a, const char* b) {
    for (;; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
        if (ca == '\0') return true;
    }
}

// Weekday token up to the next comma or the end: an English day name or its start, any case, >=3
// letters ("mon", "Tues", "sunday") -> its egolf::Weekday bit, or 0.
static uint8_t vwe_day_bit(const char* t) {
    static const struct { const char* n; uint8_t b; } days[] = {
        {"monday", bap::egolf::WD_MON},   {"tuesday", bap::egolf::WD_TUE}, {"wednesday", bap::egolf::WD_WED},
        {"thursday", bap::egolf::WD_THU}, {"friday", bap::egolf::WD_FRI},  {"saturday", bap::egolf::WD_SAT},
        {"sunday", bap::egolf::WD_SUN},
    };
    for (auto& d : days) {
        int i = 0;
        for (; t[i] && t[i] != ','; i++) {
            char c = t[i]; if (c >= 'A' && c <= 'Z') c += 32;
            if (c != d.n[i]) { i = 0; break; }  // also at the end of the name (its '\0')
        }
        if (i >= 3) return d.b;
    }
    return 0;
}

// Parse a recurring-days spec into a weekday mask (bit0 one-shot stays clear). Accepts keywords
// (daily / mon-fri / weekends) or a comma list (mon,tue,fri). Returns false if any part is not a day.
static bool vwe_parse_weekdays(const char* s, uint8_t& mask) {
    mask = 0;
    static const struct { const char* kw; uint8_t m; } kws[] = {
        {"daily", 0xFE}, {"all", 0xFE}, {"everyday", 0xFE},
        {"weekdays", 0x3E}, {"mon-fri", 0x3E}, {"mo-fr", 0x3E},
        {"weekends", 0xC0}, {"weekend", 0xC0},
    };
    for (auto& k : kws) if (vwe_ciequal(s, k.kw)) { mask = k.m; return true; }
    for (const char* tok = s; tok;) {
        const uint8_t bit = vwe_day_bit(tok);
        if (bit == 0) return false;
        mask |= bit;
        tok = strchr(tok, ',');
        if (tok) tok++;
    }
    return true;
}

// Weekday mask -> human string (into out). One-shot shows "once"; recurring shows daily / Mon-Fri /
// Sat,Sun / an explicit day list.
static void vwe_weekdays_str(uint8_t mask, char* out, size_t cap) {
    if (mask & bap::egolf::WD_ONESHOT) { snprintf(out, cap, "once"); return; }
    uint8_t days = mask & 0xFE;
    if (days == 0xFE) { snprintf(out, cap, "daily");   return; }
    if (days == 0x3E) { snprintf(out, cap, "Mon-Fri"); return; }
    if (days == 0xC0) { snprintf(out, cap, "Sat,Sun"); return; }
    static const char* names[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    size_t len = 0; out[0] = '\0';
    for (int i = 0; i < 7 && len + 5 < cap; i++)
        if (days & (1u << (i + 1))) len += snprintf(out + len, cap - len, "%s%s", len ? "," : "", names[i]);
    if (len == 0) snprintf(out, cap, "(none)");
}

// Parse "HH:MM" (24h). Returns false if malformed or out of range.
static bool vwe_parse_hhmm(const char* s, uint8_t& h, uint8_t& m) {
    int hh = -1, mm = -1;
    if (sscanf(s, "%d:%d", &hh, &mm) != 2) return false;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    h = (uint8_t)hh; m = (uint8_t)mm; return true;
}

// Parse a Celsius temperature ("21" or "21.5") into deci-degrees (tenths). Returns false if malformed
// or outside the car's setpoint range 15.5-30.0 C. Runs on the command task (FP is fine there).
static bool vwe_parse_temp_deci(const char* s, int& deci) {
    float c = 0;
    if (sscanf(s, "%f", &c) != 1) return false;
    int d = (int)(c * 10.0f + 0.5f);         // round to the nearest 0.1 C
    if (d < 155 || d > 300) return false;    // 15.5..30.0 C (the BCU setpoint range)
    deci = d;
    return true;
}

// Parse a charge-location flags value ("charge" | "climate" | "both", or a list like "charge,climate")
// into PO_CHARGING / PO_CLIMATE bits. Returns false if nothing recognized.
static bool vwe_parse_op_flags(const char* s, uint8_t& op) {
    op = 0;
    if (vwe_ciequal(s, "both")) { op = bap::egolf::PO_CHARGING | bap::egolf::PO_CLIMATE; return true; }
    char buf[48];
    size_t j = 0;
    for (size_t i = 0; s[i] && j + 1 < sizeof(buf); i++) buf[j++] = s[i];
    buf[j] = '\0';
    for (char* tok = buf; tok && *tok;) {
        char* comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        if (vwe_ciequal(tok, "charge") || vwe_ciequal(tok, "chg")) op |= bap::egolf::PO_CHARGING;
        else if (vwe_ciequal(tok, "climate") || vwe_ciequal(tok, "cli")) op |= bap::egolf::PO_CLIMATE;
        else return false;  // an unrecognized token invalidates the whole value
        tok = comma ? comma + 1 : nullptr;
    }
    return op != 0;
}

void OvmsVehicleVWeGolf::CommandSetProfile(OvmsWriter* writer, int argc, const char* const* argv) {
    // xvg charge profile set <profile 0-3> <field value>...   (read-modify-write, no charge/climate trigger)
    // The valid fields differ per profile (see the per-profile guards below): profile 0 "Optionen" =
    // current / minsoc / temp; charge locations 1-3 = flags / current / soc.
    if (argc < 3 || (argc - 1) % 2 != 0) {
        writer->puts("Usage: xvg charge profile set <profile 0-3> <field value>...");
        writer->puts("  profile 0 (Optionen):     current <A> | minsoc <%> | temp <C>");
        writer->puts("  profiles 1-3 (locations): flags <charge|climate|both> | current <A> | soc <%>");
        writer->puts("  e.g. 'set 1 soc 80 current 13'   'set 0 minsoc 20 temp 21.0'   'set 2 flags both'");
        writer->puts("  (window heating: 'xvg windowheat on|off')");
        return;
    }
    int pos = atoi(argv[0]);
    if (pos < 0 || pos > 3) { writer->puts("Profile must be 0-3 (see 'xvg charge profile list')."); return; }
    const bool isGlobal = (pos == 0);

    VWeGolfBatteryControl::ProfileEdit edit;
    using PE = VWeGolfBatteryControl::ProfileEdit;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char* f = argv[i];
        const char* v = argv[i + 1];
        if (vwe_ciequal(f, "current") || vwe_ciequal(f, "cur") || vwe_ciequal(f, "amps")) {
            int a = atoi(v);
            if (a <= 0) { writer->puts("current: expected a positive amp value."); return; }
            uint8_t clamped = bap::egolf::clampMaxCurrent((uint16_t)a);  // 2-32 A, hard cap 0x20
            edit.maxCurrent = clamped;
            edit.fields |= PE::F_CURRENT;
            if ((int)clamped != a)
                writer->printf("Note: current %dA clamped to %uA (range: 2-32).\n", a, clamped);
        } else if (vwe_ciequal(f, "minsoc") || vwe_ciequal(f, "min")) {
            if (!isGlobal) { writer->puts("minsoc applies only to profile 0 (Optionen)."); return; }
            int s = atoi(v);
            if (s < 0 || s > 100) { writer->puts("minsoc: 0-100 (%)."); return; }
            edit.minChargeLevel = (uint8_t)s;
            edit.fields |= PE::F_MINSOC;
        } else if (vwe_ciequal(f, "soc") || vwe_ciequal(f, "target") || vwe_ciequal(f, "tgtsoc")) {
            if (isGlobal) {
                writer->puts("soc (target) applies only to charge locations 1-3; profile 0 uses minsoc.");
                return;
            }
            int s = atoi(v);
            if (s < 0 || s > 100) { writer->puts("soc: 0-100 (%)."); return; }
            edit.targetChargeLevel = (uint8_t)s;
            edit.fields |= PE::F_TGTSOC;
        } else if (vwe_ciequal(f, "temp") || vwe_ciequal(f, "temperature")) {
            if (!isGlobal) { writer->puts("temp applies only to profile 0 (Optionen)."); return; }
            int deci;
            if (!vwe_parse_temp_deci(v, deci)) { writer->puts("temp: 15.5-30.0 (Celsius, 0.5 steps)."); return; }
            edit.temperatureRaw = bap::egolf::tempToRawDeci(deci);
            edit.fields |= PE::F_TEMP;
        } else if (vwe_ciequal(f, "flags") || vwe_ciequal(f, "op") || vwe_ciequal(f, "mode")) {
            if (isGlobal) {
                writer->puts("flags apply only to charge locations 1-3 "
                             "(profile 0's operation is managed by climate/charge control).");
                return;
            }
            uint8_t op;
            if (!vwe_parse_op_flags(v, op)) {
                writer->puts("flags: charge | climate | both (or a list like charge,climate).");
                return;
            }
            edit.operation = op;
            edit.fields |= PE::F_OP;
        } else if (vwe_ciequal(f, "frontwindow") || vwe_ciequal(f, "fw")) {
            writer->puts("frontwindow is no longer a profile setting: every climate start clears it, as the");
            writer->puts("car's own remote control does. Use 'xvg windowheat on|off' instead.");
            return;
        } else {
            writer->printf("Unknown field '%s'.\n", f);
            writer->puts(isGlobal ? "Profile 0 fields: current, minsoc, temp."
                                  : "Location fields: flags, current, soc.");
            return;
        }
    }
    if (edit.fields == 0) { writer->puts("No fields to set."); return; }

    if (!m_batctrl.SetProfile((uint8_t)pos, edit)) {
        writer->puts("Profile write unavailable — another command is in progress. Try again.");
        return;
    }
    writer->printf("Writing profile %d (waking vehicle)...\n", pos);
    if (!PollBatCtrlResult(writer)) return;
    writer->printf("Profile %d updated.\n", pos);
}

// ---------------------------------------------------------------------------
// Window heating CLI (xvg windowheat)
// ---------------------------------------------------------------------------

// Window argument: "both" (default) | "front" | "rear" -> PO2_WINDOW_HEATER_* bits, or 0 if unrecognized.
static uint8_t vwe_parse_windows(int argc, const char* const* argv) {
    if (argc < 1 || vwe_ciequal(argv[0], "both")) return bap::egolf::PO2_WINDOW_HEATERS;
    if (vwe_ciequal(argv[0], "front") || vwe_ciequal(argv[0], "windscreen")) return bap::egolf::PO2_WINDOW_HEATER_FRONT;
    if (vwe_ciequal(argv[0], "rear")) return bap::egolf::PO2_WINDOW_HEATER_REAR;
    return 0;
}

void OvmsVehicleVWeGolf::CommandWindowHeat(OvmsWriter* writer, bool enable, int argc, const char* const* argv) {
    // Fire-and-forget like climatecontrol: the result shows in the log, in
    // xvg.v.env.climate.heaterstate / heaters and xvg.v.env.heated_front_window / heated_rear_window,
    // and a failure notifies on xvg.climate.
    uint8_t windows = vwe_parse_windows(argc, argv);
    if (windows == 0) { writer->puts("Windows: both | front | rear"); return; }
    if (!m_batctrl.WindowHeat(enable, windows)) {
        writer->puts(enable && VWeGolfBatteryControl::IgnitionOn()
                         ? "Window heating refused — the ignition is on."
                         : "Window heating refused — another command is in progress. Try again.");
        return;
    }
    writer->printf("Window heating %s (%s) requested (waking vehicle).\n", enable ? "start" : "stop",
                   windows == bap::egolf::PO2_WINDOW_HEATER_FRONT ? "front"
                   : windows == bap::egolf::PO2_WINDOW_HEATER_REAR ? "rear" : "both");
}

void OvmsVehicleVWeGolf::CommandListTimers(OvmsWriter* writer) {
    if (!m_batctrl.ListTimers()) {
        writer->puts("Timer read unavailable — another command is in progress. Try again.");
        return;
    }
    writer->puts("Reading departure timers from the vehicle (waking it if asleep)...");
    if (!PollBatCtrlResult(writer)) return;

    bap::egolf::Timer timers[VWeGolfBatteryControl::kNumTimers];
    bool seen[VWeGolfBatteryControl::kNumTimers];
    uint8_t mask = 0;
    uint8_t n = m_batctrl.GetTimers(timers, VWeGolfBatteryControl::kNumTimers, mask, seen);
    // If the enable mask never broadcast this read, its value is the reset default (0) — show "?" for
    // the En column rather than a misleading "off".
    bool mask_seen = m_batctrl.TimerMaskSeen();

    writer->puts("Departure timers:");
    writer->printf("  #  En   Time   Days                Profile\n");
    for (uint8_t i = 0; i < n; i++) {
        const char* en = !mask_seen ? "?" : ((mask & (1u << i)) ? "on" : "off");
        if (!seen[i]) {  // enable state may be known, but this slot broadcast no record
            writer->printf("  %u  %-3s  (no record read)\n", i + 1, en);
            continue;
        }
        const bap::egolf::Timer& t = timers[i];
        char days[28];
        vwe_weekdays_str(t.weekdays, days, sizeof(days));
        if (t.oneShot() && t.hasDate()) {  // one-shot carries a fire date -> append it
            size_t l = strlen(days);
            snprintf(days + l, sizeof(days) - l, " %02u.%02u.20%02u", t.day, t.month, t.year);
        }
        writer->printf("  %u  %-3s  %02u:%02u  %-18s  %u\n", i + 1, en, t.hour, t.minute, days, t.refId);
    }
    writer->puts("Profile = the bound charge location (see 'xvg charge profile list'); it supplies the");
    writer->puts("target SoC / current / temperature the timer charges or climatises to.");
}

void OvmsVehicleVWeGolf::CommandSetTimer(OvmsWriter* writer, int argc, const char* const* argv) {
    // xvg charge timer set <slot 1-3> <HH:MM> <days> <profile 1-3>  (recurring only)
    if (argc < 4) {
        writer->puts("Usage: xvg charge timer set <slot 1-3> <HH:MM> <days> <profile 1-3>");
        writer->puts("  days:    daily | mon-fri | weekends | a list e.g. mon,tue,fri");
        writer->puts("  profile: a charge location from 'xvg charge profile list' — it sets the target");
        writer->puts("           SoC/current/temp. Profile 0 (Optionen) can't be used for a timer.");
        return;
    }
    int slot = atoi(argv[0]);
    if (slot < 1 || slot > VWeGolfBatteryControl::kNumTimers) { writer->puts("Slot must be 1-3."); return; }
    uint8_t h, m;
    if (!vwe_parse_hhmm(argv[1], h, m)) { writer->puts("Time must be HH:MM (24-hour)."); return; }
    uint8_t days;
    if (!vwe_parse_weekdays(argv[2], days)) {
        writer->puts("Days must be: daily, mon-fri, weekends, or a list like mon,tue,fri.");
        return;
    }
    // Profile (refId) is REQUIRED — a timer has NO SoC target of its own; it inherits target SoC /
    // current / temperature from the bound charge location, so make the user choose. Not 0: the BCU
    // stores it as profile 1, without an error. Accepts "<n>" or "profile <n>".
    const char* p = argv[3];
    if (vwe_ciequal(p, "profile")) {
        if (argc < 5) { writer->puts("Missing profile number after 'profile'."); return; }
        p = argv[4];
    }
    int r = atoi(p);
    if (r < 1 || r > 3) { writer->puts("Profile must be 1-3 (see 'xvg charge profile list')."); return; }
    uint8_t refId = (uint8_t)r;

    bap::egolf::Timer t;  // recurring: date bytes stay 0xFF (no fixed date); the car fires by weekday
    t.hour = h; t.minute = m; t.weekdays = days; t.refId = refId;
    if (!m_batctrl.SetTimer((uint8_t)slot, t)) {
        writer->puts("Timer write unavailable — another command is in progress. Try again.");
        return;
    }
    char dbuf[28];
    vwe_weekdays_str(days, dbuf, sizeof(dbuf));
    writer->printf("Writing timer %d: %02u:%02u %s, profile %u (waking vehicle)...\n",
                   slot, h, m, dbuf, refId);
    if (!PollBatCtrlResult(writer)) return;
    writer->printf("Timer %d set and enabled.\n", slot);
}

void OvmsVehicleVWeGolf::CommandTimerEnable(OvmsWriter* writer, int argc, const char* const* argv,
                                            bool enable) {
    if (argc < 1) {
        writer->printf("Usage: xvg charge timer %s <slot 1-3>\n", enable ? "enable" : "disable");
        return;
    }
    int slot = atoi(argv[0]);
    if (slot < 1 || slot > VWeGolfBatteryControl::kNumTimers) { writer->puts("Slot must be 1-3."); return; }
    if (!m_batctrl.EnableTimer((uint8_t)slot, enable)) {
        writer->puts("Timer change unavailable — another command is in progress. Try again.");
        return;
    }
    writer->printf("%s timer %d (waking vehicle)...\n", enable ? "Enabling" : "Disabling", slot);
    if (!PollBatCtrlResult(writer)) return;
    writer->printf("Timer %d %s.\n", slot, enable ? "enabled" : "disabled");
}
