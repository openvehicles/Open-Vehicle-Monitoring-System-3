/*
 ;    Project:       Open Vehicle Monitor System
 ;    Date:          1th October 2018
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
 ; DTC tables extracted from smart EQ (453).
 */

static const char *TAG = "v-smarteq";

#include "vehicle_smarteq.h"
#include <algorithm>
#include <cctype>
#include <strings.h>

namespace {

struct DtcEntry {
  uint16_t id;
  const char* text;
};

struct DtcFailureEntry {
  uint8_t ftb;
  const char* text;
};

struct DtcEcuDef {
  const char* key;
  const char* alias;
  const char* name;
  uint16_t txid;
  uint16_t rxid;
  uint8_t mask;
  const DtcEntry* dtcs;
  size_t dtc_count;
};

struct ParsedDtc {
  uint16_t dev_id;
  uint8_t ftb;
  uint8_t status;
  const char* dev_text;
  const char* ftb_text;
};

static const DtcFailureEntry kDtcFailureTypes[] = {
  { 0x00, "Device and failure type OBD coding" },
  { 0x01, "General Electrical Failure" },
  { 0x02, "General signal failure" },
  { 0x03, "FM / PWM Failures" },
  { 0x04, "System Internal Failures" },
  { 0x05, "System Programming Failures" },
  { 0x06, "Algorithm Based Failures" },
  { 0x07, "Mechanical Failures" },
  { 0x08, "Bus Signal / Message Failures" },
  { 0x09, "Component Failures" },
  { 0x0A, "Not compatible" },
  { 0x0F, "Vehicle manufacturer / System supplier specific" },
  { 0x11, "circuit short to ground" },
  { 0x12, "circuit short to battery" },
  { 0x13, "circuit open" },
  { 0x14, "circuit short to ground or open" },
  { 0x15, "circuit short to battery or open" },
  { 0x16, "circuit voltage below threshold" },
  { 0x17, "circuit voltage above threshold" },
  { 0x18, "circuit current below threshold" },
  { 0x19, "circuit current above threshold" },
  { 0x1A, "circuit resistance below threshold" },
  { 0x1B, "circuit resistance above threshold" },
  { 0x1C, "circuit voltage out of range" },
  { 0x1D, "circuit current out of range" },
  { 0x1E, "circuit resistance out of range" },
  { 0x1F, "circuit intermittent" },
  { 0x20, "test" },
  { 0x21, "signal amplitude < minimum" },
  { 0x22, "signal amplitude > maximum" },
  { 0x23, "signal stuck low" },
  { 0x24, "signal stuck high" },
  { 0x25, "signal shape / waveform failure" },
  { 0x26, "signal rate of change below threshold" },
  { 0x27, "signal rate of change above threshold" },
  { 0x28, "signal bias level out of range / zero adjustment failure" },
  { 0x29, "signal signal invalid" },
  { 0x2F, "signal erratic" },
  { 0x31, "no signal" },
  { 0x32, "signal low time < minimum" },
  { 0x33, "signal low time > maximum" },
  { 0x34, "signal high time < minimum" },
  { 0x35, "signal high time > maximum" },
  { 0x36, "signal frequency too low" },
  { 0x37, "signal frequency too high" },
  { 0x38, "signal frequency incorrect" },
  { 0x39, "incorrect has too few pulses" },
  { 0x3A, "incorrect has too many pulses" },
  { 0x41, "general checksum failure" },
  { 0x42, "general memory failure" },
  { 0x43, "special memory failure" },
  { 0x44, "data memory failure" },
  { 0x45, "program memory failure" },
  { 0x46, "calibration / parameter memory failure" },
  { 0x47, "watchdog / safety uC failure" },
  { 0x48, "supervision software failure" },
  { 0x49, "internal electronic failure" },
  { 0x4A, "incorrect component installed" },
  { 0x4B, "over temperature" },
  { 0x51, "not programmed" },
  { 0x52, "not activated" },
  { 0x53, "deactivated" },
  { 0x54, "missing calibration" },
  { 0x55, "not configured" },
  { 0x61, "signal calculation failure" },
  { 0x62, "signal compare failure" },
  { 0x63, "circuit / component protection time-out" },
  { 0x64, "signal plausibility failure" },
  { 0x65, "signal has too few transitions / events" },
  { 0x66, "signal has too many transitions / events" },
  { 0x67, "signal incorrect after event" },
  { 0x68, "event information" },
  { 0x71, "actuator stuck" },
  { 0x72, "actuator stuck open" },
  { 0x73, "actuator stuck closed" },
  { 0x74, "actuator slipping" },
  { 0x75, "emergency position not reachable" },
  { 0x76, "wrong mounting position" },
  { 0x77, "commanded position not reachable" },
  { 0x78, "alignment or adjustment incorrect" },
  { 0x79, "mechanical linkage failure" },
  { 0x7A, "fluid leak or seal failure" },
  { 0x7B, "low fluid level" },
  { 0x81, "invalid serial data received" },
  { 0x82, "alive / sequence counter incorrect / not updated" },
  { 0x83, "value of signal protection calculation incorrect" },
  { 0x84, "signal below allowable range" },
  { 0x85, "signal above allowable range" },
  { 0x86, "signal invalid" },
  { 0x87, "missing message" },
  { 0x88, "bus off" },
  { 0x8F, "erratic" },
  { 0x91, "parametric" },
  { 0x92, "performance or incorrect operation" },
  { 0x93, "no operation" },
  { 0x94, "unexpected operation" },
  { 0x95, "incorrect assembly" },
  { 0x96, "component internal failure" },
  { 0x97, "Component or system operation obstructed or blocked" },
  { 0x98, "component or system over temperature" },
  { 0xF1, "Safety Case 1" },
  { 0xF2, "Safety Case 2" },
  { 0xF3, "Multiple Failure" },
  { 0xF4, "Temperature too Low" },
  { 0xF5, "Negative Loop Error" },
  { 0xF6, "Positive Loop Error" },
  { 0xF7, "Initialisation not valid" },
  { 0xF8, "Overspeed" },
  { 0xF9, "Limp Home" },
  { 0xFA, "Specific Supplier" },
  { 0xFB, "-" },
  { 0xFC, "--" },
  { 0xFD, "Drift low" },
  { 0xFE, "Drift high" },
};

static const DtcEntry kDtcTable_BMS[] = {
  { 0x0562, "D1378" },
  { 0x0563, "D1379" },
  { 0x0600, "D1536" },
  { 0x0604, "D1540" },
  { 0x0605, "D1541" },
  { 0x0606, "D1542" },
  { 0x0607, "D1543" },
  { 0x064A, "D1610" },
  { 0x06B1, "D1713" },
  { 0x06B2, "D1714" },
  { 0x06B8, "D1720" },
  { 0x0A0A, "D2570" },
  { 0x0A0B, "D2571" },
  { 0x0A0C, "D2572" },
  { 0x0A0D, "D2573" },
  { 0x0A1F, "D2591" },
  { 0x0A63, "D2659" },
  { 0x0A7E, "D2686" },
  { 0x0A95, "D2709" },
  { 0x0A9B, "D2715" },
  { 0x0A9C, "D2716" },
  { 0x0A9D, "D2717" },
  { 0x0A9E, "D2718" },
  { 0x0AA6, "D2726" },
  { 0x0AA7, "D2727" },
  { 0x0ABB, "D2747" },
  { 0x0ABF, "D2751" },
  { 0x0AC0, "D2752" },
  { 0x0AC1, "D2753" },
  { 0x0AC2, "D2754" },
  { 0x0ADB, "D2779" },
  { 0x0B15, "D2837" },
  { 0x0B17, "D2839" },
  { 0x0B3B, "D2875" },
  { 0x0B3F, "D2879" },
  { 0x0B44, "D2884" },
  { 0x0C44, "D3140" },
  { 0x0C45, "D3141" },
  { 0x0CA6, "D3238" },
  { 0x0CA7, "D3239" },
  { 0x0CD7, "D3287" },
  { 0x0CD8, "D3288" },
  { 0x0DE6, "D3558" },
  { 0x0DE7, "D3559" },
  { 0x0E2D, "D3629" },
  { 0x0E74, "D3700" },
  { 0x1D27, "D7463" },
  { 0x1D28, "D7464" },
  { 0x1D78, "D7544" },
  { 0x2C85, "D11397" },
  { 0x2C86, "D11398" },
  { 0x2C87, "D11399" },
  { 0x2C88, "D11400" },
  { 0x2C8A, "D11402" },
  { 0x2C92, "D11410" },
  { 0x2C94, "D11412" },
  { 0x2C95, "D11413" },
  { 0xF001, "D61441" },
  { 0xF017, "D61463" },
  { 0xF511, "D62737" },
};

static const DtcEntry kDtcTable_EVC[] = {
  { 0x0010, "Stop Light relay command" },
  { 0x0011, "Reverse Light relay command" },
  { 0x0020, "Vacuum Sensor pressure" },
  { 0x0021, "Vacuum Sensor pressure 2" },
  { 0x0022, "Mastervac brake assistance system" },
  { 0x0023, "Brake assistance Vacuum Pump" },
  { 0x0024, "Electric vacuum pump" },
  { 0x0026, "Mastervac control unit" },
  { 0x0027, "Mastervac sensor power supply" },
  { 0x0060, "Door switch" },
  { 0x0062, "Door plug status" },
  { 0x0063, "Door plug command" },
  { 0x0070, "Shift Lock electrical control circuit" },
  { 0x0071, "Gear lever" },
  { 0x0072, "Gear lever sensor - track 1" },
  { 0x0073, "Gear lever sensor - track 2" },
  { 0x0074, "Gear lever Park position mismatch between CMF info and lever info received on CAN" },
  { 0x0080, "Charge spot" },
  { 0x0081, "Charge plug trigger" },
  { 0x0090, "Eco mode switch" },
  { 0x0101, "Thermistor Heater 1" },
  { 0x0102, "Thermistor Heater 2" },
  { 0x0103, "Thermistor Heater 3" },
  { 0x0104, "Thermistor Heater 4" },
  { 0x0105, "Passenger compartment Thermistor" },
  { 0x0106, "Heat water temperature sensor" },
  { 0x0120, "Heater electrical command circuit" },
  { 0x0121, "Heater request relay electrical command circuit" },
  { 0x0130, "Blower (pulser) relay power control circuit" },
  { 0x0140, "Feedback Heater Water pump of passenger compartment" },
  { 0x0141, "Heater Water pump of passenger compartment" },
  { 0x0150, "High Voltage Supply of the Air Conditioning - Side Compressor" },
  { 0x0151, "Low Voltage Supply of the Air Conditioning - Side Computer" },
  { 0x0152, "Computer of Air Conditioning" },
  { 0x0153, "Inverter of the Air Conditioning" },
  { 0x0154, "Electric motor of air conditioning" },
  { 0x0156, "Evaporator sensor for AC" },
  { 0x0160, "Heater Led control circuit" },
  { 0x0161, "Self preconditioning relay" },
  { 0x0170, "Blower (pulser) power supply relay" },
  { 0x0171, "Cooling Fan Motor" },
  { 0x0180, "Battery Conditioning system (AC, PTC)" },
  { 0x0181, "Battery PTC/heater (CTP/THP) relay 1" },
  { 0x0182, "Battery PTC/heater (CTP/THP) relay 2" },
  { 0x0183, "Battery PTC/heater (CTP/THP) relay 3" },
  { 0x0184, "Battery HVAC relay electrovalve 1" },
  { 0x0185, "Battery HVAC relay electrovalve 2" },
  { 0x0186, "Battery HVAC fan out (command)" },
  { 0x0187, "Battery HVAC temperature sensor" },
  { 0x0188, "Battery blower rotation speed feedback line" },
  { 0x0225, "Accelerator Pedal Position Sensor - Track 1" },
  { 0x0226, "Accelerator Pedal Position Sensor" },
  { 0x0301, "Underhood switch module (USM)" },
  { 0x0302, "Air conditioned system" },
  { 0x0303, "EVC" },
  { 0x0304, "Power electronic block" },
  { 0x0305, "Lithium Battery Controller" },
  { 0x0306, "Battery Charger Block" },
  { 0x0307, "Power electronic block data" },
  { 0x0308, "Lithium battery (redundant diagnosis)" },
  { 0x030A, "Inverter (for charge function)" },
  { 0x0404, "14V static converter in fault (from CAN)" },
  { 0x0405, "14V static converter" },
  { 0x0406, "EM inverter in fault (from CAN)" },
  { 0x0407, "DCDC C class fault" },
  { 0x0411, "Battery Charger Block in fault (from CAN)" },
  { 0x0412, "Battery Charger Block - High Voltage Side (from CAN)" },
  { 0x0413, "Main Voltage Supply of the Battery Charger Block (from CAN)" },
  { 0x0414, "High voltage network" },
  { 0x0415, "Power electronic block (safety level 2 detection)" },
  { 0x0420, "LBC in fault (from CAN)" },
  { 0x042F, "JB interlocks" },
  { 0x0430, "Comfort Interlock" },
  { 0x0431, "Charge Interlock" },
  { 0x0432, "Power train interlocks" },
  { 0x0433, "Comfort or Passenger compartment Thermistor Interlock" },
  { 0x0434, "Comfort or Air conditioning Interlock" },
  { 0x0435, "Interlock Sensor" },
  { 0x043F, "Interlock supervision" },
  { 0x0440, "Electric Insulation" },
  { 0x0441, "Insulation Sensor" },
  { 0x0442, "Insulation motor" },
  { 0x0443, "Insulation A/C" },
  { 0x0450, "Powerlatch Main relay operating" },
  { 0x0460, "Engine Coolant Temperature Sensor" },
  { 0x0461, "Cooling valve 1 control circuit" },
  { 0x0462, "Feedback driving mode water pump" },
  { 0x0463, "Driving mode water pump" },
  { 0x0464, "Feedback charge mode water pump" },
  { 0x0465, "Charge mode water pump" },
  { 0x0467, "Heat pump (PAC) box" },
  { 0x0468, "Peltier fan request electrical command circuit" },
  { 0x0469, "Peltier external fan" },
  { 0x046A, "Peltier internal fan" },
  { 0x046B, "Feedback of Peltier external fan" },
  { 0x046C, "Feedback of Peltier internal fan" },
  { 0x046D, "Peltier request relay electrical command circuit" },
  { 0x046E, "Peltier Temperature" },
  { 0x0470, "HV voltage sensor" },
  { 0x0471, "HV Battery" },
  { 0x0472, "Cooling valve 2 control circuit" },
  { 0x0473, "AC - Heat pump circuit temperature sensor 1 (managed by PAC system)" },
  { 0x0474, "AC - Heat pump circuit temperature sensor 2 (managed by PAC system)" },
  { 0x0475, "AC - Heat pump circuit Valve 1 (managed by PAC system)" },
  { 0x0476, "AC - Heat pump circuit Valve 2 (managed by PAC system)" },
  { 0x047E, "Peltier Cells" },
  { 0x0480, "Battery high voltage power relay A" },
  { 0x0481, "Battery high voltage power relay P2" },
  { 0x0482, "Battery high voltage power relay P1" },
  { 0x0483, "Battery high voltage power relay A or P1" },
  { 0x0485, "Battery high voltage power relay A or P2" },
  { 0x0486, "Battery high voltage power relay P1 or P2" },
  { 0x0490, "Battery high voltage lock" },
  { 0x0491, "Battery high voltage lock loop 1" },
  { 0x0492, "Battery high voltage lock loop 2" },
  { 0x0495, "Temperature sensors from CAN" },
  { 0x04A0, "SOC error during charge" },
  { 0x04A1, "Power Line Gateway" },
  { 0x04B1, "Charging power limitation depending on plug temperature" },
  { 0x04B2, "Charge plug temperature sensor (vehicle side)" },
  { 0x04B3, "Current consumption on 14V network" },
  { 0x0500, "No ETS Sleeping that leads to a flat lead 12V battery" },
  { 0x0502, "Battery temperature sensors" },
  { 0x0503, "Mastervac Voltage supply" },
  { 0x0504, "Brake Pedal" },
  { 0x0510, "State of function (SOF) of 14V battery" },
  { 0x0511, "14V Battery current sensor" },
  { 0x0512, "Pulse Box" },
  { 0x0513, "14V Battery heat relay" },
  { 0x0525, "Cruise Control Servo Control Circuit Range/Performance" },
  { 0x0530, "A/C Refrigerant Pressure Sensor" },
  { 0x0560, "Battery Voltage 14 V" },
  { 0x0564, "Cruise Control/Speed Limiter - Paddle Control Button" },
  { 0x0571, "Closed Brake Sensor" },
  { 0x0574, "Cruise Control/Speed Limiter - Displayed Speed" },
  { 0x0575, "Cruise Control/Speed Limiter - Switch Button" },
  { 0x0601, "Electric Motor Performance" },
  { 0x0606, "Engine Control Module - Processor" },
  { 0x060A, "Engine Control Module - Reset" },
  { 0x060B, "Engine Control Module - A/D Converter" },
  { 0x060C, "Engine Control Module - Electronic Stability Program Control Function (Level 2)" },
  { 0x0610, "ECM torque calculation" },
  { 0x0641, "Voltage supply range 1" },
  { 0x0651, "Voltage supply range 2" },
  { 0x0657, "Powerlatch relay" },
  { 0x0703, "Open Brake Pedal Switch" },
  { 0x0833, "Beginning of Clutch Pedal Move Switch" },
  { 0x1525, "Cruise Control/Speed Limiter Deactivation" },
  { 0x160C, "Internal Engine Control Module Error" },
  { 0x1654, "Communication with Airbag Control module" },
  { 0x1655, "Airbag Data after a crash" },
  { 0x2120, "Accelerator Pedal Position Sensor - Track 2" },
  { 0xC103, "Communication With Gear Shift Control Module (Shifter)" },
  { 0xC121, "Communication With ABS/ESP Control Module (safety)" },
  { 0xC122, "Communication With ABS/ESP Control Module" },
  { 0xC123, "Front Collision Warning" },
  { 0xC129, "Communication With Brake System Control Module" },
  { 0xC140, "Communication With Body Control Module" },
  { 0xC146, "Communication With Gateway \"A\" (BIC)" },
  { 0xC155, "Communication With Instrument Panel Cluster (IPC) Control Module" },
  { 0xC164, "Communication With Climate Control ECU Module" },
  { 0xC198, "Communication With Telematic Control Module" },
  { 0xC199, "Communication with Energy Management Module" },
  { 0xC19A, "Communication with CSHV Unit (Dedicated for Crash when ignition is off for Daimler application)" },
  { 0xC19B, "Communication with LBC8 Unit" },
  { 0xC19C, "Safety mode 1 received from BMS" },
  { 0xC415, "Invalid Data Received From Anti-Lock Brake System Control Module" },
  { 0xC418, "Invalid data received from uncoupled brake pedal control module" },
};

static const DtcEntry kDtcTable_INV[] = {
  { 0x0030, "Ignition (+APC)" },
  { 0x0305, "Lithium Battery Controller" },
  { 0x0306, "Charger Controller" },
  { 0x030B, "Boost PWM (between rectifier and inverter modules)" },
  { 0x030C, "BCM (Body Control Module)" },
  { 0x030D, "EVC" },
  { 0x030E, "EVC relays" },
  { 0x0801, "Inverter" },
  { 0x0802, "Inverter current sensor" },
  { 0x0803, "High voltage sensor" },
  { 0x0804, "Inverter temperature sensor" },
  { 0x0805, "Inverter temperature" },
  { 0x0806, "Water temperature" },
  { 0x0807, "Hardware over voltage protection" },
  { 0x0808, "Inverter phase" },
  { 0x0809, "Inverter non traction safety watch" },
  { 0x080A, "Inverter auto diagnosis" },
  { 0x080B, "Inverter DFLASH memory corruption" },
  { 0x080C, "Inverter Reset failure" },
  { 0x0810, "Inverter driver (high arm)" },
  { 0x0811, "Inverter driver (low arm)" },
  { 0x0812, "Inverter driver ready (high arm)" },
  { 0x0813, "Inverter driver ready (low arm)" },
  { 0x0820, "Excitation" },
  { 0x0821, "Excitation current sensor" },
  { 0x0822, "Excitation temperature sensor" },
  { 0x0830, "Excitation driver (high arm)" },
  { 0x0831, "Excitation driver (low arm)" },
  { 0x0832, "Excitation driver ready" },
  { 0x0840, "Rotor position speed" },
  { 0x0841, "Rotor position sensor" },
  { 0x0842, "PWM Electric Engine command" },
  { 0x0843, "Safety rotor temperature estimation" },
  { 0x0845, "Stator temperature sensor 1" },
  { 0x0846, "Stator temperature sensor 2" },
  { 0x0847, "Electric engine temperature" },
  { 0x0848, "Electric engine FAN" },
  { 0x0849, "Electric engine phase" },
  { 0x084A, "Rotor position offset learning" },
  { 0x084B, "Rotor resistance learning" },
  { 0x0850, "DCDC High voltage side" },
  { 0x0851, "DCDC low voltage side" },
  { 0x0852, "DCDC driver" },
  { 0x0854, "DCDC" },
  { 0x0860, "ECU monitoring (Watchdog)" },
  { 0x0861, "ECU monitoring (Safety torque estimation)" },
  { 0x0862, "SPI communication" },
  { 0x0863, "Supply monitoring" },
  { 0x0864, "Main controller temperature sensor" },
  { 0x0865, "PCB controller temperature sensor" },
  { 0x0867, "Power supply 2.1" },
  { 0x0868, "Driver board temperature sensor" },
  { 0x0870, "High voltage network" },
  { 0x0880, "Voltage supply A11" },
};

static const DtcEntry kDtcTable_OBL[] = {
  { 0x0305, "Lithium Battery Controller" },
  { 0x0309, "CAN" },
  { 0x030C, "BCM (Body Control Module)" },
  { 0x030D, "EVC" },
  { 0x0436, "Junction box hood interlock" },
  { 0x0437, "HV Battery interlock" },
  { 0x0438, "Mains plug interlock" },
  { 0x0439, "PEB interlock" },
  { 0x043A, "PEB neutral interlock" },
  { 0x043B, "Fuse interlock" },
  { 0x043C, "Relay box interlock" },
  { 0x043D, "Air conditioning Interlock" },
  { 0x043E, "PTC interlock" },
  { 0x0466, "Cooling Temperature Sensor" },
  { 0x046F, "Cooling temperature" },
  { 0x0602, "Charging stop" },
  { 0x0612, "S2 relay control" },
  { 0x0613, "Charge yield" },
  { 0x0620, "CPU temperature" },
  { 0x0621, "Electronic card voltage supply" },
  { 0x0622, "CPU Temperature sensor" },
  { 0x0623, "Internal power supply voltage (+5V)" },
  { 0x0625, "SPI communication" },
  { 0x0626, "Rectifier micro-controller" },
  { 0x0627, "Driver Flyback" },
  { 0x0630, "Electronic power driver" },
  { 0x0631, "Electronic power driver temperature" },
  { 0x0632, "Electronic power driver temperature sensor" },
  { 0x0640, "Mains identification" },
  { 0x0642, "Mains phase 1 current" },
  { 0x0643, "Mains phase 2 current" },
  { 0x0644, "Mains phase 3 current" },
  { 0x0645, "Mains single-phase current" },
  { 0x0646, "Mains current regulation" },
  { 0x0647, "Mains locking input line" },
  { 0x0648, "Mains leakage" },
  { 0x0649, "Mains phases voltage" },
  { 0x064A, "Mains phase 1 voltage sensor" },
  { 0x064B, "Mains phase 2 voltage sensor" },
  { 0x064C, "Mains phase 3 voltage sensor" },
  { 0x064D, "Mains single-phase voltage sensors" },
  { 0x0654, "Hot Spot Input Module Temperature" },
  { 0x065E, "Mains phase 1 current sensor" },
  { 0x065F, "Mains phase 2 current sensor" },
  { 0x0660, "Mains phase 3 current sensor" },
  { 0x0662, "Mains locking motor command" },
  { 0x0663, "Mains ground" },
  { 0x0664, "Capacity module" },
  { 0x0665, "Mains phase current sensor" },
  { 0x0666, "Mains phase voltage sensor" },
  { 0x0667, "Mains differential current sensor" },
  { 0x0668, "Earth current sensor" },
  { 0x0669, "Mains communication line" },
  { 0x066A, "Input filter temperature" },
  { 0x066B, "Input filter current" },
  { 0x066C, "Mains neutral/phase3" },
  { 0x0670, "Neutral current sensor" },
  { 0x0671, "Neutral current regulation" },
  { 0x0672, "PLC (CPL) card" },
  { 0x0673, "Relay Box" },
  { 0x0680, "Blue Led" },
  { 0x0681, "Red Led" },
  { 0x0690, "External power supply" },
  { 0x06A0, "PLGW card" },
};

static const DtcEntry kDtcTable_BCM[] = {
  { 0x5A60, "TPMS under-inflated" },
  { 0x5A72, "TPMS wheel 1" },
  { 0x5A73, "TPMS wheel 2" },
  { 0x5A74, "TPMS wheel 3" },
  { 0x5A75, "TPMS wheel 4" },
  { 0x5A80, "TPMS function" },
  { 0x5A82, "TPMS valve 1" },
  { 0x5A83, "TPMS valve 2" },
  { 0x5A84, "TPMS valve 3" },
  { 0x5A85, "TPMS valve 4" },
  { 0x5A86, "TPMS receiver" },
  { 0x920F, "14V network" },
  { 0x923A, "Battery" },
  { 0x9266, "Battery current sensor" },
  { 0x9501, "ROM" },
  { 0x9502, "Registers" },
  { 0x9504, "External antenna" },
  { 0x9505, "Driver door" },
  { 0x9510, "BPT power supply" },
  { 0x9511, "Front wiper power" },
  { 0x9512, "Rear wiper power" },
  { 0x9513, "Flashers power" },
  { 0x9514, "Door lock power" },
  { 0x9519, "Neutral contact switch" },
  { 0x9520, "Starter relay" },
  { 0x9528, "Left turn indicator LED" },
  { 0x9529, "Right turn indicator LED" },
  { 0x9530, "Left turn indicator" },
  { 0x9531, "Right turn indicator" },
  { 0x9532, "Tailgate opener" },
  { 0x9533, "Tailgate plausibility" },
  { 0x9540, "Interior lamp 1 PWM" },
  { 0x9550, "Window lifter central close" },
  { 0x9560, "Clutch start switch" },
  { 0x9561, "Clutch end switch" },
  { 0x9562, "Auto clutch start switch" },
  { 0x9563, "Brake pedal fault 11" },
  { 0x9564, "Brake pedal fault 12" },
  { 0x9565, "Brake pedal switch 2" },
  { 0x9566, "Brake pedal switch 1" },
  { 0x9567, "Tracker device" },
  { 0x9568, "Dongle device" },
  { 0x9570, "BCM after-sales (APV) code" },
  { 0x9571, "Brake light info" },
  { 0x9572, "AEBS brake info" },
  { 0x9582, "EEPROM" },
  { 0x95A0, "Rear wiper" },
  { 0x95B2, "Reverse gear switch" },
  { 0x95F0, "Transponder" },
  { 0x95F1, "LIN device" },
  { 0xA0BD, "Current sensor (I)" },
  { 0xA0BE, "Temperature sensor (I)" },
};

static const DtcEntry kDtcTable_CLU[] = {
  { 0x9403, "Brake fluid level" },
  { 0x9404, "Warning Airbag telltale monitoring" },
  { 0x9408, "SBR telltale command monitoring" },
  { 0x940A, "Parking Brake input" },
  { 0x940C, "EEPROM monitoring" },
  { 0x9410, "Trip computer input(s)" },
  { 0x9412, "External temperature inputs" },
  { 0x9413, "Configuration error" },
  { 0x9414, "Rheostat PWM" },
  { 0xC001, "Lost CAN communication or BUS OFF" },
  { 0xC002, "Lost LIN Communication" },
  { 0xF003, "Power supply monitoring" },
};

static const DtcEntry kDtcTable_CLIM[] = {
  { 0xA4A0, "EEPROM" },
  { 0xA4A1, "Battery voltage (VBatt)" },
  { 0xA4A2, "Configuration" },
  { 0xA4A3, "Air quality sensor (AQS) reducer" },
  { 0xA4A4, "Evaporator temperature" },
  { 0xA4A5, "Air quality sensor (AQS) oxidant" },
  { 0xA4A6, "Cabin temperature" },
  { 0xA4A7, "AQS power supply" },
  { 0xA4A8, "AQS pre-heating" },
  { 0xA4A9, "Rear right heated seat feedback / Sunload sensor" },
  { 0xA4AA, "Front left heated seat feedback / 2nd sunload sensor" },
  { 0xA4AB, "Humidity sensor" },
  { 0xA4AC, "AQS PWM" },
  { 0xA4AD, "Rear mixing actuator" },
  { 0xA4AE, "Hot source / Blower fan feedback" },
  { 0xA4B1, "Front right heated seat feedback" },
  { 0xA4B2, "AQM ionizer mode" },
  { 0xA4B3, "Rear left heated seat feedback" },
  { 0xA4B4, "Front control panel" },
  { 0xA4B5, "Battery blower fan feedback / Rear switch / Heater feedback" },
  { 0xA4B6, "Central panel" },
  { 0xA4B7, "Motor 1 actuator" },
  { 0xA4B8, "Rear air temperature sensor" },
  { 0xA4B9, "Motor 2 actuator" },
  { 0xA4BB, "Motor 3 actuator" },
  { 0xA4BD, "Motor 4 actuator" },
  { 0xA4BF, "Motor 5 actuator" },
  { 0xA4C1, "Motor 6 actuator" },
  { 0xA4C3, "Blower system 1" },
  { 0xA4C6, "Blower control" },
  { 0xA4C7, "Front right heated seat command / Battery fan PWM / Rear fan command" },
  { 0xA4C9, "Front left heated seat command / Relay control output / Heater command" },
  { 0xA4CB, "Front left heated seat LED command / Compressor valve output" },
  { 0xA4CD, "Battery blower system 1" },
  { 0xA4CF, "Cabin cooling valve output" },
  { 0xA4D1, "Battery cooling valve output" },
  { 0xA4D3, "LIN bus" },
  { 0xA4D4, "LIN2 bus" },
  { 0xA4D5, "Rear control panel" },
  { 0xA4D7, "Rear blower fan feedback" },
  { 0xA4D8, "AQM control panel" },
  { 0xA4DA, "AQM fragrance motor" },
  { 0xA4DC, "AQM fragrance blower" },
  { 0xA4DE, "AQM ionizer" },
  { 0xA4E0, "Rear distribution actuator" },
  { 0xA4E1, "Rear hot blower PWM" },
  { 0xA4E3, "Rear cold blower PWM" },
  { 0xA4E5, "Front right heated seat LED command / Right windshield defroster" },
  { 0xA4E7, "Wipers defroster / Left windshield defroster" },
  { 0xA4E8, "Blower via LIN" },
  { 0xD000, "CAN Communication" },
  { 0xD010, "CAN Self-Diagnosis" },
};

static const DtcEntry kDtcTable_EPS[] = {
  { 0x5604, "EPS torque sensor" },
  { 0x5606, "EPS motor" },
  { 0x5608, "EPS ECU" },
  { 0x5614, "EPS thermal protection" },
  { 0x5617, "CAN reverse gear fault" },
  { 0xC100, "CAN engine status absent" },
  { 0xC126, "CAN steering wheel angle (SWA) fault" },
  { 0xC129, "CAN ESC absent" },
  { 0xC418, "CAN vehicle speed invalid" },
  { 0xD000, "CAN bus" },
  { 0xD001, "CAN wheel speed" },
  { 0xF003, "Battery" },
};

static const DtcEntry kDtcTable_SCU[] = {
  { 0x0914, "D2324" },
  { 0x0928, "D2344" },
  { 0x0930, "D2352" },
  { 0x0931, "D2353" },
  { 0x1003, "D4099" },
  { 0x9667, "D38503" },
  { 0x9669, "D38505" },
  { 0xC073, "D49267" },
  { 0xC101, "D49409" },
  { 0xC402, "D50178" },
};

static const DtcEntry kDtcTable_BIC[] = {
  { 0x9303, "Battery power supply" },
  { 0x9309, "SYS ON" },
  { 0x9331, "Temperature sensor line" },
  { 0x9341, "Virgin configuration" },
  { 0x9344, "EEPROM" },
  { 0x934C, "CAN-M controller" },
  { 0x934D, "CAN-V controller" },
  { 0x93E3, "LCD" },
};

static const DtcEntry kDtcTable_HU[] = {
  { 0x0606, "D1542" },
  { 0x060C, "D1548" },
  { 0x9400, "D37888" },
  { 0x9404, "D37892" },
  { 0x9408, "D37896" },
  { 0x940C, "D37900" },
  { 0x942E, "D37934" },
  { 0x943A, "D37946" },
  { 0x9537, "D38199" },
  { 0x955C, "D38236" },
  { 0x955D, "D38237" },
  { 0x971D, "D38685" },
  { 0x99C5, "D39365" },
  { 0x9F98, "D40856" },
  { 0x9F99, "D40857" },
  { 0xA10D, "D41229" },
  { 0xA10E, "D41230" },
  { 0xA1FF, "D41471" },
  { 0xA386, "D41862" },
  { 0xC264, "D49764" },
  { 0xD040, "D53312" },
};

static const DtcEntry kDtcTable_VSP[] = {
  { 0xA860, "Control unit (CAN) *2" },
  { 0xA861, "DSC failure" },
  { 0xA862, "ECU Missing Configuration" },
  { 0xC075, "CAN communication circuit" },
  { 0xE140, "Communication Failure of ECM ECU" },
  { 0xE141, "Communication Failure of ATCU ECU" },
  { 0xE143, "Communication Failure of HEVC ECU" },
  { 0xE148, "Communication Failure of VDC ECU" },
  { 0xE14E, "Communication Failure of METER ECU" },
  { 0xE14F, "Communication Failure of BCM ECU" },
  { 0xE15B, "Communication Failure of USM ECU" },
};

static const DtcEntry kDtcTable_WSU[] = {
  { 0x0634, "D1588" },
  { 0x1CBB, "D7355" },
  { 0x267F, "D9855" },
  { 0x955C, "D38236" },
  { 0x9569, "D38249" },
  { 0x95AB, "D38315" },
  { 0x99CC, "D39372" },
  { 0x99CD, "D39373" },
  { 0x99CE, "D39374" },
  { 0x99CF, "D39375" },
  { 0x99D0, "D39376" },
  { 0x99D1, "D39377" },
  { 0x99D2, "D39378" },
  { 0x99D3, "D39379" },
  { 0x9F97, "D40855" },
  { 0xA10A, "D41226" },
  { 0xA10B, "D41227" },
  { 0xA10D, "D41229" },
  { 0xA10E, "D41230" },
  { 0xA1C7, "D41415" },
  { 0xA1CB, "D41419" },
  { 0xA22A, "D41514" },
  { 0xC002, "D49154" },
  { 0xC028, "D49192" },
  { 0xC029, "D49193" },
  { 0xC064, "D49252" },
  { 0xC065, "D49253" },
  { 0xC168, "D49512" },
  { 0xC300, "D49920" },
  { 0xD008, "D53256" },
  { 0xD009, "D53257" },
  { 0xD17E, "D53630" },
  { 0xD17F, "D53631" },
  { 0xD60E, "D54798" },
};

static const DtcEntry kDtcTable_TCU[] = {
  { 0x9302, "GSM External Antenna Failure" },
  { 0x9324, "GPS External Antenna" },
  { 0x933B, "AUX_IN_INFO Line Failure" },
  { 0x9341, "Internal failure" },
  { 0x9360, "Voice Communication Failure (GSM)" },
  { 0x9370, "Invalid TCU clock" },
  { 0x93D9, "USB Host Presence not detected" },
  { 0x93E1, "CAN-M Failure" },
  { 0x93E2, "CAN-V Failure" },
  { 0x93F0, "Battery (BAT)" },
  { 0xAE00, "SMS" },
  { 0xAE01, "PPP Data Communication Authentication" },
  { 0xAE02, "GDC Authentication" },
  { 0xAE03, "GDC Functional" },
  { 0xAE05, "GDC Configuration" },
  { 0xAE07, "Invalid TCU Certificate" },
  { 0xAE08, "TCU data discarded by GDC" },
  { 0xAE09, "TCU locked by crash" },
  { 0xAE10, "Certificate revoked" },
  { 0xAE11, "Bad certificate (42)" },
  { 0xAE12, "Unsupported certificate (43)" },
  { 0xAE13, "GPS Communication Failure" },
  { 0xAE14, "Certificate unknown (46)" },
  { 0xAE15, "Illegal parameter (47)" },
  { 0xAE16, "Unknown CA (48)" },
  { 0xAE80, "Telematic module error" },
};

static const DtcEntry kDtcTable_ACC[] = {
  { 0x5B02, "Internal failure" },
  { 0x5B03, "CAN communication failure" },
  { 0x5B04, "Unconfigured ECU or incomplete configuration" },
  { 0x5B06, "AEBS degraded mode" },
  { 0x5B07, "Radar blindness" },
  { 0x5B08, "Alignment fault" },
  { 0x5B0B, "Brake pedal incoherence" },
  { 0x5B0D, "Radar jammed fault" },
  { 0x5B10, "ECU temperature" },
  { 0x5B11, "Sensor temperature" },
  { 0x5B13, "Power supply voltage disturbance" },
  { 0x5B15, "Data plausibility" },
  { 0x5B16, "Critical functionality / RADAR" },
  { 0x5B17, "AEBS airbag crash" },
};

static const DtcEntry kDtcTable_CSHV[] = {
  { 0x9080, "CSHV ECU" },
  { 0xC001, "High Speed CAN communication bus" },
  { 0xC100, "Lost Communication With EVC" },
  { 0xC400, "Invalid CAN message received" },
  { 0xF003, "Low Voltage Value" },
};

static const DtcEcuDef kDtcEcus[] = {
  { "BMS", "LBC", "BMS / LBC (HV Battery)", 0x79B, 0x7BB, 0xFF, kDtcTable_BMS, sizeof(kDtcTable_BMS) / sizeof(kDtcTable_BMS[0]) },
  { "EVC", "HEVC", "EVC (Vehicle Controller)", 0x7E4, 0x7EC, 0xAF, kDtcTable_EVC, sizeof(kDtcTable_EVC) / sizeof(kDtcTable_EVC[0]) },
  { "INV", "PEB", "PEB / Inverter", 0x75A, 0x77E, 0xAF, kDtcTable_INV, sizeof(kDtcTable_INV) / sizeof(kDtcTable_INV[0]) },
  { "OBL", "BCB", "BCB / JB2 (Charger)", 0x792, 0x793, 0xAF, kDtcTable_OBL, sizeof(kDtcTable_OBL) / sizeof(kDtcTable_OBL[0]) },
  { "BCM", "T4", "BCM (Body Control)", 0x745, 0x765, 0xFF, kDtcTable_BCM, sizeof(kDtcTable_BCM) / sizeof(kDtcTable_BCM[0]) },
  { "CLU", "CLUSTER", "Cluster (Instrument)", 0x743, 0x763, 0xFF, kDtcTable_CLU, sizeof(kDtcTable_CLU) / sizeof(kDtcTable_CLU[0]) },
  { "CLIM", "HVAC", "ClimBox (HVAC)", 0x744, 0x764, 0xFF, kDtcTable_CLIM, sizeof(kDtcTable_CLIM) / sizeof(kDtcTable_CLIM[0]) },
  { "EPS", "STEER", "EPS (Power Steering)", 0x742, 0x762, 0xFF, kDtcTable_EPS, sizeof(kDtcTable_EPS) / sizeof(kDtcTable_EPS[0]) },
  { "SCU", "SHIFTER", "SCU (Shifter)", 0x79D, 0x7BD, 0xFF, kDtcTable_SCU, sizeof(kDtcTable_SCU) / sizeof(kDtcTable_SCU[0]) },
  { "BIC", "MIU", "BIC / MIU", 0x714, 0x734, 0xFF, kDtcTable_BIC, sizeof(kDtcTable_BIC) / sizeof(kDtcTable_BIC[0]) },
  { "HU", "RAD", "Head Unit", 0x747, 0x767, 0xFF, kDtcTable_HU, sizeof(kDtcTable_HU) / sizeof(kDtcTable_HU[0]) },
  { "VSP", "SOUND", "VSP (Pedestrian Sound)", 0x73F, 0x761, 0xFF, kDtcTable_VSP, sizeof(kDtcTable_VSP) / sizeof(kDtcTable_VSP[0]) },
  { "WSU", "SBOX", "WSU (Warning/Switch)", 0x7C6, 0x7D1, 0xFF, kDtcTable_WSU, sizeof(kDtcTable_WSU) / sizeof(kDtcTable_WSU[0]) },
  { "TCU", "DCM", "TCU / DCM", 0x7CA, 0x7DA, 0xFF, kDtcTable_TCU, sizeof(kDtcTable_TCU) / sizeof(kDtcTable_TCU[0]) },
  { "ACC", "RADAR", "ACC (Frontal Radar)", 0x75D, 0x77D, 0xFF, kDtcTable_ACC, sizeof(kDtcTable_ACC) / sizeof(kDtcTable_ACC[0]) },
  { "CSHV", "RSAT4", "CSHV / RSAT4 (Crash/SRS)", 0x78A, 0x7D7, 0xFF, kDtcTable_CSHV, sizeof(kDtcTable_CSHV) / sizeof(kDtcTable_CSHV[0]) },
};

static const size_t kDtcEcuCount = sizeof(kDtcEcus) / sizeof(kDtcEcus[0]);
static const size_t kDtcFailureCount = sizeof(kDtcFailureTypes) / sizeof(kDtcFailureTypes[0]);

static const char* LookupDtcDeviceText(const DtcEcuDef* ecu, uint16_t dev_id) {
  if (!ecu || !ecu->dtcs || ecu->dtc_count == 0)
    return "Unknown DTC";
  auto it = std::lower_bound(
    ecu->dtcs, ecu->dtcs + ecu->dtc_count, dev_id,
    [](const DtcEntry& e, uint16_t val) { return e.id < val; });
  if (it != ecu->dtcs + ecu->dtc_count && it->id == dev_id)
    return it->text;
  return "Unknown DTC";
}

static const char* LookupDtcFailureText(uint8_t ftb) {
  auto it = std::lower_bound(
    kDtcFailureTypes, kDtcFailureTypes + kDtcFailureCount, ftb,
    [](const DtcFailureEntry& e, uint8_t val) { return e.ftb < val; });
  if (it != kDtcFailureTypes + kDtcFailureCount && it->ftb == ftb)
    return it->text;
  return "Unknown failure type";
}

static void FormatSaeDtc(uint16_t dev_id, uint8_t ftb, char* buf, size_t len) {
  static const char prefix_chars[4] = { 'P', 'C', 'B', 'U' };
  uint8_t sys = (dev_id >> 14) & 0x03;
  uint8_t sub = (dev_id >> 12) & 0x03;
  snprintf(buf, len, "%c%u%03X-%02X", prefix_chars[sys], (unsigned)sub, (unsigned)(dev_id & 0x0FFF), (unsigned)ftb);
}

static void FormatDtcStatusFlags(uint8_t status, char* buf, size_t len) {
  buf[0] = '\0';
  size_t pos = 0;
  auto append_flag = [&](const char* flag) {
    if (pos >= len - 1) return;
    int n = snprintf(buf + pos, len - pos, "%s%s", (pos > 0) ? ", " : "", flag);
    if (n > 0) pos += (size_t)n;
  };
  if (status & 0x01) append_flag("active");
  if (status & 0x02) append_flag("thisCycle");
  if (status & 0x04) append_flag("pending");
  if (status & 0x08) append_flag("confirmed");
  if (status & 0x10) append_flag("notCompClear");
  if (status & 0x20) append_flag("failedSinceClear");
  if (status & 0x40) append_flag("notCompCycle");
  if (status & 0x80) append_flag("warningLamp");
  if (pos == 0)
    snprintf(buf, len, "none");
}

static std::string JsonEscape(const char* s) {
  std::string out;
  if (!s) return out;
  out.reserve(strlen(s) + 8);
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
    switch (*p) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (*p < 0x20) {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", *p);
          out += esc;
        } else {
          out += (char)*p;
        }
        break;
    }
  }
  return out;
}

