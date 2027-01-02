/*
;    Project:       Open Vehicle Monitor System
;    Date:          14th March 2017
;
;    Changes:
;    1.0  Initial release
;
;    (C) 2011       Michael Stegen / Stegen Electronics
;    (C) 2011-2017  Mark Webb-Johnson
;    (C) 2011        Sonny Chen @ EPRO/DX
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

#include "ovms_log.h"
static const char *TAG = "v-teslamodelsx";

#include <stdio.h>
#include <string.h>
#include <math.h>
#include "pcp.h"
#include "vehicle_teslamodelsx.h"
#include "ovms_metrics.h"
#include "metrics_standard.h"
#ifdef CONFIG_OVMS_COMP_MCP2515
#include "ovms_peripherals.h"
#endif
#ifdef CONFIG_OVMS_COMP_WEBSERVER
#include "ovms_webserver.h"
#endif

// The messages that we use. With the car on, the buses together carry thousands of messages
// a second, which is more than the vehicle task can handle. So have the others dropped
// before they get there. Any message added to IncomingFrameCanX() belongs here too.
static const uint16_t can1_messages[] =
  {
    0x102, 0x116, 0x207, 0x209, 0x20b, 0x210,
    0x222, 0x237, 0x256, 0x28c, 0x2aa, 0x2c8,
    0x302, 0x306, 0x338, 0x33a, 0x358, 0x382,
    0x398, 0x3a2, 0x3d2, 0x508, 0x53a, 0x5d8,
    0x6f2
  };
// The CAN controller of this bus has six filters, so it can do this by itself
static const uint16_t can2_messages[] =
  {
    0x2f8, 0x318, 0x31f, 0x3d8, 0x65f
  };

OvmsVehicleTeslaModelSX::OvmsVehicleTeslaModelSX()
  {
  ESP_LOGI(TAG, "Tesla Model S and X vehicle module");

  memset(m_vin,0,sizeof(m_vin));
  memset(m_type,0,sizeof(m_type));
  memset(m_country,0,sizeof(m_country));
  m_vin_parts = 0;
  m_charge_w = 0;
  m_charger_seen = false;
  for (int k=0; k<3; k++)
    {
    m_ac_voltage[k] = 0;
    m_ac_current[k] = 0;
    }
  m_ac_limit = 0;
  m_charge_minutes = -1;
  m_charge_limit = 0;
  m_buffer = 0;
  m_charge_stopping = 0;
  m_charge_startkwh = 0;
  m_soc_from_energy = false;
  m_soc_bms = 0;
  m_bms_lastmux = -1;
  m_bms_cycles = 0;
  m_bms_cells = 0;
  m_bms_temps = 0;
  m_candata_timer = TS_CANDATA_TIMEOUT;

  // Earlier firmware stored "no reading" (0xfe or 0xff) as 214C or 215C, with zero pressure
  for (float temp : StandardMetrics.ms_v_tpms_temp->AsVector())
    {
    if (temp >= 0xfe - 40)
      {
      StandardMetrics.ms_v_tpms_temp->Clear();
      StandardMetrics.ms_v_tpms_pressure->Clear();
      break;
      }
    }

#ifdef CONFIG_OVMS_COMP_TPMS
  m_tpms_cmd = Idle;
  m_tpms_pos = 0;
#endif // #ifdef CONFIG_OVMS_COMP_TPMS

#ifdef CONFIG_OVMS_COMP_POLLER
  MyPollers.ClearFilters();
  for (uint16_t id : can1_messages) MyPollers.AddFilter(1, id, id);
  for (uint16_t id : can2_messages) MyPollers.AddFilter(2, id, id);
#endif // #ifdef CONFIG_OVMS_COMP_POLLER

#ifdef CONFIG_OVMS_COMP_MCP2515
  // To see all messages on this bus (e.g. for a CAN log): can can2 setaccfilter
  mcp2515_filter_config_t filter = {};
  filter.mask[0].b.sid = 0x7ff;
  filter.mask[1].b.sid = 0x7ff;
  const int count = sizeof(can2_messages) / sizeof(can2_messages[0]);
  static_assert(count <= 6, "The MCP2515 has six filters");
  for (int k=0; k<6; k++) filter.filter[k].b.sid = can2_messages[(k < count) ? k : 0];
  MyPeripherals->m_mcp2515_1->SetAcceptanceFilter(filter);
#endif // #ifdef CONFIG_OVMS_COMP_MCP2515

  RegisterCanBus(1,CAN_MODE_ACTIVE,CAN_SPEED_500KBPS);  // Tesla Model S/X CAN3: Powertrain
  RegisterCanBus(2,CAN_MODE_ACTIVE,CAN_SPEED_500KBPS);  // Tesla Model S/X CAN6: Chassis
  // Tesla Model S/X CAN4: Body Fault-Tolerant (OVT1 cable) is on bus 3, at 125kbps. We don't
  // use any of its messages, so leave it off. To look at it: can can3 start listen 125000

  // Start with the largest pack; IncomingBms() reduces this to suit the car
  BmsSetCellArrangementVoltage(96, 6);
  BmsSetCellArrangementTemperature(32, 2);
  BmsSetCellLimitsVoltage(1,4.9);
  BmsSetCellLimitsTemperature(-90,90);

#ifdef CONFIG_OVMS_COMP_WEBSERVER
  MyWebServer.RegisterPage("/bms/cellmon", "BMS cell monitor", OvmsWebServer::HandleBmsCellMonitor, PageMenu_Vehicle, PageAuth_Cookie);
#endif
  }

OvmsVehicleTeslaModelSX::~OvmsVehicleTeslaModelSX()
  {
  ESP_LOGI(TAG, "Shutdown Tesla Model S and X vehicle module");
#ifdef CONFIG_OVMS_COMP_POLLER
  MyPollers.ClearFilters();
#endif // #ifdef CONFIG_OVMS_COMP_POLLER
  StandardMetrics.ms_v_tpms_temp->SetAutoStale(SM_STALE_HIGH);
  StandardMetrics.ms_v_tpms_pressure->SetAutoStale(SM_STALE_HIGH);
  MyCommandApp.UnregisterCommand("xts");
#ifdef CONFIG_OVMS_COMP_WEBSERVER
  MyWebServer.DeregisterPage("/bms/cellmon");
#endif
  }

void OvmsVehicleTeslaModelSX::Ticker1(uint32_t ticker)
  {
  if ((m_candata_timer > 0)&&(--m_candata_timer == 0))
    {
    // Car has gone to sleep
    ESP_LOGI(TAG,"Car has gone to sleep (CAN bus timeout)");
    StandardMetrics.ms_v_env_awake->SetValue(false);
    StandardMetrics.ms_v_env_on->SetValue(false);
    StandardMetrics.ms_v_env_footbrake->SetValue(0);
    StandardMetrics.ms_v_env_hvac->SetValue(false);
    StandardMetrics.ms_v_env_cabinfan->SetValue(0);
    StandardMetrics.ms_v_env_charging12v->SetValue(false);
    StandardMetrics.ms_v_charge_12v_current->SetValue(0);
    StandardMetrics.ms_v_charge_12v_power->SetValue(0);
    for (int k=0; k<3; k++)
      {
      m_ac_voltage[k] = 0;
      m_ac_current[k] = 0;
      }
    m_ac_limit = 0;
    m_charge_minutes = -1;
    }

  UpdateCharging();

  // The car is often awake while parked, so only count time in gear towards the idle alert
  if (!StandardMetrics.ms_v_env_on->AsBool() || StandardMetrics.ms_v_env_on->IsStale())
    {
    m_idle_ticker = 15 * 60;
    }
  }

// Charging, from the messages of the three chargers (one per phase), called once a second.
void OvmsVehicleTeslaModelSX::UpdateCharging()
  {
  if (!m_charger_seen) return;

  // The car has a time remaining whenever a cable is connected
  bool connected = (m_charge_minutes >= 0);
  StandardMetrics.ms_v_charge_pilot->SetValue(connected);
  StandardMetrics.ms_v_door_chargeport->SetValue(connected);

  // The limit includes the energy buffer, which the car doesn't show
  float limit = 0;
  if ((m_charge_limit > 0)&&(m_buffer > 0))
    {
    limit = roundf((m_charge_limit - m_buffer) * 100 / (100 - m_buffer));
    StandardMetrics.ms_v_charge_limit_soc->SetValue(limit);
    }

  float voltage = 0, current = 0, power = 0;
  int phases = 0;
  for (int k=0; k<3; k++)
    {
    if (m_ac_voltage[k] == 0) continue;
    phases++;
    voltage += m_ac_voltage[k];
    current += m_ac_current[k];
    power += m_ac_voltage[k] * m_ac_current[k] / 1000;
    }

  // Before it starts, the car briefly tests each charger. The current limit stays below 2A
  // until that is done, so use that rather than the current.
  bool ac = (phases > 0)&&(m_ac_limit >= 2);
  // DC charging doesn't use the chargers (battery current is negative when charging)
  bool dc = (phases == 0)&&(connected)&&(!StandardMetrics.ms_v_env_on->AsBool())
    &&(StandardMetrics.ms_v_bat_current->AsFloat() < -5);

  if (ac || dc)
    {
    if (ac)
      {
      voltage /= phases;
      current /= phases;
      }
    else
      {
      voltage = StandardMetrics.ms_v_bat_voltage->AsFloat();
      current = -StandardMetrics.ms_v_bat_current->AsFloat();
      power = voltage * current / 1000;
      }
    float charged = StandardMetrics.ms_v_bat_energy_recd_total->AsFloat();
    if (!StandardMetrics.ms_v_charge_inprogress->AsBool() || (m_charge_startkwh == 0))
      m_charge_startkwh = charged;
    m_charge_stopping = TS_CHARGE_STOP_DELAY;

    StandardMetrics.ms_v_charge_voltage->SetValue(voltage);
    StandardMetrics.ms_v_charge_current->SetValue(current);
    StandardMetrics.ms_v_charge_power->SetValue(power);
    StandardMetrics.ms_v_charge_climit->SetValue(ac ? m_ac_limit : 0);
    StandardMetrics.ms_v_charge_kwh->SetValue(charged - m_charge_startkwh);
    // The time is to the charge limit
    StandardMetrics.ms_v_charge_duration_soc->SetValue(connected ? m_charge_minutes : 0);
    StandardMetrics.ms_v_charge_duration_full->SetValue((connected && (limit >= 100)) ? m_charge_minutes : 0);
    StandardMetrics.ms_v_charge_mode->SetValue("standard");
    StandardMetrics.ms_v_charge_substate->SetValue("onrequest");
    StandardMetrics.ms_v_charge_state->SetValue("charging");
    StandardMetrics.ms_v_charge_inprogress->SetValue(true);
    return;
    }

  StandardMetrics.ms_v_charge_voltage->SetValue(0);
  StandardMetrics.ms_v_charge_current->SetValue(0);
  StandardMetrics.ms_v_charge_power->SetValue(0);
  StandardMetrics.ms_v_charge_climit->SetValue(0);
  StandardMetrics.ms_v_charge_duration_soc->SetValue(0);
  StandardMetrics.ms_v_charge_duration_full->SetValue(0);

  // Ignore short gaps
  if ((m_charge_stopping > 0)&&(--m_charge_stopping > 0)) return;

  if (StandardMetrics.ms_v_charge_inprogress->AsBool())
    {
    if ((limit > 0)&&(StandardMetrics.ms_v_bat_soc->AsFloat() >= limit - 1))
      {
      StandardMetrics.ms_v_charge_substate->SetValue("onrequest");
      StandardMetrics.ms_v_charge_state->SetValue("done");
      }
    else
      {
      // We can't tell why it stopped. But the cable can only be removed on request.
      StandardMetrics.ms_v_charge_substate->SetValue(connected ? "interrupted" : "onrequest");
      StandardMetrics.ms_v_charge_state->SetValue("stopped");
      }
    }
  StandardMetrics.ms_v_charge_inprogress->SetValue(false);
  }

// Sending this message on the powertrain bus wakes the car. It is not known to be used
// for anything else. Tested on a 2016 Model X.
OvmsVehicle::vehicle_command_t OvmsVehicleTeslaModelSX::CommandWakeup()
  {
  uint8_t data = 0;
  esp_err_t result = m_can1->WriteStandard(0x55f, 1, &data);
  return ((result == ESP_OK)||(result == ESP_QUEUED)) ? Success : Fail;
  }

void OvmsVehicleTeslaModelSX::CanActivity()
  {
  if (m_candata_timer < TS_CANDATA_TIMEOUT)
    {
    StandardMetrics.ms_v_env_awake->SetValue(true);
    }
  m_candata_timer = TS_CANDATA_TIMEOUT;
  }

// Vehicle type is TS or TX, followed by the two letter country code (if known).
// The VIN tells us which model it is. Until then, use the configured type.
void OvmsVehicleTeslaModelSX::UpdateType()
  {
  char model = 0;
  if (m_vin_parts & 1)
    model = m_vin[3];
  if ((model != 'S')&&(model != 'X'))
    model = (strcmp(VehicleType(),"TX") == 0) ? 'X' : 'S';

  m_type[0] = 'T';
  m_type[1] = model;
  m_type[2] = m_country[0];
  m_type[3] = m_country[1];
  m_type[4] = 0;
  StandardMetrics.ms_v_type->SetValue(m_type);
  }

// Message 0x382: BMS energy status, 11 bit fields in units of 0.1kWh.
// The car displays SOC after deducting the energy buffer, so calculate it that way.
// Some cars are reported to use 10 bit fields. Only accept the message if it agrees
// with the SOC in message 0x302, otherwise that message is used for SOC.
void OvmsVehicleTeslaModelSX::IncomingEnergy(const uint8_t* d)
  {
  float full      = (float)((((int)d[1]&0x07)<<8) + d[0]) / 10;
  float remaining = (float)((((int)d[2]&0x3f)<<5) + (d[1]>>3)) / 10;
  float buffer    = (float)((((int)d[7]&0x7f)<<1) + (d[6]>>7)) / 10;

  m_soc_from_energy = false;
  if ((m_soc_bms <= 0)||(full <= buffer)) return;
  if (fabsf((remaining * 100 / full) - m_soc_bms) > 3) return;

  float soc = (remaining - buffer) * 100 / (full - buffer);
  if (soc < 0) soc = 0;
  if (soc > 100) soc = 100;
  m_soc_from_energy = true;
  m_buffer = buffer * 100 / full;
  StandardMetrics.ms_v_bat_soc->SetValue(soc);
  StandardMetrics.ms_v_bat_capacity->SetValue(full - buffer);
  }

// Message 0x6f2: BMS brick voltages and module temperatures, four readings per message.
// d[0] is 0-23 for voltages, and 24-31 for temperatures. Packs with fewer bricks don't
// send all of these, so find the size of the pack from the readings we receive.
void OvmsVehicleTeslaModelSX::IncomingBms(const uint8_t* d)
  {
  int mux = d[0];
  if (mux > 31) return;

  int v[4];
  v[0] = (((int)d[2]&0x3f)<<8) + d[1];
  v[1] = (((int)d[4]&0x0f)<<10) + (((int)d[3])<<2) + (d[2]>>6);
  v[2] = (((int)d[6]&0x03)<<12) + (((int)d[5])<<4) + (d[4]>>4);
  v[3] = (((int)d[7])<<6) + (((int)d[6]>>2));

  if ((mux <= m_bms_lastmux)&&(m_bms_cycles < TS_BMS_SETTLE_CYCLES))
    m_bms_cycles++;
  m_bms_lastmux = mux;

  bool voltages = (mux < 24);
  int base = (voltages ? mux : mux-24) * 4;
  int &found = voltages ? m_bms_cells : m_bms_temps;
  for (int k=0; k<4; k++)
    {
    if ((v[k] != 0)&&(v[k] != 0x3fff)&&(base+k >= found))
      found = base+k+1;
    }

  if ((m_bms_cycles >= TS_BMS_SETTLE_CYCLES)&&(m_bms_cells > 0)&&(m_bms_temps > 0))
    {
    if (BmsCheckChangeCellArrangementVoltage(m_bms_cells))
      ESP_LOGI(TAG,"Battery pack has %d cell voltages",m_bms_cells);
    if (BmsCheckChangeCellArrangementTemperature(m_bms_temps))
      ESP_LOGI(TAG,"Battery pack has %d temperatures",m_bms_temps);
    }

  for (int k=0; k<4; k++)
    {
    if ((v[k] == 0)||(v[k] == 0x3fff)) continue;
    if (voltages)
      BmsSetCellVoltage(base+k, 0.000305 * v[k]);
    else
      BmsSetCellTemperature(base+k, 0.0122 * ((v[k] & 0x1FFF) - (v[k] & 0x2000)));
    }

  if ((!voltages)&&(StandardMetrics.ms_v_bat_pack_tavg->IsDefined()))
    StandardMetrics.ms_v_bat_temp->SetValue(StandardMetrics.ms_v_bat_pack_tavg->AsFloat());
  }

// Update a tyre metric from the wheels that have a reading, and keep the last known
// value for the others. If no wheel has a reading, mark the metric as stale.
static void UpdateTyres(OvmsMetricVector<float>* metric, const float* values, const bool* valid, metric_unit_t units)
  {
  // In the order the car sends them
  static const uint8_t wheels[4] =
    { MS_V_TPMS_IDX_FL, MS_V_TPMS_IDX_FR, MS_V_TPMS_IDX_RL, MS_V_TPMS_IDX_RR };

  if (valid[0] || valid[1] || valid[2] || valid[3])
    {
    metric->SetAutoStale(SM_STALE_HIGH);
    for (int k=0; k<4; k++)
      {
      if (valid[k]) metric->SetElemValue(wheels[k], values[k], units);
      }
    }
  else if (metric->IsDefined() && !metric->IsStale())
    {
    metric->SetModified(true);  // So that the servers send the change
    metric->SetAutoStale(0);    // Otherwise the timer overrides SetStale()
    metric->SetStale(true);
    }
  }

// Message 0x31f: TPMS tyre pressures + temperatures
// Note: Baolong TPMS in Model S does not specify which wheel is which, so
// the numbers may not correspond to the correct wheel
// (further work needs to be done with this)
void OvmsVehicleTeslaModelSX::IncomingTpms(const uint8_t* d)
  {
  float pressure[4], temp[4];
  bool pressure_valid[4], temp_valid[4];

  for (int k=0; k<4; k++)
    {
    uint8_t p = d[k*2];
    uint8_t t = d[k*2+1];
    // Temperature is 0, 0xfe or 0xff when there is no reading from the sensor
    temp_valid[k] = (t != 0)&&(t < 0xfe);
    // Zero pressure is a flat tyre if the sensor is working, otherwise no reading
    pressure_valid[k] = (p < 0xfe)&&((p != 0)||temp_valid[k]);
    temp[k] = (float)t - 40;
    pressure[k] = (float)p / 2.755;
    }

  UpdateTyres(StandardMetrics.ms_v_tpms_temp, temp, temp_valid, Celcius);
  UpdateTyres(StandardMetrics.ms_v_tpms_pressure, pressure, pressure_valid, PSI);
  }

void OvmsVehicleTeslaModelSX::IncomingFrameCan1(CAN_frame_t* p_frame)
  {
  // Tesla Model S/X CAN3: Powertrain

  uint8_t *d = p_frame->data.u8;

  CanActivity();

  switch (p_frame->MsgID)
    {
    case 0x102: // BMS current and voltage
      {
      float voltage = ((float)((int)d[1]<<8)+d[0])/100;
      // Don't update battery voltage too quickly (as it jumps around like crazy)
      if (StandardMetrics.ms_v_bat_voltage->Age() > 10)
        StandardMetrics.ms_v_bat_voltage->SetValue(voltage);
      // This arrives every 10ms, so update current and power once a second
      if (StandardMetrics.ms_v_bat_current->Age() > 0)
        {
        // The car sends discharge as negative, but OVMS uses positive
        float current = -(float)((int16_t)(((uint16_t)d[3]<<8) + d[2]))/10;
        StandardMetrics.ms_v_bat_current->SetValue(current);
        StandardMetrics.ms_v_bat_power->SetValue(voltage * current / 1000);
        }
      break;
      }
    case 0x116: // Gear selector (12V charging comes from 0x210: setting it here too makes it flip constantly)
      {
      // Brake pedal (the gear is 7 when this message has no data yet)
      if ((d[1]&0x70) != 0x70)
        StandardMetrics.ms_v_env_footbrake->SetValue((d[1] & 0x80) ? 100 : 0);
      switch ((d[1]&0x70)>>4)
        {
        case 1: // Park
          StandardMetrics.ms_v_env_gear->SetValue(0);
          StandardMetrics.ms_v_env_on->SetValue(false);
          StandardMetrics.ms_v_env_handbrake->SetValue(true);
          break;
        case 2: // Reverse
          StandardMetrics.ms_v_env_gear->SetValue(-1);
          StandardMetrics.ms_v_env_on->SetValue(true);
          StandardMetrics.ms_v_env_handbrake->SetValue(false);
          break;
        case 3: // Neutral
          StandardMetrics.ms_v_env_gear->SetValue(0);
          StandardMetrics.ms_v_env_on->SetValue(false);
          StandardMetrics.ms_v_env_handbrake->SetValue(false);
          break;
        case 4: // Drive
          StandardMetrics.ms_v_env_gear->SetValue(1);
          StandardMetrics.ms_v_env_on->SetValue(true);
          StandardMetrics.ms_v_env_handbrake->SetValue(false);
          break;
        default:
          break;
        }
      break;
      }
    case 0x210: // DC-DC converter
      {
      float current = (float)d[4];
      float voltage = (float)d[5]/10;
      StandardMetrics.ms_v_charge_12v_current->SetValue(current);
      StandardMetrics.ms_v_charge_12v_voltage->SetValue(voltage);
      StandardMetrics.ms_v_charge_12v_power->SetValue(current * voltage);
      StandardMetrics.ms_v_env_charging12v->SetValue(d[4] > 0);
      break;
      }
    case 0x2aa: // Climate control status
      {
      int fan = d[2]>>4; // Speed setting, 0 to 10
      if (fan > 10) fan = 10;
      StandardMetrics.ms_v_env_hvac->SetValue((d[3] & 0x10) == 0);
      StandardMetrics.ms_v_env_cabinfan->SetValue(fan * 10);
      StandardMetrics.ms_v_env_cabinsetpoint->SetValue((float)d[0] / 2);
      break;
      }
    case 0x358: // Lock status
      {
      // d[0] is 0x14 or 0x18 when locked, and 0x00 when unlocked
      StandardMetrics.ms_v_env_locked->SetValue((d[0] & 0x10) != 0);
      break;
      }
    case 0x3d2: // BMS lifetime energy counters, in Wh
      {
      uint32_t charged    = ((uint32_t)d[3]<<24) + ((uint32_t)d[2]<<16) + ((uint32_t)d[1]<<8) + d[0];
      uint32_t discharged = ((uint32_t)d[7]<<24) + ((uint32_t)d[6]<<16) + ((uint32_t)d[5]<<8) + d[4];
      StandardMetrics.ms_v_bat_energy_recd_total->SetValue((float)charged / 1000);
      StandardMetrics.ms_v_bat_energy_used_total->SetValue((float)discharged / 1000);
      break;
      }
    case 0x53a: // Climate control estimates (d[0] selects the page)
      {
      if (d[0] == 2)
        StandardMetrics.ms_v_env_cabintemp->SetValue((float)((((int)d[5]&0x07)<<8) + d[4])/10 - 40);
      break;
      }
    case 0x207: // Chargers: AC voltage and current
    case 0x209:
    case 0x20b:
      {
      int k = (p_frame->MsgID - 0x207) / 2;
      m_ac_voltage[k] = d[1];
      m_ac_current[k] = (float)((((int)d[6]&0x01)<<8) + d[5]) / 30;
      m_charger_seen = true;
      break;
      }
    case 0x237: // Charger current limit
      {
      m_ac_limit = (float)d[3] / 15;
      break;
      }
    case 0x2c8: // Charge limit (raw SOC, including the energy buffer)
      {
      int limit = (((int)d[2]&0x03)<<8) + d[1];
      m_charge_limit = (limit <= 1000) ? (float)limit / 10 : 0;
      break;
      }
    case 0x3a2: // Charge time remaining (0xfff when no cable is connected)
      {
      int minutes = (((int)d[1]&0x0f)<<8) + d[0];
      m_charge_minutes = (minutes == 0xfff) ? -1 : minutes;
      break;
      }
    case 0x222: // Charging related
      {
      m_charge_w = uint16_t(d[1]<<8)+d[0];
      break;
      }
    case 0x256: // Speed
      {
      StandardMetrics.ms_v_pos_speed->SetValue( (float)((((int)d[3]&0x0f)<<8) + (int)d[2])/10, (d[3]&0x80)?Kph:Mph );
      break;
      }
    case 0x28C: // Charging related (not sent by newer firmware, see UpdateCharging)
      {
      if (m_charger_seen) break;
      float charge_v = (float)(uint16_t(d[1]<<8) + d[0])/256;
      if ((charge_v != 0)&&(m_charge_w != 0))
        { // Charging
        StandardMetrics.ms_v_charge_current->SetValue((unsigned int)(m_charge_w/charge_v));
        StandardMetrics.ms_v_charge_voltage->SetValue((unsigned int)charge_v);
        StandardMetrics.ms_v_charge_pilot->SetValue(true);
        StandardMetrics.ms_v_charge_inprogress->SetValue(true);
        StandardMetrics.ms_v_door_chargeport->SetValue(true);
        StandardMetrics.ms_v_charge_mode->SetValue("standard");
        StandardMetrics.ms_v_charge_state->SetValue("charging");
        StandardMetrics.ms_v_charge_substate->SetValue("onrequest");
        StandardMetrics.ms_v_charge_climit->SetValue((unsigned int)(m_charge_w/charge_v));
        }
      else
        { // Not charging
        StandardMetrics.ms_v_charge_current->SetValue(0);
        StandardMetrics.ms_v_charge_voltage->SetValue(0);
        StandardMetrics.ms_v_charge_pilot->SetValue(false);
        StandardMetrics.ms_v_charge_inprogress->SetValue(false);
        StandardMetrics.ms_v_door_chargeport->SetValue(false);
        StandardMetrics.ms_v_charge_mode->SetValue("standard");
        StandardMetrics.ms_v_charge_state->SetValue("done");
        StandardMetrics.ms_v_charge_substate->SetValue("onrequest");
        StandardMetrics.ms_v_charge_climit->SetValue(0);
        }
      break;
      }
    case 0x302: // SOC
      {
      m_soc_bms = (float)(((int)d[1]>>2) + (((int)d[2] & 0x0f)<<6))/10;
      if (!m_soc_from_energy)
        StandardMetrics.ms_v_bat_soc->SetValue(m_soc_bms);
      break;
      }
    case 0x382: // BMS energy status
      {
      IncomingEnergy(d);
      break;
      }
    case 0x306: // Temperatures
      {
      StandardMetrics.ms_v_inv_temp->SetValue((int)d[1]-40);
      StandardMetrics.ms_v_mot_temp->SetValue((int)d[2]-40);
      break;
      }
    case 0x33a: // Ambient temperature (0xff is not available)
      {
      // As shown by the car. 0x208 on CAN6 has the sensor itself, which reads high when parked.
      if (d[4] != 0xff)
        StandardMetrics.ms_v_env_temp->SetValue((float)d[4] / 2 - 40);
      break;
      }
    case 0x338: // MCU_range
      {
      StandardMetrics.ms_v_bat_range_est->SetValue(((uint32_t)d[3]<<8)+d[2],Miles);
      StandardMetrics.ms_v_bat_range_ideal->SetValue(((uint32_t)d[1]<<8)+d[0],Miles);
      break;
      }
    case 0x398: // Country
      {
      m_country[0] = d[0];
      m_country[1] = d[1];
      UpdateType();
      break;
      }
    case 0x508: // VIN
      {
      switch(d[0])
        {
        case 0:
          memcpy(m_vin,d+1,7);
          m_vin_parts |= 1;
          UpdateType();
          break;
        case 1:
          memcpy(m_vin+7,d+1,7);
          m_vin_parts |= 2;
          break;
        case 2:
          memcpy(m_vin+14,d+1,3);
          m_vin[17] = 0;
          m_vin_parts |= 4;
          break;
        }
      if (m_vin_parts == 7)
        StandardMetrics.ms_v_vin->SetValue(m_vin);
      break;
      }
    case 0x5d8: // Odometer (same as 0x562, and matches the dashboard)
      {
      StandardMetrics.ms_v_pos_odometer->SetValue((float)(((uint32_t)d[3]<<24)
                                                + ((uint32_t)d[2]<<16)
                                                + ((uint32_t)d[1]<<8)
                                                + d[0])/1000, Miles);
      break;
      }
    case 0x6f2: // BMS brick voltage and module temperatures
      {
      IncomingBms(d);
      break;
      }
    default:
      break;
    }
  }

void OvmsVehicleTeslaModelSX::IncomingFrameCan2(CAN_frame_t* p_frame)
  {
  // Tesla Model S/X CAN6: Chassis

  uint8_t *d = p_frame->data.u8;
  uint8_t b;

  CanActivity();

  switch (p_frame->MsgID)
    {
    case 0x2f8: // MCU GPS speed/heading
      StandardMetrics.ms_v_pos_gpshdop->SetValue((float)d[0] / 10);
      StandardMetrics.ms_v_pos_direction->SetValue((float)(((uint32_t)d[2]<<8)+d[1])/128.0);
      StandardMetrics.ms_v_pos_gpsspeed->SetValue((float)(((uint32_t)d[4]<<8)+d[3])/256.0,Kph);
      StandardMetrics.ms_v_pos_gpslock->SetValue(d[0] < 255);
      if (d[0] < 255)
        {
        StandardMetrics.ms_v_pos_gpssq->SetValue(100); // todo: derive from HDOP
        StandardMetrics.ms_v_pos_gpsmode->SetValue("TESLA");
        }
      break;
    case 0x318: // GWT CAR state
      b = d[5]>>6;            if (b<2) StandardMetrics.ms_v_door_trunk->SetValue(b);
      b = (d[1] >> 4) & 0x03; if (b<2) StandardMetrics.ms_v_door_fr->SetValue(b);
      b = (d[1] >> 6);        if (b<2) StandardMetrics.ms_v_door_fl->SetValue(b);
      b = (d[2] >> 6);        if (b<2) StandardMetrics.ms_v_door_rr->SetValue(b);
      b = (d[3] >> 5) & 0x03; if (b<2) StandardMetrics.ms_v_door_rl->SetValue(b);
      b = (d[6] >> 2) & 0x03; if (b<2) StandardMetrics.ms_v_door_hood->SetValue(b);
      break;
    case 0x3d8: // MCU GPS latitude / longitude
      {
      // Signed: latitude is 28 bits, and longitude is the next 29 bits
      uint32_t lat = ((uint32_t)(d[3]&0x0f) << 24) + ((uint32_t)d[2] << 16)
                   + ((uint32_t)d[1] << 8) + d[0];
      uint32_t lon = ((uint32_t)(d[7]&0x01) << 28) + ((uint32_t)d[6] << 20)
                   + ((uint32_t)d[5] << 12) + ((uint32_t)d[4] << 4) + (d[3] >> 4);
      StandardMetrics.ms_v_pos_latitude->SetValue((double)((int32_t)(lat << 4) >> 4) / 1000000.0);
      StandardMetrics.ms_v_pos_longitude->SetValue((double)((int32_t)(lon << 3) >> 3) / 1000000.0);
      StandardMetrics.ms_v_pos_gpstime->SetValue(time(NULL));
      break;
      }
    case 0x31f: // TPMS tyre pressures + temperatures
      {
      IncomingTpms(d);
      break;
      }
#ifdef CONFIG_OVMS_COMP_TPMS
    case 0x65f: // TPMS Baolong ECU response
      {
      if (m_tpms_cmd == Reading)
        {
        if ((d[0]==0x10)&&(d[1]==0x13)&&(d[2]==0x62)&&(d[3]==0xf0)&&(d[4]==0x90))
          {
          // First frame response
          m_tpms_data[0] = d[5];
          m_tpms_data[1] = d[6];
          m_tpms_data[2] = d[7];
          m_tpms_pos = 3;
          }
        else if (d[0]==0x21)
          {
          // Second frame response
          for (int k=1;(k<8)&&(m_tpms_pos < sizeof(m_tpms_data));k++)
            { m_tpms_data[m_tpms_pos++] = d[k]; }
          }
        else if (d[0]==0x22)
          {
          // Third (last) frame response
          for (int k=1;(k<7)&&(m_tpms_pos < sizeof(m_tpms_data));k++)
            { m_tpms_data[m_tpms_pos++] = d[k]; }
          m_tpms_cmd = DoneReading;
          m_tpms_pos = 0;
          }
        }
      else if (m_tpms_cmd == Writing)
        {
        if ((m_tpms_pos==-30)&&(d[0]==0x06)&&(d[1]==0x50)&&(d[2]==0x03))
          {
          // Confirmation of UDS Diagnostic Session Control
          m_tpms_pos = -21;
          }
        else if ((m_tpms_pos==-20)&&(d[0]==0x04)&&(d[1]==0x67)&&(d[2]==0x01))
          {
          m_tpms_uds_seed = ((uint16_t)d[3]<<8) + d[4];
          m_tpms_pos = -11;
          }
        else if ((m_tpms_pos==-10)&&(d[0]==0x02)&&(d[1]==0x67)&&(d[2]==0x02))
          {
          // Successful UDS security access
          m_tpms_pos = -1;
          }
        else if ((m_tpms_pos==0)&&(d[0]==0x30)&&(d[1]==0x03)&&(d[2]==0x14))
          {
          // Confirmation (from ECU) to start transmission
          m_tpms_pos = 3;
          }
        else if ((m_tpms_pos==100)&&(d[0]==0x03)&&(d[1]==0x6e)&&(d[2]==0xf0)&&(d[3]==0x90))
          {
          // Write is complete and successful
          m_tpms_cmd = DoneWriting;
          m_tpms_pos = 0;
          }
        }
      break;
      }
#endif // #ifdef CONFIG_OVMS_COMP_TPMS
    default:
      break;
    }
  }

void OvmsVehicleTeslaModelSX::IncomingFrameCan3(CAN_frame_t* p_frame)
  {
  // Tesla Model S/X CAN4: Body Fault-Tolerant (OVT1 cable)
  }

void OvmsVehicleTeslaModelSX::Notify12vCritical()
  { // Not supported on Model S
  }

void OvmsVehicleTeslaModelSX::Notify12vRecovered()
  { // Not supported on Model S
  }

void OvmsVehicleTeslaModelSX::NotifyBmsAlerts()
  { // Not supported on Model S
  }

#ifdef CONFIG_OVMS_COMP_TPMS

bool OvmsVehicleTeslaModelSX::TPMSRead(std::vector<uint32_t> *tpms)
  {
  CAN_frame_t frame;
  memset(&frame,0,sizeof(frame));

  m_tpms_pos = 0;
  m_tpms_cmd = Reading;

  frame.origin = m_can2;
  frame.FIR.U = 0;
  frame.FIR.B.DLC = 8;
  frame.FIR.B.FF = CAN_frame_std;
  frame.MsgID = 0x64f;     // TPMS ECU
  frame.data.u8[0] = 0x03; // 3 bytes
  frame.data.u8[1] = 0x22; // Extended read
  frame.data.u8[2] = 0xf0; // PID
  frame.data.u8[3] = 0x90; // PID
  frame.data.u8[4] = 0x55;
  frame.data.u8[5] = 0x55;
  frame.data.u8[6] = 0x55;
  frame.data.u8[7] = 0x55;
  m_can2->Write(&frame);

  for (int k=0; k<20; k++)
    {
    vTaskDelay(pdMS_TO_TICKS(100)); // Delay 100ms
    if (m_tpms_cmd != Reading) break;
    if (m_tpms_pos == 3)
      {
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x30; // Continue read
      frame.data.u8[1] = 0x03; // Continue read
      frame.data.u8[2] = 0x0a; // 10ms interval
      frame.data.u8[3] = 0x00;
      frame.data.u8[4] = 0x00;
      frame.data.u8[5] = 0x00;
      frame.data.u8[6] = 0x00;
      frame.data.u8[7] = 0x00;
      m_can2->Write(&frame);
      }
    }

  if (m_tpms_cmd == DoneReading)
    {
    for (int k=0;k<4;k++)
      {
      int offset = (k*4);
      uint32_t id = ((uint32_t)m_tpms_data[offset] << 24) +
                    ((uint32_t)m_tpms_data[offset+1] << 16) +
                    ((uint32_t)m_tpms_data[offset+2] << 8) +
                    ((uint32_t)m_tpms_data[offset+3]);
      ESP_LOGD(TAG,"TPMS read ID %08" PRIx32,id);
      tpms->push_back( id );
      }
    return true;
    }

  ESP_LOGE(TAG,"TPMS read timed out");
  return false;
  }

bool OvmsVehicleTeslaModelSX::TPMSWrite(std::vector<uint32_t> &tpms)
  {
  CAN_frame_t frame;

  if (tpms.size() != 4)
    {
    ESP_LOGE(TAG,"Tesla Model S only supports TPMS sets with 4 IDs");
    return false;
    }

  m_tpms_cmd = Idle;
  m_tpms_pos = 0;
  for(uint32_t id : tpms)
    {
    ESP_LOGD(TAG,"TPMS write ID %08" PRIx32,id);
    m_tpms_data[m_tpms_pos++] = (id>>24) & 0xff;
    m_tpms_data[m_tpms_pos++] = (id>>16) & 0xff;
    m_tpms_data[m_tpms_pos++] = (id>>8) & 0xff;
    m_tpms_data[m_tpms_pos++] = id & 0xff;
    }

  memset(&frame,0,sizeof(frame));
  frame.origin = m_can2;
  frame.FIR.U = 0;
  frame.FIR.B.DLC = 8;
  frame.FIR.B.FF = CAN_frame_std;
  frame.MsgID = 0x64f;     // TPMS ECU
  frame.data.u8[0] = 0x02; // 2 bytes
  frame.data.u8[1] = 0x10; // UDS Diagnostic Session Control
  frame.data.u8[2] = 0x03; // Type 3
  m_can2->Write(&frame);

  m_tpms_pos = -30;
  m_tpms_cmd = Writing;

  for (int k=0; k<20; k++)
    {
    vTaskDelay(pdMS_TO_TICKS(100)); // Delay 100ms
    if (m_tpms_cmd != Writing) break;
    if (m_tpms_pos == -21)
      {
      // Write the UDS Security Access seed request
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x02; // 2 bytes
      frame.data.u8[1] = 0x27; // UDS Security Access
      frame.data.u8[2] = 0x01; // Type 1 Seed Request
      m_can2->Write(&frame);
      m_tpms_pos = -20;
      }
    else if (m_tpms_pos == -11)
      {
      // Calculate the UDS Security Access response and send
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x04; // 4 bytes
      frame.data.u8[1] = 0x27; // UDS Security Access
      frame.data.u8[2] = 0x02; // Type 2 Seed Response
      frame.data.u8[3] = (m_tpms_uds_seed >> 8) | 0b01010010;
      frame.data.u8[4] = (m_tpms_uds_seed & 0xff) & 0b01110010;
      m_can2->Write(&frame);
      m_tpms_pos = -10;
      }
    else if (m_tpms_pos == -1)
      {
      // Write the first frame
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x10; // Extended write
      frame.data.u8[1] = 0x13; // Length
      frame.data.u8[2] = 0x2e; // Extended write
      frame.data.u8[3] = 0xf0; // PID
      frame.data.u8[4] = 0x90; // PID
      frame.data.u8[5] = m_tpms_data[0];
      frame.data.u8[6] = m_tpms_data[1];
      frame.data.u8[7] = m_tpms_data[2];
      m_can2->Write(&frame);
      m_tpms_pos = 0;
      }
    else if (m_tpms_pos == 3)
      {
      // Write the second frame
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x21; // Second frame
      frame.data.u8[1] = m_tpms_data[3];
      frame.data.u8[2] = m_tpms_data[4];
      frame.data.u8[3] = m_tpms_data[5];
      frame.data.u8[4] = m_tpms_data[6];
      frame.data.u8[5] = m_tpms_data[7];
      frame.data.u8[6] = m_tpms_data[8];
      frame.data.u8[7] = m_tpms_data[9];
      m_tpms_pos = 10;
      m_can2->Write(&frame);
      }
    else if (m_tpms_pos == 10)
      {
      // Write the third frame
      memset(&frame,0,sizeof(frame));
      frame.origin = m_can2;
      frame.FIR.U = 0;
      frame.FIR.B.DLC = 8;
      frame.FIR.B.FF = CAN_frame_std;
      frame.MsgID = 0x64f;     // TPMS ECU
      frame.data.u8[0] = 0x22; // third frame
      frame.data.u8[1] = m_tpms_data[10];
      frame.data.u8[2] = m_tpms_data[11];
      frame.data.u8[3] = m_tpms_data[12];
      frame.data.u8[4] = m_tpms_data[13];
      frame.data.u8[5] = m_tpms_data[14];
      frame.data.u8[6] = m_tpms_data[15];
      frame.data.u8[7] = 0x00; // Padding
      m_tpms_pos = 100;
      m_can2->Write(&frame);
      }
    }

  if (m_tpms_cmd == DoneWriting)
    {
    return true;
    }

  ESP_LOGE(TAG,"TPMS write timed out");

  return false;
  }

#endif // #ifdef CONFIG_OVMS_COMP_TPMS

class OvmsVehicleTeslaModelSXInit
  {
  public: OvmsVehicleTeslaModelSXInit();
} MyOvmsVehicleTeslaModelSXInit  __attribute__ ((init_priority (9000)));

OvmsVehicleTeslaModelSXInit::OvmsVehicleTeslaModelSXInit()
  {
  ESP_LOGI(TAG, "Registering Vehicle: Tesla Model S and X (9000)");
  MyVehicleFactory.RegisterVehicle<OvmsVehicleTeslaModelSX>("TS","Tesla Model S");
  MyVehicleFactory.RegisterVehicle<OvmsVehicleTeslaModelSX>("TX","Tesla Model X");
  }
