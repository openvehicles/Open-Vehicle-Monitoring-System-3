/*
 ;    Project:       Open Vehicle Monitor System
 ;    Date:          1th October 2018
 ;
 ;    Changes:
 ;    1.0  Initial release
 ;
 ;    (C) 2018       Martin Graml
 ;    (C) 2019       Thomas Heuer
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
 ;
 ; Most of the CAN Messages are based on https://github.com/MyLab-odyssey/ED_BMSdiag
 ; https://github.com/MyLab-odyssey/ED4scan
 */

#ifndef __VEHICLE_SMARTEQ_H__
#define __VEHICLE_SMARTEQ_H__

// --- Constants ---
#define VERSION "2.2.0"
#define PRESET_VERSION 20261206        // Configuration preset version
#define PRESET_VERSION_12VREF 20261206 // Configuration preset version for 12V reference migration, defined separately to allow setting 12V reference migration
#define DEFAULT_BATTERY_CAPACITY 16700 // <- net 16700 Wh, gross 17600 Wh
#define MAX_POLL_DATA_LEN 126
#define CELLCOUNT 96
#define SQ_CANDATA_TIMEOUT 10          // seconds until car goes to sleep without CAN activity
#define ADC_CALIB_FACTOR 0.992f        // empirical calibration factor

#include "ovms_log.h"

#include <deque>
#include <string>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <cmath>
#include <stdint.h>
#include <stdio.h>
#include <sdkconfig.h>
#include <vector>
#include <string>

#include "can.h"
#include "vehicle.h"
#include "metrics_standard.h"
#include "ovms_server_v2.h"
#include "ovms_server_v3.h"

#include "ovms_config.h"
#include "ovms_metrics.h"
#include "ovms_command.h"
#include "ovms_events.h"
#include "ovms_notify.h"
#include "ovms_peripherals.h"
#include "ovms_time.h"

#ifdef CONFIG_OVMS_COMP_WEBSERVER
#include "ovms_webserver.h"
#endif

// CAN buffer access macros: b=byte# 0..7 / n=nibble# 0..15
#define CAN_BYTE(b)     data[b]
#define CAN_UINT(b)     (uint16_t(((uint16_t)CAN_BYTE(b) << 8) | (uint16_t)CAN_BYTE((b)+1)))
#define CAN_UINT24(b)   (uint32_t( ((uint32_t)CAN_BYTE(b) << 16) | ((uint32_t)CAN_BYTE((b)+1) << 8) | (uint32_t)CAN_BYTE((b)+2) ))
#define CAN_UINT32(b)   (uint32_t( ((uint32_t)CAN_BYTE(b) << 24) | ((uint32_t)CAN_BYTE((b)+1) << 16) | ((uint32_t)CAN_BYTE((b)+2) << 8) | (uint32_t)CAN_BYTE((b)+3) ))
#define CAN_NIBL(b)     (data[b] & 0x0f)
#define CAN_NIBH(b)     (data[b] >> 4)
#define CAN_NIB(n)      (((n)&1) ? CAN_NIBL((n)>>1) : CAN_NIBH((n)>>1))

// Vehicle specific MSG protocol command IDs:
#define CMD_SetChargeAlerts         204 // (suffsoc)

enum poll_states
  {
  POLLSTATE_OFF,      //- car is off
  POLLSTATE_AWAKE,    //- car is awake but not driving or charging
  POLLSTATE_ON,       //- car is on (driving)
  POLLSTATE_CHARGING  //- car is charging
  };

using namespace std;

typedef std::vector<OvmsPoller::poll_pid_t, ExtRamAllocator<OvmsPoller::poll_pid_t>> poll_vector_t;
typedef std::initializer_list<const OvmsPoller::poll_pid_t> poll_list_t;

class OvmsVehicleSmartEQ : public OvmsVehicle
{
  // =========================================================================
  // public
  // =========================================================================
  public:
    OvmsVehicleSmartEQ();
    ~OvmsVehicleSmartEQ();

    // --- CAN / Poll overrides ---
    void IncomingFrameCan1(CAN_frame_t* p_frame) override;
    void IncomingPollReply(const OvmsPoller::poll_job_t &job, uint8_t* data, uint8_t length) override;
    void IncomingPollError(const OvmsPoller::poll_job_t &job, int32_t code) override;

    // --- Vehicle logic handlers ---
    void HandleCharging();
    void HandleEnergy();
    void HandleTripcounter();
    void HandleServerCon();
    void UpdateChargeMetrics();
    int  calcMinutesRemaining(float target, float charge_voltage, float charge_current);
    void HandlePollState();
    void OnlineState();
    void HandleOBDpolling();
    void ResetChargingValues();
    void ResetTripCounters();
    void ResetTotalCounters();
    void Check12vState();
    void CheckParkTimeTrickle(uint32_t ticker);
    void setTPMSValue();
    void ReCalcADCfactor(float can12V, OvmsWriter* writer=nullptr);
    void smart12VHistory();
    void smartDCDCHistory();