static const DtcEcuDef* FindDtcEcu(const char* arg) {
  if (!arg || !*arg)
    return nullptr;
  for (size_t i = 0; i < kDtcEcuCount; i++) {
    if (strcasecmp(arg, kDtcEcus[i].key) == 0 ||
        strcasecmp(arg, kDtcEcus[i].alias) == 0) {
      return &kDtcEcus[i];
    }
  }
  char* endp = nullptr;
  unsigned long id = strtoul(arg, &endp, 16);
  if (endp && *endp == '\0' && id > 0 && id <= 0x7FF) {
    for (size_t i = 0; i < kDtcEcuCount; i++) {
      if (kDtcEcus[i].txid == id || kDtcEcus[i].rxid == id)
        return &kDtcEcus[i];
    }
  }
  return nullptr;
}

static bool ParseDtcHex(const char* hex, uint8_t out[3]) {
  if (!hex) return false;
  if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X'))
    hex += 2;
  if (strlen(hex) != 6)
    return false;
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)hex[i]))
      return false;
  }
  for (int i = 0; i < 3; i++) {
    char pair[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
    out[i] = (uint8_t)strtoul(pair, nullptr, 16);
  }
  return true;
}

class DtcCanSessionGuard {
  public:
    explicit DtcCanSessionGuard(OvmsVehicleSmartEQ* sq) : m_sq(sq), m_was_active(false) {
      m_ready = sq->BeginDtcCanAccess(m_was_active);
    }
    ~DtcCanSessionGuard() {
      m_sq->EndDtcCanAccess(m_was_active);
    }
    bool IsReady() const { return m_ready; }
  private:
    OvmsVehicleSmartEQ* m_sq;
    bool m_was_active;
    bool m_ready;
};

