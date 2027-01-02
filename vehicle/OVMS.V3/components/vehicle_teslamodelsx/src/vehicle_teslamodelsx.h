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

#ifndef __VEHICLE_TESLAMODELSX_H__
#define __VEHICLE_TESLAMODELSX_H__

#include "vehicle.h"
#include "ovms_metrics.h"

using namespace std;

#define TS_CANDATA_TIMEOUT 10
#define TS_CHARGE_STOP_DELAY 5    // Seconds without charging before we report a stop
#define TS_BMS_SETTLE_CYCLES 5    // BMS cycles to observe before sizing the pack

class OvmsVehicleTeslaModelSX: public OvmsVehicle
  {
  public:
    OvmsVehicleTeslaModelSX();
    ~OvmsVehicleTeslaModelSX();

  public:
    void IncomingFrameCan1(CAN_frame_t* p_frame) override;
    void IncomingFrameCan2(CAN_frame_t* p_frame) override;
    void IncomingFrameCan3(CAN_frame_t* p_frame) override;

  protected:
    void Ticker1(uint32_t ticker) override;
    void Notify12vCritical() override;
    void Notify12vRecovered() override;
    void NotifyBmsAlerts() override;

  public:
    vehicle_command_t CommandWakeup() override;

  protected:
    void CanActivity();
    void UpdateCharging();
    void UpdateType();
    void IncomingEnergy(const uint8_t* d);
    void IncomingBms(const uint8_t* d);
    void IncomingTpms(const uint8_t* d);

#ifdef CONFIG_OVMS_COMP_TPMS
  public:
    bool TPMSRead(std::vector<uint32_t> *tpms) override;
    bool TPMSWrite(std::vector<uint32_t> &tpms) override;

  protected:
    typedef enum
      {
      Idle = 0,
      Reading,
      DoneReading,
      ReadFailed,
      Writing,
      DoneWriting,
      Writefailed
    } tpms_command_t;
    tpms_command_t m_tpms_cmd;
    uint8_t m_tpms_data[16];
    int m_tpms_pos;
    uint16_t m_tpms_uds_seed;
#endif // #ifdef CONFIG_OVMS_COMP_TPMS

  protected:
    char m_vin[18];
    uint8_t m_vin_parts;          // Bitmask of the VIN parts received
    char m_type[5];
    char m_country[2];
    uint16_t m_charge_w;
    bool m_charger_seen;          // True if the car sends the charger messages
    float m_ac_voltage[3];        // Per charger [V]
    float m_ac_current[3];        // Per charger [A]
    float m_ac_limit;             // Current limit per phase [A]
    int m_charge_minutes;         // Time remaining, -1 if no cable is connected
    float m_charge_limit;         // Charge limit [%], including the energy buffer
    float m_buffer;               // Energy buffer [%]
    int m_charge_stopping;
    float m_charge_startkwh;
    bool m_soc_from_energy;       // True if SOC is derived from message 0x382
    float m_soc_bms;              // SOC [%] from message 0x302
    int m_bms_lastmux;
    int m_bms_cycles;
    int m_bms_cells;              // Cell voltages found so far
    int m_bms_temps;              // Temperatures found so far
    unsigned int m_candata_timer;
  };

#endif //#ifndef __VEHICLE_TESLAMODELSX_H__