    // --- Notification methods ---
    void NotifyTripReset();
    void NotifyTripStart();
    void NotifyTripCounters();
    void NotifyTotalCounters();
    void NotifyMaintenance();
    void Notify12Vcharge();
    void NotifySOClimit();
    void NotifyHVCycles(bool alert = false);
    void SendGPSLog();

    // --- Door / Lock state ---
    bool DoorOpen();
    void DoorLockState();
    void DoorOpenState();

    // --- Vehicle state management ---
    void smartOn();
    void smartOff();
    void smartAwake();
    void smartSleep();
    void smartChargeStart();
    void smartChargeStop();
    void smartChargePrepare();
    void smartChargeFinish();
    void smartOBDpolling(bool activate = true);
    void smartCANbusAccess(bool activate);
    void smartCoolDownPolling(int delay_sec = 10);
    void smartCAN2Metrics();

    // --- Command overrides ---
    vehicle_command_t CommandClimateControl(bool enable) override; // Override to add support for preconditioning and 12V trickle charge -> CommandClimateControlEQ
    vehicle_command_t CommandHomelink(int button, int durationms=1000) override;
    vehicle_command_t CommandWakeup() override;
    vehicle_command_t CommandStat(int verbosity, OvmsWriter* writer) override;
    vehicle_command_t CommandLock(const char* pin) override;
    vehicle_command_t CommandUnlock(const char* pin) override;
    vehicle_command_t CommandActivateValet(const char* pin) override;
    vehicle_command_t CommandDeactivateValet(const char* pin) override;
    vehicle_command_t CommandStartCharge() override;
    vehicle_command_t CommandStopCharge() override;

    // --- Custom vehicle commands ---
    