static bool QueryEcuDtc(OvmsVehicleSmartEQ* sq, const DtcEcuDef* ecu,
                        uint8_t& avail_mask, std::vector<ParsedDtc>& dtcs,
                        int& out_err, std::string& err_desc) {
  avail_mask = 0;
  dtcs.clear();
  out_err = 0;
  err_desc.clear();

  std::string response;
  uint8_t mask = ecu->mask;
  std::string request;
  request.push_back((char)0x19);
  request.push_back((char)0x02);
  request.push_back((char)mask);

  int err = sq->SendDtcPollRequest(ecu->txid, ecu->rxid, request, response, 1150);
  if ((err == 0x12 || err == 0x31) && mask != 0xFF) {
    request[2] = (char)0xFF;
    response.clear();
    err = sq->SendDtcPollRequest(ecu->txid, ecu->rxid, request, response, 1150);
  }

  if (err != 0) {
    out_err = err;
    if (err == POLLSINGLE_TXFAILURE) {
      err_desc = "TX failure";
    } else if (err < 0) {
      err_desc = "Timeout / no response";
    } else {
      const char* nrc = OvmsPoller::PollResultCodeName(err);
      char buf[64];
      snprintf(buf, sizeof(buf), "NRC %02X%s%s", err, nrc ? " " : "", nrc ? nrc : "");
      err_desc = buf;
    }
    return false;
  }

  if (response.empty()) {
    out_err = -1;
    err_desc = "Empty response";
    return false;
  }

  avail_mask = (uint8_t)response[0];
  for (size_t i = 1; i + 3 < response.size(); i += 4) {
    uint16_t dev_id = ((uint16_t)(uint8_t)response[i] << 8) | (uint8_t)response[i + 1];
    uint8_t ftb = (uint8_t)response[i + 2];
    uint8_t status = (uint8_t)response[i + 3];
    ParsedDtc item;
    item.dev_id = dev_id;
    item.ftb = ftb;
    item.status = status;
    item.dev_text = LookupDtcDeviceText(ecu, dev_id);
    item.ftb_text = LookupDtcFailureText(ftb);
    dtcs.push_back(item);
  }
  return true;
}

} // namespace

bool OvmsVehicleSmartEQ::BeginDtcCanAccess(bool& was_active) {
  m_dtc_session = true;
  was_active = m_can_last_acc_state;
  bool bus_restarted = false;
  if (!was_active) {
    smartCANbusAccess(true);
    vTaskDelay(50 / portTICK_PERIOD_MS);
    bus_restarted = true;
  }
  if (!IsAwakeEQ()) {
    CommandWakeup();
    vTaskDelay(200 / portTICK_PERIOD_MS);
    bus_restarted = true;
  }
  // Allow poller's 1s primary tick to advance ticker out of init_ticker after bus/wakeup transitions
  if (bus_restarted) {
    vTaskDelay(1100 / portTICK_PERIOD_MS);
  }
  return (m_can1 && m_can1->m_mode == CAN_MODE_ACTIVE && m_can1->GetErrorState() < CAN_errorstate_passive);
}

void OvmsVehicleSmartEQ::EndDtcCanAccess(bool was_active) {
  m_dtc_session = false;
  if (!was_active && !canCANbusActive() && !m_ddt4all) {
    smartCANbusAccess(false);
  }
}

bool OvmsVehicleSmartEQ::ShouldDisplayDtcStatus(uint8_t status) const {
  if (status == 0)
    return (mt_dts_none && mt_dts_none->AsBool(false));

  uint8_t mask = 0;
  if (!mt_dts_active || mt_dts_active->AsBool(true))                    mask |= 0x01;
  if (mt_dts_thisCycle && mt_dts_thisCycle->AsBool(false))              mask |= 0x02;
  if (mt_dts_pending && mt_dts_pending->AsBool(false))                  mask |= 0x04;
  if (mt_dts_confirmed && mt_dts_confirmed->AsBool(false))              mask |= 0x08;
  if (mt_dts_notCompClear && mt_dts_notCompClear->AsBool(false))        mask |= 0x10;
  if (mt_dts_failedSinceClear && mt_dts_failedSinceClear->AsBool(false)) mask |= 0x20;
  if (mt_dts_notCompCycle && mt_dts_notCompCycle->AsBool(false))        mask |= 0x40;
  if (mt_dts_warningLamp && mt_dts_warningLamp->AsBool(false))          mask |= 0x80;

  return (status & mask) != 0;
}