    vehicle_command_t CommandClimateControlEQ(bool enable, bool restart = false, int minutes = 0, bool trickle = false);
    vehicle_command_t CommandCanVector(uint32_t txid, uint32_t rxid, std::vector<std::string> hexbytes, bool reset=false, bool wakeup=false);
    vehicle_command_t ProcessMsgCommand(std::string &result, int command, const char* args);
    vehicle_command_t MsgCommandCA(std::string &result, int command, const char* args);
    virtual vehicle_command_t CommandTripStart(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandTripReset(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandMaintenance(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandTripCounters(int verbosity, OvmsWriter* writer, const char* title = "Trip counter values:");
    virtual vehicle_command_t CommandTripTotal(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t Command12Vcharge(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandTPMSset(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandDDT4all(int number, OvmsWriter* writer);
    virtual vehicle_command_t CommandDDT4List(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandCanWrite(const std::string& params, OvmsWriter* writer);
    virtual vehicle_command_t CommandSOClimit(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandED4scan(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandPreset(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandSetDefault(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandHVCycles(int verbosity, OvmsWriter* writer, bool alert = false);
    virtual vehicle_command_t CommandDtcRead(int verbosity, OvmsWriter* writer, const char* target, bool json_mode = false);
    virtual vehicle_command_t CommandDtcList(int verbosity, OvmsWriter* writer);
    virtual vehicle_command_t CommandDtcExt(int verbosity, OvmsWriter* writer, const char* ecu_arg, const char* dtc_hex);
    virtual vehicle_command_t CommandDtcClear(int verbosity, OvmsWriter* writer, const char* target);
    static size_t GetDtcEcuCount();
    static bool GetDtcEcuInfo(size_t index, const char** key, const char** name,
                              uint16_t* txid, uint16_t* rxid, size_t* dtc_count);
    bool BeginDtcCanAccess(bool& was_active);
    void EndDtcCanAccess(bool was_active);
    bool ShouldDisplayDtcStatus(uint8_t status) const;
    int SendDtcPollRequest(uint16_t txid, uint16_t rxid, const std::string& req, std::string& resp, int timeout_ms);

    // --- Web interface ---
#ifdef CONFIG_OVMS_COMP_WEBSERVER
    void WebInit();
    void WebDeInit();
    static void WebCfgFeatures(PageEntry_t& p, PageContext_t& c);
    static void WebCfgTPMS(PageEntry_t& p, PageContext_t& c);
    static void WebCfgADC(PageEntry_t& p, PageContext_t& c);
    static void WebCfgTrickle(PageEntry_t& p, PageContext_t& c);
    static void WebCfgBattery(PageEntry_t& p, PageContext_t& c);
    static void WebDispED4scan(PageEntry_t& p, PageContext_t& c);
    static void WebDispDTC(PageEntry_t& p, PageContext_t& c);
#endif

    // --- Config / Features ---
    void ConfigChanged(OvmsConfigParam* param) override;
    bool SetFeature(int key, const char* value);
    const std::string GetFeature(int key);
    uint64_t swap_uint64(uint64_t val);

    // --- Static shell command handlers ---
    static void xsq_trip_start(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_trip_reset(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_maintenance(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_hvcycles(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_trip_counters(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_trip_total(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_tpms_set(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_ddt4all(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_ddt4list(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_canwrite(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_calc_adc(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_trickle(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_settrickle(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_climate(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_climate_common(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv, bool trickle);
    static void xsq_ed4scan(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_preset(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_tpms_status(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_setdefault(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_dtc_read(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_dtc_json(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_dtc_list(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_dtc_ext(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);
    static void xsq_dtc_clear(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv);

    // --- Inline state helpers ---
    bool UsesTpmsSensorMapping() override { return true; } // using m_tpms_index[]
    bool IsOffEQ() { return m_poll_state == POLLSTATE_OFF; }
    bool IsAwakeEQ() { return can_awake || can_charge_inprogress || can_env_on || can_hvac || m_cmd_wakeup; }
    bool IsHVonEQ() { return can_battery_on && IsAwakeEQ(); }
    bool IsOnEQ() { return can_env_on; }
    bool IsChargingEQ() { return can_charge_inprogress; }
    bool IsOnHVACEQ() { return can_hvac; }
    bool IsCANwrite() { return !m_disable_write_alert && ( m_enable_write || m_enable_write_caron || m_enable_write_caroff ); }
    bool canCANbusActive() { return !m_disable_write_alert && ((m_enable_write) ||
                                     (m_enable_write_caron && (IsOnEQ() || IsChargingEQ())) || 
                                     (m_enable_write_caroff && !IsOnEQ()) ); }
    bool Is12VchargeEQ() {
      return StdMetrics.ms_v_bat_12v_voltage->AsFloat(0.0f) >= m_12v_chg_threshold ||
             (m_can_active && StdMetrics.ms_v_charge_12v_voltage->AsFloat(0.0f) >= m_12v_chg_threshold) ||
             (m_can_active && can_charging12v);
    }

  // =========================================================================
  // protected
  // =========================================================================
  protected:
    // --- Ticker / Poller overrides ---
    void Ticker1(uint32_t ticker) override;
    void Ticker10(uint32_t ticker) override;
    void Ticker60(uint32_t ticker) override;
    void Ticker3600(uint32_t ticker) override;
    void PollerStateTicker(canbus *bus) override;

    // --- Dashboard / Calculations ---
    void GetDashboardConfig(DashboardConfig& cfg);
    virtual void CalculateEfficiency();
    virtual void CalculateRangeSpeed();

    // --- Vehicle state notification overrides ---
    void NotifyVehicleIdling() override;
    void NotifiedVehicleOn() override;
    void NotifiedVehicleOff() override;
    void NotifiedVehicleAwake() override;
    void NotifiedVehicleAsleep() override;
    void NotifiedVehicleChargeStart() override;
    void NotifiedVehicleChargeStop() override;
    void NotifiedVehicleChargePrepare() override;
    void NotifiedVehicleChargeFinish() override;
    void NotifiedVehicleChargePilotOn() override;
    void NotifiedVehicleChargePilotOff() override;

    // --- Poll reply handlers: BMS ---
    void PollReply_BMS_BattVolts(const char* data, uint16_t reply_len, uint16_t start);
    void PollReply_BMS_BattTemps(const char* data, uint16_t reply_len);
    void PollReply_BMS_BattState(const char* data, uint16_t reply_len);
    void PollReply_BMS_HVContactorCycles(const char* data, uint16_t reply_len);
    void PollReply_BMS_SOC(const char* data, uint16_t reply_len);
    void PollReply_BMS_SOCRecal(const char* data, uint16_t reply_len);
    void PollReply_BMS_CellResistance(const char* data, uint16_t reply_len, uint16_t start);
    void PollReply_BMS_BattHealth(const char* data, uint16_t reply_len);
    void PollReply_BMS_ProductionData(const char* data, uint16_t reply_len);
    void PollReply_BMS_IdentificationData(const char* data, uint16_t reply_len);

    // --- Poll reply handlers: TDB ---
    void PollReply_TDB(const char* data, uint16_t reply_len);

    // --- Poll reply handlers: BCM ---
    void PollReply_BCM_VIN(const char* data, uint16_t reply_len);
    void PollReply_BCM_TPMS_InputCapt(const char* data, uint16_t reply_len);
    void PollReply_BCM_TPMS_Status(const char* data, uint16_t reply_len);
    void PollReply_BCM_DoorlockEEPROM(const char* data, uint16_t reply_len);

    // --- Poll reply handlers: EVC ---
    void PollReply_EVC_DCDC_ActReq(const char* data, uint16_t reply_len);
    void PollReply_EVC_HV_Energy(const char* data, uint16_t reply_len);
    void PollReply_EVC_PlugDetected(const char* data, uint16_t reply_len);
    void PollReply_EVC_Traceability(const char* data, uint16_t reply_len);
    void PollReply_EVC_DCDC_Load(const char* data, uint16_t reply_len);
    void PollReply_EVC_DCDC_VoltReq(const char* data, uint16_t reply_len);
    void PollReply_EVC_DCDC_Volt(const char* data, uint16_t reply_len);
    void PollReply_EVC_DCDC_Amps(const char* data, uint16_t reply_len);
    void PollReply_EVC_DCDC_Power(const char* data, uint16_t reply_len);
    void PollReply_EVC_USM14VVoltage(const char* data, uint16_t reply_len);
    void PollReply_EVC_14VBatteryVoltage(const char* data, uint16_t reply_len);
    void PollReply_EVC_14VBatteryVoltageReq(const char* data, uint16_t reply_len);
    void PollReply_EVC_CabinBlower(const char* data, uint16_t reply_len);

    // --- Poll reply handlers: OBL ---
    void PollReply_OBL_ChargerAC(const char* data, uint16_t reply_len);
    void PollReply_OBL_JB2AC_Ph_RMS_A(const char* data, uint16_t reply_len, int idx);
    void PollReply_OBL_JB2AC_Ph_RMS_V(const char* data, uint16_t reply_len, int idx);
    void PollReply_OBL_JB2AC_Power(const char* data, uint16_t reply_len);
    void PollReply_OBL_JB2AC_LeakageDiag(const char* data, uint16_t reply_len);
    void PollReply_OBL_JB2AC_PhaseFreq(const char* data, uint16_t reply_len);
    void PollReply_OBL_JB2AC_Current_GR(const char* data, uint16_t reply_len, int idx);
    void PollReply_OBL_JB2AC_Current(const char* data, uint16_t reply_len, int idx);

    // --- Poll reply handlers: OBD ---
    void PollReply_obd_time(const char* data, uint16_t reply_len);
    void PollReply_obd_start_trip(const char* data, uint16_t reply_len);
    void PollReply_obd_start_time(const char* data, uint16_t reply_len);
    void PollReply_obd_mt_day(const char* data, uint16_t reply_len);
    void PollReply_obd_mt_km(const char* data, uint16_t reply_len);
    void PollReply_obd_mt_level(const char* data, uint16_t reply_len);

    // --- Internal buffer ---
    std::string   m_rxbuf;

    // --- Command pointers ---
    OvmsCommand *cmd_xsq;                               // command for xsq
    OvmsCommand *cmd_tpms;                              // command for tpms
    OvmsCommand *cmd_show;                              // command for show
    OvmsCommand *cmd_dtc;                               // command for dtc

    // --- Custom metrics: general ---
    OvmsMetricBool          *mt_bus_awake;              // Can Bus active
    OvmsMetricString        *mt_canbyte;                // DDT4all canbyte
    OvmsMetricFloat         *mt_adc_factor;             // calculated ADC factor for 12V measurement
    OvmsMetricVector<float> *mt_adc_factor_history;     // last 10 calculated ADC factors for 12V measurement
    OvmsMetricVector<float> *mt_12v_undervolt_history;  // last 10 12V undervolt measurements as vector for graphing
    OvmsMetricString        *mt_poll_state;             // Poller state
    OvmsMetricInt           *mt_ed4_values;             // ED4scan: number of cells to show
    OvmsMetricString        *mt_reset_time;             // Time since last reset (hh:mm)
    OvmsMetricString        *mt_start_time;             // Time since start (hh:mm)
    OvmsMetricFloat         *mt_start_distance;         // Trip distance since start (km)

    // --- Custom metrics: 0x646 ---
    OvmsMetricFloat         *mt_reset_consumption;      // Average trip consumption (kWh/100km) reset
    OvmsMetricFloat         *mt_reset_distance;         // Trip distance (km) reset
    OvmsMetricFloat         *mt_reset_energy;           // Trip energy consumption (kWh) reset
    OvmsMetricFloat         *mt_reset_speed;            // Average trip speed (km/h) reset

    // --- Custom metrics: 0x658 ---
    OvmsMetricString        *mt_bat_serial;             // Battery serial number (decimal)

    // --- Custom metrics: BMS production data (PID 0x90) ---
    OvmsMetricString        *mt_bms_prod_data;          // BMS production data formatted (serial, MM/YYYY)

    // --- Custom metrics: BMS Identification (PID 0x80) ---
    OvmsMetricString        *mt_bms_ident_data;         // BMS Identification: PartNo|Supplier|DiagV|HW|SW|basicPart|Ed|Cal
    OvmsMetricString        *mt_bms_part_no;            // BMS Part Number (PartNumber.LowerPart)
    OvmsMetricString        *mt_bms_hw_version;         // BMS Hardware Version (HardwareNumber.LowerPart)
    OvmsMetricString        *mt_bms_sw_version;         // BMS Software Version (SoftwareNumber hex)
    OvmsMetricInt           *mt_bms_mfr_id;             // BMS Manufacturer Identification Code
    OvmsMetricString        *mt_bms_basic_parts;        // BMS BasicPartList (PN/HW/Approval hex)

    // --- Custom metrics: 0x637 ---
    OvmsMetricFloat         *mt_energy_used;            // Energy used since mission start (kWh)
    OvmsMetricFloat         *mt_energy_recd;            // Energy recovered since mission start (kWh)
    OvmsMetricFloat         *mt_energy_aux;             // Auxiliary consumption since mission start (kWh)

    // --- Custom metrics: 0x62d ---
    OvmsMetricFloat         *mt_worst_consumption;      // Worst average consumption (kWh/100km)
    OvmsMetricFloat         *mt_best_consumption;       // Best average consumption (kWh/100km)
    OvmsMetricFloat         *mt_bcb_power_mains;        // BCB power from mains (W)

    // --- Custom metrics: odometer ---
    OvmsMetricFloat         *mt_pos_odometer_trip;           // odometer trip in km
    OvmsMetricFloat         *mt_pos_odometer_start;          // remind odometer start
    OvmsMetricFloat         *mt_pos_odometer_start_total;    // remind odometer start for kWh/100km
    OvmsMetricFloat         *mt_pos_odometer_trip_total;     // counted km for kWh/100km

    // --- Custom metrics: EVC 12V ---
    // Index 0=dcdc_volt_req, 1=dcdc_volt, 2=dcdc_power, 3=usm_volt, 4=batt_volt_can, 5=batt_volt_req, 6=dcdc_amps, 7=dcdc_load
    OvmsMetricVector<float> *mt_evc_dcdc;                    // EVC 12V system values vector
    OvmsMetricString        *mt_evc_traceability;            // Frame Traceability: ITG/Factory/Serial
    OvmsMetricBool          *mt_evc_plug_detected;           // Charging plug detected by charger (0x339D)
    OvmsMetricInt           *mt_12v_trickle_charge_count;    // Number of 12V trickle activations in the last 24h

    // --- Custom metrics: BMS ---
    OvmsMetricVector<float> *mt_bms_voltages;                // Voltages: [0]=cv_min, [1]=cv_max, [2]=cv_mean, [3]=cv_sum, [4]=contactor, [5]=traction link 12V, [6]=12v_bms_clamp30, [7]=Open Circuit 12V
    OvmsMetricVector<int>   *mt_bms_contactor_cycles;        // [0]=max, [1]=now, [2]=consumed, [3]=diff, [4]=1h_count
    OvmsMetricVector<float> *mt_bms_soc_values;              // SOC values: [0]=kernel, [1]=real, [2]=min, [3]=max, [4]=display
    OvmsMetricString        *mt_bms_soc_recal_state;         // SOC Recalibration State
    OvmsMetricFloat         *mt_bms_soh;                     // State of Health (%)
    // BMS capacity values: Index 0=usable_max, 1=init, 2=estimate, 3=loss_pct
    OvmsMetricVector<float> *mt_bms_cap;                     // BMS capacity values vector
    OvmsMetricInt           *mt_bms_mileage;                 // Battery mileage (km)
    OvmsMetricString        *mt_bms_voltage_state;           // Voltage State text
    OvmsMetricVector<float> *mt_bms_cell_resistance;         // Cell resistances (mOhm)
    OvmsMetricFloat         *mt_bms_nominal_energy;          // Nominal battery energy (kWh)
    OvmsMetricInt           *mt_bms_HVcontactStateCode;      // contactor state: 0 := OFF, 1 := PRECHARGE, 2 := ON
    OvmsMetricString        *mt_bms_HVcontactStateTXT;       // contactor state text
    OvmsMetricInt           *mt_bms_EVmode;                  // Mode the EV is actually in: 0 = none, 1 = slow charge, 2 = fast charge, 3 = normal, 4 = Quick Drop, 5 = Cameleon (Non-Isolated Charging)
    OvmsMetricString        *mt_bms_EVmode_txt;              // Mode the EV is actually in text
    OvmsMetricBool          *mt_bms_interlock_hvplug;        // HV plug interlock
    OvmsMetricBool          *mt_bms_interlock_service;       // Service disconnect interlock
    OvmsMetricInt           *mt_bms_fusi_mode;               // FUSI mode code
    OvmsMetricString        *mt_bms_fusi_mode_txt;           // FUSI mode text
    OvmsMetricInt           *mt_bms_safety_mode;             // Safety mode code
    OvmsMetricString        *mt_bms_safety_mode_txt;         // Safety mode text

    // --- Custom metrics: OBL (On-Board Loader / Charger) ---
    OvmsMetricVector<float> *mt_obl_main_amps;          // AC current of L1, L2, L3
    OvmsMetricVector<float> *mt_obl_main_volts;         // AC voltage of L1, L2, L3
    OvmsMetricVector<float> *mt_obl_main_CHGpower;      // Power of rail1, rail2 W (x/2) & max available kw (x/64)
    OvmsMetricBool          *mt_obl_fastchg;            // 22kw fast charge enabled
    // OBL misc values: Index 0=freq, 1=ground_resistance, 2=max_current, 3=dc_current, 4=hf10kHz_current, 5=hf_current, 6=lf_current
    OvmsMetricVector<float> *mt_obl_misc;               // OBL misc values vector
    OvmsMetricString        *mt_obl_main_leakage_diag;  // Leakage diagnostic

    // --- Custom metrics: OBD maintenance ---
    OvmsMetricInt           *mt_obd_duration;           // obd duration
    OvmsMetricInt           *mt_obd_mt_day_prewarn;     // Maintaince pre warning days
    OvmsMetricInt           *mt_obd_mt_day_usual;       // Maintaince usual days
    OvmsMetricInt           *mt_obd_mt_km_usual;        // Maintaince usual km
    OvmsMetricString        *mt_obd_mt_level;           // Maintaince level

    // --- Custom metrics: TPMS ---
    OvmsMetricVector<short> *mt_tpms_low_batt;          // 4 wheel low battery flags (0=ok, 1=low)
    OvmsMetricVector<short> *mt_tpms_missing_tx;        // 4 wheel missing transmitter flags (0=ok, 1=missing)
    OvmsMetricFloat         *mt_dummy_pressure;         // Dummy pressure for TPMS

    // --- Custom metrics: DTC status filter & clear guard ---
    OvmsMetricBool          *mt_dtc_active;             // Show DTCs with status bit 0x01 (active)
    OvmsMetricBool          *mt_dtc_thisCycle;          // Show DTCs with status bit 0x02 (thisCycle)
    OvmsMetricBool          *mt_dtc_pending;            // Show DTCs with status bit 0x04 (pending)
    OvmsMetricBool          *mt_dtc_confirmed;          // Show DTCs with status bit 0x08 (confirmed)
    OvmsMetricBool          *mt_dtc_notCompClear;       // Show DTCs with status bit 0x10 (notCompClear)
    OvmsMetricBool          *mt_dtc_failedSinceClear;   // Show DTCs with status bit 0x20 (failedSinceClear)
    OvmsMetricBool          *mt_dtc_notCompCycle;       // Show DTCs with status bit 0x40 (notCompCycle)
    OvmsMetricBool          *mt_dtc_warningLamp;        // Show DTCs with status bit 0x80 (warningLamp)
    OvmsMetricBool          *mt_dtc_none;               // Show DTCs with status 0x00 (none)
    OvmsMetricBool          *mt_dtc_clear;              // Allow clearing DTCs via 'xsq dtc clear'

    // --- Custom metrics: BCM ---
    OvmsMetricString        *mt_bcm_vehicle_state;      // vehicle state
    OvmsMetricBool          *mt_driver_door_locked;     // Driver door locked status

    // --- Config-driven member variables ---
    bool m_enable_write = false;            // canwrite enable write access
    bool m_enable_write_caron = false;      // canwrite enable write access, only when car is on
    bool m_enable_write_caroff = false;     // canwrite enable write access, only when car is off
    bool m_disable_write_sleep = false;     // canwrite disable write access, only when car is asleep
    bool m_disable_write_alert = false;     // canwrite disable write access, when HV cycles alert is triggered
    bool m_can_active = false;              // true if CAN bus is in active mode, false if in listen-only mode
    bool m_enable_LED_state = false;        // Online LED State
    bool m_enable_lock_state = true;        // Lock State
    bool m_enable_door_state = true;        // Door Open State
    bool m_tpms_alert_enable = true;        // TPMS Alert enabled
    bool m_tpms_temp_enable = false;        // TPMS Temperature Display enabled
    bool m_resettrip = true;                // Reset Trip Values when true/false = Charging/Driving
    bool m_resettotal = false;              // Reset kWh/100km Values when Driving
    bool m_tripnotify = false;              // Trip Reset Notification on/off
    bool m_bcvalue = false;                 // use kWh/100km Value from mt_use_at_reset = true, Calculated = false
    bool m_12v_charge = true;               // 12V charge on/off
    bool m_12v_charge_state = false;        // 12V charge state
    bool m_extendedStats = false;           // extended stats for trip and maintenance data
    bool m_enable_calcADCfactor = false;    // enable calculation of ADC factor
    bool m_gps_log_enable = false;          // enable GPS history log (V2 L message), opt-in only
    bool m_dcdc_log_enable = false;         // enable DCDC history log (XSQ-DCDC-charging), opt-in only
    bool m_cmd_wakeup = false;              // wakeup command issued
    int m_reboot_ticker = 0;                // ticker for network restart
    int m_reboot_time = 30;                 // Restart Network time (minutes), when Server connection is lost
    int m_TPMS_FL = 0;                      // TPMS Sensor Front Left
    int m_TPMS_FR = 0;                      // TPMS Sensor Front Right
    int m_TPMS_RL = 0;                      // TPMS Sensor Rear Left
    int m_TPMS_RR = 0;                      // TPMS Sensor Rear Right
    int m_park_timeout_secs = 600;          // parking timeout in seconds
    int m_full_km = 126;                    // full battery km value for SoC calculation
    int m_cfg_preset_version = 0;           // config preset version set in CommandPreset by defined PRESET_VERSION in top of this file
    int m_suffsoc = 0;                      // minimum SoC for charging
    int m_suffrange = 0;                    // minimum range for charging
    int m_12v_trickle_time = 10;            // 12V trickle charge time in minutes, Pre-conditioning (5 mins per run) is used to trickle 12V (default 10 minutes, max 30 minutes) set m_climate_restart_ticker
    int m_12v_trickle_park_days = 0;        // park days interval before 12V trickle charge (0 = disabled)
    int m_12v_trickle_park_hour = 12;       // scheduled hour (0..23) for park-time 12V trickle charge
    int m_12v_trickle_park_min = 0;         // scheduled minute (0..59) for park-time 12V trickle charge
    int m_12v_trickle_park_time = 10;       // park-time 12V trickle charge duration in minutes (5..30)
    float m_12v_trickle_charging = 12.0f;   // threshold voltage for 12V trickle charge starting (default: 12.0V)
    float m_12v_chg_threshold = 13.1f;      // threshold voltage for 12V charging detection and ADC calibration (default: 13.1V)
    float m_front_pressure = 225.0f;        // Front Tire Pressure
    float m_rear_pressure = 255.0f;         // Rear Tire Pressure
    float m_pressure_warning = 40.0f;       // Pressure Warning
    float m_pressure_alert = 70.0f;         // Pressure Alert
    std::string m_hl_canbyte = "";          // canbyte variable for unv
    std::deque<float> m_adc_factor_history;     // ring buffer (max 10) for ADC factors
    std::deque<float> m_12v_undervolt_history;  // ring buffer (max 10) for 12V undervoltage measurements
    float m_ref12V = 12.6f;                 // reference 12V voltage (default: 12.6V)
    float m_alert12V = 0.9f;                // alert threshold 12V voltage drop (vehicle default: 1.6V)
    bool m_12v_alerted = false;             // 12V undervolt alert triggered
    int m_12v_alerted_ticker = -1;          // cooldown ticker for 12V undervolt alert reset

    // --- Internal state variables ---
    bool m_indicator = false;               // activate indicator e.g. 7 times or whatever
    bool m_ddt4all = false;                 // DDT4ALL mode
    bool m_dtc_session = false;             // Active DTC diagnostic session guard
    bool m_warning_unlocked = false;        // unlocked warning
    bool m_warning_dooropen = false;        // open doors warning
    bool m_modem_restart = false;           // modem restart enabled
    bool m_notifySOClimit = false;          // notify SOClimit reached one time
    bool m_poll_on_charge = false;          // flag to trigger poll state change actions
    bool m_cmd_locked = false;
    bool m_can_last_acc_state = false;      // last active/listen state from CAN bus
    bool m_climate_trickle = false;         // flag to indicate if trickle charge is active
    bool m_trickle_counted = false;         // flag to prevent counting restarts in the same trickle session
    float m_trickle_voltage = 0.0f;         // 12V voltage before trickle charge is activated
    uint32_t m_12v_trickle_park_marker = 0; // remembered parktime (s) at last park-time trickle activation (0 = reset)
    int m_12v_trickle_park_last_min = -1;   // last minute ID checked at scheduled park-time trickle HH:MM
    static constexpr int ADC_SAMPLES = 5;   // number of samples for ADC factor calculation
    int m_ddt4all_ticker = 0;               // DDT4ALL active ticker
    int m_ddt4all_exec = 0;                 // DDT4ALL ticker for next execution
    int m_led_state = 4;                    // Online LED State: 0=off, 1=red, 2=green, 3=blue, 4=default (configurable)
    int m_12v_ticker = 0;                   // ticker for 12V charge state check
    int m_modem_ticker = 0;                 // ticker for modem restart

    // --- OBDII polling flags ---
    bool m_obdii_745_tpms;                  // basic TPMS without temperature and low battery status
    bool m_obdii_79b;                       // OBDII 79b mode enabled
    bool m_obdii_79b_cell;                  // OBDII 79b cell V/R/T polling enabled
    bool m_obdii_743;                       // OBDII 743 mode enabled
    bool m_obdii_745;                       // OBDII 745 mode enabled
    bool m_obdii_7e4;                       // OBDII 7e4 mode enabled
    bool m_obdii_7e4_dcdc;                  // OBDII 7e4 dcdc mode enabled

    // --- Poll timing / list ---
    bool m_static_ids_read = false;         // flag to track if static IDs have been read at least once
    poll_vector_t m_poll_vector;            // List of PIDs to poll
    bool m_poll_cooldown = true;            // flag to trigger cooldown timer for poll state change
    int m_cooldown_ticker = 15;             // cooldown timer for poll state change

  // =========================================================================
  // private
  // =========================================================================
  private:
    static size_t m_modifier;
    static OvmsVehicleSmartEQ* GetInstance(OvmsWriter* writer=NULL);
    // ADC factor calculation is needed based on 12V reading, only check when car is on or charging to avoid false recalculations based on 12V drop when car is off
    // activated only after reboot
    bool m_check12vadc = true;
    std::deque<uint32_t> m_12v_trickle_charge_times;  // activation timestamps for 12V trickle charge alarm within 24h
    std::deque<uint32_t> m_cchange_times;             // contactor changes timestamps for tracking within 1h
    time_t m_first_startup = 0;                       // last climate notification timestamp

    // --- ADC variables ---
    bool m_ADCfactor_recalc = false;      // request recalculation of ADC factor
    int m_ADCfactor_recalc_timer = 2;     // countdown timer for ADC factor recalculation

    // --- CAN frame intermediate variables (synced to StdMetrics by smartCAN2Metrics in Ticker1) ---
    int can_gear = 0;                     // <0 = reverse, 0 = park/neutral, >0 = drive -- logic by vehicle.cpp events
    int can_duration_full = 0;            // duration until full in minutes
    int can_350_ticker = 0;               // ticker for 0x350 polling, will be reset to SQ_CANDATA_TIMEOUT when 0x350 is received, used to trigger actions on timeout e.g. go to sleep after no CAN activity for some time
    uint32_t can_bat_serial = 0;          // battery serial number
    bool can_awake = false;
    bool can_battery_on = false;
    bool can_locked = true;
    bool can_hvac = false;
    bool can_handbrake = false;
    bool can_headlights = false;
    bool can_door_fl = false;
    bool can_door_fr = false;
    bool can_door_rl = false;
    bool can_door_rr = false;
    bool can_door_trunk = false;
    bool can_chargeport = false;
    bool can_env_on = false;
    bool can_charge_inprogress = false;
    bool can_charging12v = false;
    float can_cabintemp = 0.0f;
    float can_bat_temp = 0.0f;
    float can_bat_voltage = 0.0f;
    float can_charge_climit = 0.0f;
    float can_speed = 0.0f;
    float can_odometer = 0.0f;
    float can_odometer_trip = 0.0f;
    float can_soc = StdMetrics.ms_v_bat_soc->AsFloat(0.0f);
    float can_range_est = 0.0f;
    float can_range_full = 0.0f;
    float can_range_ideal = 0.0f;
    float can_soh = 0.0f;
    float can_kwh_grid_total = 0.0f;
    float can_worst_consumption = 0.0f;
    float can_best_consumption = 0.0f;
    float can_bcb_power_mains = 0.0f;
    float can_consumption_mission = 0.0f;
    float can_recovery_mission = 0.0f;
    float can_aux_consumption = 0.0f;
    float can_rest_consumption = 0.0f;
    float can_trip_distance = 0.0f;
    float can_trip_energy = 0.0f;
    float can_avg_speed = 0.0f;
    const char* can_bat_health = "";

    // --- CAN data state ---
    bool m_candata_poll = false;
    bool m_charge_finished = true;    
    int m_candata_timer = -1;
    int32_t m_above_cycles = 50000;       // alert threshold for cycles counted
    int m_contactor_1h_limit = 8;         // limit for contactor cycles changes per hour (for alerting)

    // --- TPMS internal arrays ---
    bool m_tpms_lowbatt[4] = {};          // 0=ok, 1=low
    bool m_tpms_missing_tx[4] = {};       // 0=ok, 1=missing
    float m_tpms_pressure[4] = {};        // kPa
    float m_tpms_temperature[4] = {};     // °C
    uint32_t m_tpms_last_notify_time[4] = {};  // last TPMS notification time per wheel (24h throttle)
    uint32_t m_tpms_last_alert_time[4] = {};   // last TPMS alert notification time per wheel (24h throttle)
};

#endif //#ifndef __VEHICLE_SMARTEQ_H__