int OvmsVehicleSmartEQ::SendDtcPollRequest(uint16_t txid, uint16_t rxid, const std::string& req, std::string& resp, int timeout_ms) {
  if (!m_can1 || m_can1->m_mode != CAN_MODE_ACTIVE || m_can1->GetErrorState() >= CAN_errorstate_passive)
    return POLLSINGLE_TXFAILURE;
  return PollSingleRequest(m_can1, txid, rxid, req, resp, timeout_ms, ISOTP_STD);
}

size_t OvmsVehicleSmartEQ::GetDtcEcuCount() {
  return kDtcEcuCount;
}

bool OvmsVehicleSmartEQ::GetDtcEcuInfo(size_t index, const char** key, const char** name,
                                       uint16_t* txid, uint16_t* rxid, size_t* dtc_count) {
  if (index >= kDtcEcuCount)
    return false;
  if (key) *key = kDtcEcus[index].key;
  if (name) *name = kDtcEcus[index].name;
  if (txid) *txid = kDtcEcus[index].txid;
  if (rxid) *rxid = kDtcEcus[index].rxid;
  if (dtc_count) *dtc_count = kDtcEcus[index].dtc_count;
  return true;
}

void OvmsVehicleSmartEQ::xsq_dtc_read(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv) {
  OvmsVehicleSmartEQ* smarteq = GetInstance(writer);
  if (!smarteq) return;
  const char* target = (argc >= 1) ? argv[0] : "all";
  smarteq->CommandDtcRead(verbosity, writer, target, false);
}

void OvmsVehicleSmartEQ::xsq_dtc_json(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv) {
  OvmsVehicleSmartEQ* smarteq = GetInstance(writer);
  if (!smarteq) return;
  const char* target = (argc >= 1) ? argv[0] : "all";
  smarteq->CommandDtcRead(verbosity, writer, target, true);
}

void OvmsVehicleSmartEQ::xsq_dtc_list(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv) {
  OvmsVehicleSmartEQ* smarteq = GetInstance(writer);
  if (!smarteq) return;
  smarteq->CommandDtcList(verbosity, writer);
}

void OvmsVehicleSmartEQ::xsq_dtc_ext(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv) {
  OvmsVehicleSmartEQ* smarteq = GetInstance(writer);
  if (!smarteq) return;
  smarteq->CommandDtcExt(verbosity, writer, argv[0], argv[1]);
}

void OvmsVehicleSmartEQ::xsq_dtc_clear(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv) {
  OvmsVehicleSmartEQ* smarteq = GetInstance(writer);
  if (!smarteq) return;
  smarteq->CommandDtcClear(verbosity, writer, argv[0]);
}

OvmsVehicle::vehicle_command_t OvmsVehicleSmartEQ::CommandDtcList(int verbosity, OvmsWriter* writer) {
  writer->puts("Supported smart EQ ECUs for 'xsq dtc':");
  writer->puts("  Key    Alias     TX/RX      Mask  DTCs  Description");
  writer->puts("  -----  --------  ---------  ----  ----  -------------------------");
  for (size_t i = 0; i < kDtcEcuCount; i++) {
    const DtcEcuDef& e = kDtcEcus[i];
    writer->printf("  %-5s  %-8s  %03X / %03X   %02X   %4u  %s\n",
      e.key, e.alias, (unsigned)e.txid, (unsigned)e.rxid,
      (unsigned)e.mask, (unsigned)e.dtc_count, e.name);
  }
  return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleSmartEQ::CommandDtcRead(int verbosity, OvmsWriter* writer, const char* target, bool json_mode) {
  bool scan_all = (!target || !*target || strcasecmp(target, "all") == 0);
  const DtcEcuDef* single_ecu = scan_all ? nullptr : FindDtcEcu(target);

  if (!scan_all && !single_ecu) {
    if (json_mode) {
      std::string esc = JsonEscape(target);
      writer->printf("{\"error\":\"Unknown ECU: %s\",\"ecus\":[]}\n", esc.c_str());
    } else {
      writer->printf("Error: unknown ECU '%s' (use 'xsq dtc list' to see valid ECUs)\n", target);
    }
    return Fail;
  }

  if (!IsCANwrite()) {
    if (json_mode) {
      writer->puts("{\"error\":\"CAN write access is disabled (enable [xsq] canwrite)\",\"ecus\":[]}");
    } else {
      writer->puts("Error: CAN write access is disabled (enable [xsq] canwrite, canwrite.caron or canwrite.caroff)");
    }
    return Fail;
  }

  DtcCanSessionGuard guard(this);
  if (!guard.IsReady()) {
    if (json_mode) {
      writer->puts("{\"error\":\"CAN1 is not active or bus in error-passive state (vehicle asleep?)\",\"ecus\":[]}");
    } else {
      writer->puts("Error: CAN1 is not active or bus in error-passive state (vehicle asleep?)");
    }
    return Fail;
  }

  size_t start_idx = 0;
  size_t end_idx = kDtcEcuCount;
  if (single_ecu) {
    start_idx = (size_t)(single_ecu - kDtcEcus);
    end_idx = start_idx + 1;
  }

  size_t ecus_ok = 0;
  size_t total_dtcs = 0;
  size_t active_dtcs = 0;
  bool bus_aborted = false;

  if (json_mode) {
    writer->printf("{\"error\":null,\"ecus\":[");
  } else {
    ESP_LOGI(TAG, "DTC scan started (%s)", scan_all ? "all" : single_ecu->key);
    writer->printf("=== smart EQ DTC Scan (%s) ===\n", scan_all ? "All ECUs" : single_ecu->key);
  }

  for (size_t idx = start_idx; idx < end_idx; idx++) {
    const DtcEcuDef* ecu = &kDtcEcus[idx];
    uint8_t avail_mask = 0;
    std::vector<ParsedDtc> dtcs;
    int err = 0;
    std::string err_desc;
    bool ok = false;

    if (bus_aborted) {
      err = POLLSINGLE_TXFAILURE;
      err_desc = "Aborted (CAN bus error)";
    } else {
      ok = QueryEcuDtc(this, ecu, avail_mask, dtcs, err, err_desc);
      if (ok) {
        ecus_ok++;
        dtcs.erase(
          std::remove_if(dtcs.begin(), dtcs.end(),
            [this](const ParsedDtc& d) { return !ShouldDisplayDtcStatus(d.status); }),
          dtcs.end());
        total_dtcs += dtcs.size();
        for (const auto& d : dtcs) {
          if (d.status & 0x01) active_dtcs++;
        }
      } else if (err == POLLSINGLE_TXFAILURE &&
                 (!m_can1 || m_can1->m_mode != CAN_MODE_ACTIVE || m_can1->GetErrorState() >= CAN_errorstate_passive)) {
        bus_aborted = true;
      }
      if (idx + 1 < end_idx)
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }

    if (json_mode) {
      if (idx > start_idx) writer->printf(",");
      std::string ename = JsonEscape(ecu->name);
      std::string eerr = JsonEscape(err_desc.c_str());
      writer->printf(
        "{\"key\":\"%s\",\"name\":\"%s\",\"tx\":\"%03X\",\"rx\":\"%03X\","
        "\"ok\":%s,\"err\":\"%s\",\"mask\":\"%02X\",\"dtcs\":[",
        ecu->key, ename.c_str(), (unsigned)ecu->txid, (unsigned)ecu->rxid,
        ok ? "true" : "false", eerr.c_str(), (unsigned)avail_mask);
      for (size_t j = 0; j < dtcs.size(); j++) {
        const ParsedDtc& d = dtcs[j];
        char sae[16];
        char flags[96];
        FormatSaeDtc(d.dev_id, d.ftb, sae, sizeof(sae));
        FormatDtcStatusFlags(d.status, flags, sizeof(flags));
        std::string jdev = JsonEscape(d.dev_text);
        std::string jftb = JsonEscape(d.ftb_text);
        writer->printf(
          "%s{\"raw\":\"%04X%02X\",\"sae\":\"%s\",\"dev\":\"%s\",\"ftb\":\"%s\","
          "\"status\":\"%02X\",\"active\":%s,\"confirmed\":%s,\"pending\":%s,"
          "\"warning\":%s,\"flags\":\"%s\"}",
          (j > 0) ? "," : "",
          (unsigned)d.dev_id, (unsigned)d.ftb, sae, jdev.c_str(), jftb.c_str(),
          (unsigned)d.status,
          (d.status & 0x01) ? "true" : "false",
          (d.status & 0x08) ? "true" : "false",
          (d.status & 0x04) ? "true" : "false",
          (d.status & 0x80) ? "true" : "false",
          flags);
      }
      writer->printf("]}");
    } else {
      if (!ok) {
        writer->printf("[%s] %s (%03X/%03X): %s\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid, err_desc.c_str());
      } else if (dtcs.empty()) {
        writer->printf("[%s] %s (%03X/%03X): No DTCs (mask %02X)\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid, (unsigned)avail_mask);
      } else {
        writer->printf("[%s] %s (%03X/%03X): %u DTC(s) (mask %02X)\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid,
          (unsigned)dtcs.size(), (unsigned)avail_mask);
        for (size_t j = 0; j < dtcs.size(); j++) {
          const ParsedDtc& d = dtcs[j];
          char sae[16];
          char flags[96];
          FormatSaeDtc(d.dev_id, d.ftb, sae, sizeof(sae));
          FormatDtcStatusFlags(d.status, flags, sizeof(flags));
          writer->printf("  #%u %-8s (%04X%02X): %s - %s [status %02X: %s]\n",
            (unsigned)(j + 1), sae, (unsigned)d.dev_id, (unsigned)d.ftb,
            d.dev_text, d.ftb_text, (unsigned)d.status, flags);
        }
      }
    }
  }

  if (json_mode) {
    writer->printf("],\"summary\":{\"scanned\":%u,\"responded\":%u,\"total\":%u,\"active\":%u}}\n",
      (unsigned)(end_idx - start_idx), (unsigned)ecus_ok, (unsigned)total_dtcs, (unsigned)active_dtcs);
  } else {
    writer->printf("--- Summary: %u/%u ECUs responded, %u DTC(s) found (%u active) ---\n",
      (unsigned)ecus_ok, (unsigned)(end_idx - start_idx), (unsigned)total_dtcs, (unsigned)active_dtcs);
    writer->puts("Note: Every stored fault code is displayed here - this is completely normal, no need to panic!");
    writer->puts("If your car does not show any warning and you notice no malfunction, these faults only occurred very briefly and have no significance.");
  }

  return (ecus_ok > 0) ? Success : Fail;
}

OvmsVehicle::vehicle_command_t OvmsVehicleSmartEQ::CommandDtcExt(int verbosity, OvmsWriter* writer, const char* ecu_arg, const char* dtc_hex) {
  const DtcEcuDef* ecu = FindDtcEcu(ecu_arg);
  if (!ecu) {
    writer->printf("Error: unknown ECU '%s'\n", ecu_arg ? ecu_arg : "");
    return Fail;
  }

  uint8_t dtc_bytes[3] = {0};
  if (!ParseDtcHex(dtc_hex, dtc_bytes)) {
    writer->printf("Error: invalid DTC hex '%s' (expected 6 hex chars, e.g. 941355)\n", dtc_hex ? dtc_hex : "");
    return Fail;
  }

  if (!IsCANwrite()) {
    writer->puts("Error: CAN write access is disabled (enable [xsq] canwrite)");
    return Fail;
  }

  DtcCanSessionGuard guard(this);
  if (!guard.IsReady()) {
    writer->puts("Error: CAN1 is not active or bus in error-passive state (vehicle asleep?)");
    return Fail;
  }

  uint16_t dev_id = ((uint16_t)dtc_bytes[0] << 8) | dtc_bytes[1];
  uint8_t ftb = dtc_bytes[2];
  char sae[16];
  FormatSaeDtc(dev_id, ftb, sae, sizeof(sae));

  writer->printf("[%s] %s - DTC %s (%04X%02X): %s - %s\n",
    ecu->key, ecu->name, sae, (unsigned)dev_id, (unsigned)ftb,
    LookupDtcDeviceText(ecu, dev_id), LookupDtcFailureText(ftb));

  auto query_rec = [&](uint8_t rec_id, const char* label) {
    std::string req;
    req.push_back((char)0x19);
    req.push_back((char)0x06);
    req.push_back((char)dtc_bytes[0]);
    req.push_back((char)dtc_bytes[1]);
    req.push_back((char)dtc_bytes[2]);
    req.push_back((char)rec_id);
    std::string resp;
    int err = SendDtcPollRequest(ecu->txid, ecu->rxid, req, resp, 1150);
    if (err != 0) {
      writer->printf("  %-18s: not available (%s)\n", label,
        (err < 0) ? "timeout" : (OvmsPoller::PollResultCodeName(err) ? OvmsPoller::PollResultCodeName(err) : "NRC"));
      return;
    }
    // PollSingleRequest strips 59 06 -> resp: <dtc3> <status> <rec_id> <data...>
    if (resp.size() >= 6 && (uint8_t)resp[4] == rec_id) {
      uint8_t st = (uint8_t)resp[3];
      size_t dlen = resp.size() - 5;
      if (rec_id == 0x80 && dlen >= 3) {
        uint32_t km = ((uint32_t)(uint8_t)resp[5] << 16) | ((uint32_t)(uint8_t)resp[6] << 8) | (uint8_t)resp[7];
        writer->printf("  %-18s: %lu km (status %02X)\n", label, (unsigned long)km, (unsigned)st);
      } else if (dlen >= 1) {
        writer->printf("  %-18s: %u (status %02X)\n", label, (unsigned)(uint8_t)resp[5], (unsigned)st);
      } else {
        writer->printf("  %-18s: empty\n", label);
      }
    } else {
      writer->printf("  %-18s: unexpected response (%u bytes)\n", label, (unsigned)resp.size());
    }
  };

  query_rec(0x80, "Mileage");
  query_rec(0x81, "Aging Counter");
  query_rec(0x82, "Occurrence Counter");
  return Success;
}

OvmsVehicle::vehicle_command_t OvmsVehicleSmartEQ::CommandDtcClear(int verbosity, OvmsWriter* writer, const char* target) {
  bool clear_all = (target && strcasecmp(target, "all") == 0);
  const DtcEcuDef* single_ecu = clear_all ? nullptr : FindDtcEcu(target);

  if (!clear_all && !single_ecu) {
    if (writer)
      writer->printf("Error: unknown ECU '%s' (use 'xsq dtc list' or 'all')\n", target ? target : "");
    return Fail;
  }

  if (!mt_dts_clear || !mt_dts_clear->AsBool(false)) {
    if (writer)
      writer->puts("Error: DTC clear is disabled (set metric xsq.dts.clear = yes)");
    return Fail;
  }

  if (!IsCANwrite()) {
    if (writer)
      writer->puts("Error: CAN write access is disabled (enable [xsq] canwrite)");
    return Fail;
  }

  DtcCanSessionGuard guard(this);
  if (!guard.IsReady()) {
    if (writer)
      writer->puts("Error: CAN1 is not active or bus in error-passive state (vehicle asleep?)");
    return Fail;
  }

  size_t start_idx = clear_all ? 0 : (size_t)(single_ecu - kDtcEcus);
  size_t end_idx = clear_all ? kDtcEcuCount : (start_idx + 1);
  size_t cleared = 0;

  std::string req;
  req.push_back((char)0x14);
  req.push_back((char)0xFF);
  req.push_back((char)0xFF);
  req.push_back((char)0xFF);

  for (size_t idx = start_idx; idx < end_idx; idx++) {
    const DtcEcuDef* ecu = &kDtcEcus[idx];
    std::string resp;
    int err = SendDtcPollRequest(ecu->txid, ecu->rxid, req, resp, 1150);
    if (err == 0) {
      cleared++;
      ESP_LOGI(TAG, "DTC cleared on ECU %s (%03X/%03X)", ecu->key, (unsigned)ecu->txid, (unsigned)ecu->rxid);
      if (writer)
        writer->printf("[%s] %s (%03X/%03X): DTCs cleared\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid);
    } else if (err == POLLSINGLE_TXFAILURE) {
      if (writer)
        writer->printf("[%s] %s (%03X/%03X): TX failure (CAN bus error)\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid);
      if (!m_can1 || m_can1->m_mode != CAN_MODE_ACTIVE || m_can1->GetErrorState() >= CAN_errorstate_passive) {
        if (writer)
          writer->puts("Aborting remaining ECUs: CAN1 not active or in error-passive state");
        break;
      }
    } else if (err < 0) {
      if (writer)
        writer->printf("[%s] %s (%03X/%03X): timeout / no response\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid);
    } else {
      const char* nrc = OvmsPoller::PollResultCodeName(err);
      if (writer)
        writer->printf("[%s] %s (%03X/%03X): failed (NRC %02X%s%s)\n",
          ecu->key, ecu->name, (unsigned)ecu->txid, (unsigned)ecu->rxid,
          err, nrc ? " " : "", nrc ? nrc : "");
    }
    if (idx + 1 < end_idx)
      vTaskDelay(20 / portTICK_PERIOD_MS);
  }

  return (cleared > 0) ? Success : Fail;
}
