=======================
smart ED/EQ Gen.4 (453)
=======================

Vehicle Type: **SQ**

.. warning::
  **Potential HV battery contactor cycle counter glitch on smart 453 (smart ED/EQ Gen.4)**
  
  smart/Mercedes have documented that the use of third-party OBD devices
  on the smart 453 (model variants 453.091/391/491) may impair the
  contactor ageing counter of the high-voltage battery, causing the
  counter to reset to "0" within a short period. When this occurs the
  HV contactors will no longer engage and the vehicle will be
  undriveable. smart/Mercedes also state that this voids the warranty
  and goodwill entitlement on the HV battery.

  There is `at least one reported case <https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3/issues/1405>`_
  of this fault occurring on a smart 453 with OVMS installed, although the community has not yet
  conclusively established whether OVMS specifically triggers this
  behaviour, or whether it is a more general response to permanently-installed
  OBD devices or just incidental behaviour. The recoverable fix is a BMS counter reset
  (performed by specialist workshops in Europe); full HV battery
  replacement is *not* required for this fault.

  Users of the smart 453 should weigh this guidance carefully before
  installing OVMS. If you choose to proceed, consider monitoring the
  contactor cycle count via ``xsq hvcycles`` and disconnecting the
  module if any unexpected change is observed.

  References:

  * `smart EMOTION forum: BMS glitch for contactor switching cycles
    <https://www.smart-emotion.de/forum/thread/4407-bms-glitch-for-contactor-switching-cycles/>`_
  * `GitHub issue #1405
    <https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3/issues/1405>`_
  * `Documented case and repair walkthrough (YouTube)
    <https://www.youtube.com/watch?v=9ln-2q_ExEQ>`_


The smart BMS counts down remaining contactor cycles from 200,000 down to zero. When zero is reached,
the BMS shuts down HV battery access permanently and asks for replacement. Normal usage results
in single contactor counts per HV battery activation (i.e. driving, charging, preconditioning,
12V maintenance charges), amounting to just a couple of counts per day depending on the actual
vehicle use.

The **BMS glitch manifests** as an unbased sudden high counter decrement, usually by a multiple of 1,000.
This happens within seconds, there is no physical relay activation involved, it's a purely
internal counter register value change.

The glitch is triggered by an unknown condition, most probably a combination of multiple factors,
potentially involving some combination of add-on devices and BMS versions, but also potentially
just an internal/hidden fault occurring randomly.

**Beginning with release 3.3.006**, the module offers **monitoring and alerting** for this. The contactor
cycle counter is read (when polling is enabled) and provided via metric ``xsq.bms.contactor.cycles``,
and in readable text report form by command ``xsq hvcycles``. In the Android App, the cycle
counter can be displayed by a long press on "Service".

If a very low remaining cycle count is read, or if a counter change of at least 100 cycles
is detected between two readings, the module will sent an alert notification. In the latter
case, as a safety measure CAN polling will be automatically disabled, so you need to re-enable
it to get further readings.

**Historical data** on the contactor counter decrements is collected on and can be downloaded from
a V2 server in table ``XSQ-BMS-ContactorLog``. If only using V3/MQTT, please consider setting
up a V2 connection as well, to collect the data. Another option is to run an MQTT recorder
saving all contactor log messages received.

**When encountering the issue**: please send your contactor log along with the alerts to the smart
maintainer(s) for analysis. Please include all info on other devices plugged in or installed, even
dumb devices connected to the 12V system. If enough cases can be collected, there may be a chance
to narrow down potential triggers.


----------------
Support Overview
----------------

=========================== ==============
Function                    Support Status
=========================== ==============
Hardware                    OVMS v3 (or later)

Vehicle Cable               OBD-II to DB9 Data Cable for OVMS (1441200 right, or 1139300 left)
GSM Antenna                 1000500 Open Vehicles OVMS GSM Antenna (or any compatible antenna)
GPS Antenna                 1020200 Universal GPS Antenna (SMA Connector) (or any compatible antenna)
SOC Display                 Yes
SOH Display                 Yes
Range Display               Yes
GPS Location                Yes (from modem module)
Speed Display               Yes
Temperature Display         Yes (External Temp and Battery)
BMS v+t Display             only Cell Volts atm.
TPMS Display                Yes pressure & enable at TPMS settings -> temperature / battery low & sensor is missing (TPMS alert)
Charge Status Display       Yes
Charge Interruption Alerts  No
Charge Control              No
Cabin Pre-heat/cool Control Yes (only 5/10/15 Minutes Pre-heat/cool and timebased Pre-heat/cool App/Web, no Temperature control and SoC > 30% needed)
Lock/Unlock Vehicle         No (not really Implementet, only when the car is open, you can close it. But the lock indicator shows unlocked!)
Valet Mode Control          No
Maintenance Reminders       Yes
12V Battery Monitoring      Yes (trickle charging 12V battery)
DDT4all simple Support      Yes (a List of all possible commands at www.smart-EMOTION.de)
=========================== ==============

-------------------------
Known Issues
-------------------------
- *HV battery contactor cycle counter glitch (smart 453):* see the
  warning above. smart/Mercedes' documentation identifies the use of
  third-party OBD devices as a risk factor for premature reset of the
  HV battery contactor ageing counter. At least one OVMS user has
  experienced this fault. Cause-effect is not conclusively established
  in the community, but installing OVMS on a smart 453 carries the risk
  of HV battery warranty voidance per the manufacturer's stated position.
- Lock/Unlock: The Lock/Unlock function is not really implemented. You can only lock the car when it is open, car is not secured locked.
- Valet Mode: Not implemented.
- Charge Control: Not implemented.

------------------------------
Using Cabin Precond-heat/cool:
------------------------------

Only 5 Minutes preconditioning are implementet by Vehicle

 Shell commands:

 - **climatecontrol on** = 5 Minutes
 - **homelink 1** = 5 Minutes
 - **homelink 2** = 10 Minutes, auto restart after 5 Minutes
 - **homelink 3** = 15 Minutes, auto restart after 5 and 10 Minutes
 - **xsq climate [minutes]** = 5, 10 up to 30 Minutes, auto restart preconditioning after every 5 Minutes

::

   For Timebased Pre-heat/cool you can use the Android App or Web UI.


------------------------------
Trickle charging 12V battery:
------------------------------

If a 12V undervoltage warning is triggered while the vehicle is parked, OVMS initiates a trickle-charging process for the 12V battery by activating the Preconditioning system for the configured duration (default: 10 minutes, configurable from 5 to 30 minutes in 5-minute steps).

Key requirements:

- **HV SoC > 30%** is required to allow preconditioning.
- **CAN bus write access** must be enabled (e.g. Mode "On" or "Car Off").

**Safety Lockout:**

If the 12V warning occurs three times within 24 hours, trickle charging is automatically deactivated until reset or until 24 hours have passed, preventing repeated stress and deep discharge cycles on a failing 12V battery.

**Web UI Configuration & Status (Vehicle → Trickle Charge / ``/xsq/trickle``):**

The dedicated web page provides monitoring, settings, and manual controls:

- **Status & Monitoring:** Displays live 12V battery voltage, alert state, trickle charging status (Active/Inactive), 24h cycle counter (with lockout warning), activation timestamps within 24h, voltage at last activation, 12V undervoltage measurement history, HV battery SoC, contactor cycle changes within 1h, and CAN write mode.
- **Configuration:**
  - *Enable trickle 12V charging* (``[xsq] 12v.charge``, default: yes).
  - *Trickle charge duration* (``[xsq] 12v.trickle.time``, 5–30 min in 5 min steps, default: 10 min).
  - *12V Reference Voltage* (``[vehicle] 12v.ref``, 12.20–13.05 V, default: 12.60 V).
  - *12V Alert Threshold* (``[vehicle] 12v.alert``, 0.50–2.50 V, default: 1.60 V).
  - *Start 12V trickle charge at* (``[xsq] 12v.trickle.charging``, 11.50–12.50 V, default: 12.00 V).
  - *12V charge threshold* (``[xsq] 12v.chg.threshold``, 12.70–14.30 V, default: 13.10 V, also available in ``/xsq/adc``).
  - *Park Time Trickle Charge:*
    - *Trickle after park days* (``[xsq] 12v.trickle.park.days``, 0 = disabled, 1–60 days, default: 0).
    - *Scheduled time* (``[xsq] 12v.trickle.park.time``, local time ``HH:MM``, default: ``12:00``).
    - *Park trickle duration* (``[xsq] 12v.trickle.park.duration``, 5 / 10 / 15 / 20 / 25 / 30 min, default: 10 min).
    - When triggered, the current park time is stored as a marker so the next cycle triggers again after the configured number of days. Turning the vehicle on resets the marker.
- **Manual Actions:**
  - **Reset 24h Counter:** Clears the 24-hour activation count and unlocks trickle charging if deactivated by the safety limit.
  - **Start Trickle Charge Now:** Immediately initiates a preconditioning cycle to recharge the 12V battery.

 Shell command:
  - **xsq trickle [minutes]** = 5, 10 up to 30 Minutes, auto restart preconditioning after every 5 Minutes
  - **xsq settrickle [<days>/<HH:MM>[/<duration>] | 0]** = Show or configure park-time 12V trickle charging (e.g. ``xsq settrickle 7/12:00`` or ``xsq settrickle 7/12:00/15``)

-------------------------
Vehicle shell commands:
-------------------------
=========================== ==============
Command                     description
=========================== ==============
xsq mtdata                  maintenance data
xsq ddt4all <number>        Execute DDT4all command by number
xsq ddt4list                List all available DDT4all commands (see below for details)
xsq canwrite <params>       Send custom CAN command (see below for details)
xsq calcadc [voltage]       Recalculate ADC factor (optional: 12V voltage override)
xsq wakeup                  Wake up the car
xsq ed4scan                 Output ED4scan-like BMS diagnostic data (also available in Web UI: Vehicle → ED4scan Data / ``/xsq/ed4scan``)
xsq dtc                     Scan all supported ECUs for Diagnostic Trouble Codes (UDS 0x19) with decoded fault text (also available in Web UI: Vehicle → DTC Scanner / ``/xsq/dtc``)
xsq dtc read [ecu|all]      Read and decode DTCs from one ECU (key, alias, or CAN ID) or all ECUs
xsq dtc list                List all 16 supported smart EQ ECUs with TX/RX CAN IDs and DTC counts
xsq dtc ext <ecu> <dtc>     Read extended DTC data (mileage, aging and occurrence counter via UDS ``1906``)
xsq dtc clear <ecu|all>     Clear stored DTCs (UDS ``14FFFFFF``) on one ECU or all ECUs
xsq dtc json [ecu|all]      Output decoded DTC scan results as JSON
xsq preset                  Apply smart EQ config preset
xsq default                 Set smart EQ config to default values
xsq tpms stat               Show smartEQ TPMS status incl. battery & missing
xsq tpms setdummy           Set TPMS dummy value for testing
xsq show start              Show OBD trip start data
xsq show reset              Show OBD trip total data
xsq show counter            Show vehicle trip counter
xsq show total              Show vehicle trip total data
xsq trickle [minutes]       Start 12V trickle charging (optional minutes: 5-30)
xsq settrickle [args]       Show/configure park-time 12V trickle charging (<days>/<HH:MM>[/<duration>] | 0)
xsq climate [minutes]       Start pre-conditioning / climate control (optional minutes: 5-30)
=========================== ==============

-------------------------
Vehicle metrics:
-------------------------

=========================== ==============
Metric                      description
=========================== ==============
xsq.v.bat.serial                       Battery serial number (hex string)
xsq.v.energy.used                      Energy used since mission start [kWh]
xsq.v.energy.recd                      Energy recovered since mission start [kWh]
xsq.v.aux.consumption                  Auxiliary consumption since mission start [kWh]
xsq.v.bat.consumption.worst            Worst average consumption [kWh/100km]
xsq.v.bat.consumption.best             Best average consumption [kWh/100km]
xsq.v.charge.bcb.power                 BCB power from mains [W]
xsq.v.reset.time                       Trip time (reset) [hh:mm]
xsq.v.reset.consumption                Average trip consumption (reset) [kWh/100km]
xsq.v.reset.distance                   Trip distance (reset) [km]
xsq.v.reset.energy                     Trip energy consumption (reset) [kWh]
xsq.v.reset.speed                      Average trip speed (reset) [km/h]
xsq.v.start.time                       Time since start [hh:mm]
xsq.v.start.distance                   Trip distance since start [km]
xsq.adc.factor                         Current ADC factor for 12V calculation [float]
xsq.adc.factor.history                 Last calculated ADC factors (ring buffer)
xsq.poll.state                         Current poll state (OFF/ON/RUNNING/CHARGING)
xsq.ed4.values                         ED4scan: number of cells to show
xsq.ddt4all.canbyte                    DDT4all CAN response bytes [hex string]
xsq.odometer.start                     Odometer at trip start [km]
xsq.odometer.start.total               Odometer at total trip start [km]
xsq.odometer.trip                      Current trip distance [km]
xsq.odometer.trip.total                Total trip distance [km]
xsq.obd.charge.duration                OBD charge duration [min]
xsq.obd.mt.day.prewarn                 Maintenance pre-warning days [days]
xsq.obd.mt.day.usual                   Usual maintenance interval [days]
xsq.obd.mt.km.usual                    Usual maintenance interval [km]
xsq.obd.mt.level                       Maintenance level status
xsq.tpms.lowbatt                       TPMS low battery status vector
xsq.tpms.missing                       TPMS missing transmission status vector
xsq.tpms.dummy                         Dummy pressure for TPMS alert testing [kPa]
xsq.bcm.state                          BCM vehicle state
xsq.bcm.gen.mode                       BCM generator mode
xsq.evc.hv.energy                      EVC HV energy [kWh]
xsq.evc.12V.dcdc.act.req               DCDC active request [bool]
xsq.evc.12v.dcdc                       EVC 12V system values vector: [0]=dcdc_volt_req(V), [1]=dcdc_volt(V), [2]=dcdc_power(W), [3]=usm_volt(V), [4]=batt_volt(V), [5]=batt_volt_req(V), [6]=dcdc_amps(A), [7]=dcdc_load(%)
xsq.evc.traceability                   EVC frame traceability information [string] 
xsq.obl.fastchg                        Fast charge active [bool]
xsq.obl.volts                          OBL voltage phases vector [V]
xsq.obl.amps                           OBL current phases vector [A]
xsq.obl.power                          OBL power phases vector [kW]
xsq.obl.misc                           OBL miscellaneous data vector: [0]=freq(Hz), [1]=ground_resistance(Ohm), [2]=max_current(A), [3]=dc_current(mA), [4]=hf10kHz_current(mA), [5]=hf_current(mA), [6]=lf_current(mA)
xsq.obl.leakdiag                       OBL leakage diagnostic status
xsq.bms.prod.data                      BMS production data formatted (serial, MM/YYYY)
xsq.bms.temps                          BMS temperature sensors vector [°C]
xsq.bms.voltages                       BMS voltage values vector: [0]=cell_min(V), [1]=cell_max(V), [2]=cell_mean(V), [3]=cell_sum(V), [4]=pack_volt(V), [5]=traction_link_volt(V), [6]=12v_bms_clamp30(V), [7]=Open Circuit 12V(V)
xsq.bms.contactor.cycles               HV contactor cycles vector: [0]=max, [1]=now, [2]=consumed, [3]=diff, [4]=1h_count - persistent
xsq.bms.soc.values                     SOC values vector [0]=kernel, [1]=real, [2]=min, [3]=max, [4]=display [%]
xsq.bms.soc.recal.state                SOC recalibration state
xsq.bms.soh                            State of Health [%]
xsq.bms.cap                            BMS capacity values vector: [0]=usable_max(Ah), [1]=init(Ah), [2]=estimate(Ah), [3]=loss_pct(%), [4]=usable_capacity(Ah)
xsq.bms.mileage                        Battery mileage [km]
xsq.bms.energy.nominal                 Nominal battery energy [kWh]
xsq.bms.voltage.state                  Voltage state description
xsq.bms.cell.resistance                Cell resistance values vector
xsq.bms.batt.power                     Battery power [kW]
xsq.bms.contact                        HV contactor state text
xsq.bms.ev.mode                        EV mode text
xsq.bms.interlock.hvplug               HV plug interlock status [bool]
xsq.bms.interlock.service              Service interlock status [bool]
xsq.bms.fusi                           FUSI mode text
xsq.bms.safety                         Safety mode text
xsq.bms.id.ident.data                  BMS Identification: PartNo|Supplier|DiagV|HW|SW|basicPart|Ed|Cal
xsq.bms.id.part.no                     BMS Part Number (PartNumber.LowerPart)
xsq.bms.id.hw.version                  BMS Hardware Version (HardwareNumber.LowerPart)
xsq.bms.id.sw.version                  BMS Software Version (SoftwareNumber hex)
xsq.bms.id.basic.parts                 BMS BasicPartList (PN/HW/Approval hex)
xsq.bms.id.mfr                         BMS Manufacturer Identification Code
xsq.12v.trickle.count                  12V trickle charge counted in 24h, reset to 0 after 24h. Alert if count == 3 in 24h [count] - persistent
xsq.12v.undervolt.history              12V undervoltage history vector (<12V>)
xsq.dts.active                         Show DTCs with status ``active`` (default: ``yes``) [bool]
xsq.dts.thisCycle                      Show DTCs with status ``thisCycle`` (default: ``no``) [bool]
xsq.dts.pending                        Show DTCs with status ``pending`` (default: ``no``) [bool]
xsq.dts.confirmed                      Show DTCs with status ``confirmed`` (default: ``no``) [bool]
xsq.dts.notCompClear                   Show DTCs with status ``notCompClear`` (default: ``no``) [bool]
xsq.dts.failedSinceClear               Show DTCs with status ``failedSinceClear`` (default: ``no``) [bool]
xsq.dts.notCompCycle                   Show DTCs with status ``notCompCycle`` (default: ``no``) [bool]
xsq.dts.warningLamp                    Show DTCs with status ``warningLamp`` (default: ``no``) [bool]
xsq.dts.none                           Show DTCs with status ``none`` (0x00, default: ``no``) [bool]
xsq.dts.clear                          Allow clearing DTCs via ``xsq dtc clear`` (default: ``no``) [bool]
=========================== ==============

------------------------------------------------
12V charging threshold ([xsq] 12v.chg.threshold):
------------------------------------------------

The configuration parameter ``[xsq] 12v.chg.threshold`` (default: ``13.10`` V) defines the
12V voltage threshold used to detect active 12V charging and stable DC-DC converter output:

- **12V charging state detection:** ``Is12VchargeEQ()`` considers 12V charging active when
  ``v.b.12v.voltage`` or (with active CAN polling) ``v.c.12v.voltage`` reaches or exceeds
  ``[xsq] 12v.chg.threshold`` (in addition to the CAN 12V charging flag). This state drives
  ``v.e.charging12v``, ``v.e.aux12v``, DCDC logging, and 12V undervoltage alert handling.
- **12V ADC calibration:** Automatic ADC factor checks/recalibration, the ``xsq calcadc``
  shell command, and the ADC web UI pre-fill (``/xsq/adc``) require the CAN/DCDC 12V voltage
  to be at or above ``[xsq] 12v.chg.threshold`` before accepting it as a stable calibration
  reference.

The threshold can be configured persistently via the **12V charge threshold** slider (12.70–14.30 V)
in both **ADC Calc** (``/xsq/adc``) and **12V trickle charge** (``/xsq/trickle``) in the web UI,
or via ``config set xsq 12v.chg.threshold <V>``.

-------------------------
Using xsq ddt4all:
-------------------------
**Syntax:**
  xsq ddt4all <number>

**Parameters:**
 ``number`` - DDT4all command number from the list

**Examples:**
  xsq ddt4all 42

**Output example:**
  Executing DDT4all command number: 42
    
-------------------------
Using xsq canwrite:
-------------------------
The ``xsq canwrite`` command allows sending custom CAN commands directly to the vehicle.

**Requirements:**

- CAN write access must be enabled: ``config set xsq canwrite yes``
- DDT4all session must be active: ``xsq ddt4all 999``   // activates for 5 minutes
- Command cooldown: 10 seconds between executions

**Syntax:**

  xsq canwrite <txid,rxid,hexbytes[,reset,wakeup]>

**Parameters:**

- ``txid`` - Transmit CAN ID (hex, with or without 0x prefix)
- ``rxid`` - Receive CAN ID (hex, with or without 0x prefix)
- ``hexbytes`` - Hex data bytes to send (multiple bytes separated by /)
- ``reset`` - (optional) Reset CAN session after command (default: false)
- ``wakeup`` - (optional) Wake up vehicle before command (default: true)

**Examples:**

  **Single command**
   xsq canwrite 745,765,3B5880,false,true
    
  **Multiple data bytes (open tailgate 5x)**
    xsq canwrite 745,765,300500/300500/300500/300500/300500,false,true
    
  **Indicator 5x on**
    xsq canwrite 0x745,0x765,2E012100/2E012100

**Output example:**
::

    Sending CAN command:
      txid:    0x745
      rxid:    0x765
      data:    30082002 / 30082002
      reset:   false
      wakeup:  true
    Command executed successfully


-------------------------
Diagnostic Trouble Codes (DTC)
-------------------------

The ``xsq dtc`` command and the **DTC Scanner** web UI page (Vehicle → DTC Scanner / ``/xsq/dtc``)
read, decode, and clear UDS Diagnostic Trouble Codes (ISO 14229 service ``0x19`` / ``0x14``)
across 16 smart 453 EQ ECUs using built-in ECU fault descriptions and failure type tables.

**Requirements:**

- CAN write access must be enabled (``[xsq] canwrite``, ``canwrite.caron``, or ``canwrite.caroff``).
- Clearing DTCs additionally requires setting metric ``xsq.dts.clear`` to ``yes``
  (``metrics set xsq.dts.clear yes``).
- By default, ``xsq dtc read`` / ``xsq dtc json`` / ``/xsq/dtc`` only display entries with
  status ``active`` (``xsq.dts.active = yes``). Other status flags (``thisCycle``,
  ``pending``, ``confirmed``, ``notCompClear``, ``failedSinceClear``, ``notCompCycle``,
  ``warningLamp``, ``none``) are hidden by default and can be shown by setting
  ``metrics set xsq.dts.<status_flag_text> yes``.
- If the vehicle is asleep, OVMS wakes the bus automatically; ignition-only ECUs (e.g. EPS,
  PEB/INV, SCU, ACC) only respond when the vehicle is turned on, and optional ECUs not fitted
  to the vehicle report a timeout.

**Supported ECUs (``xsq dtc list``):**

``BMS`` (``79B``/``7BB``), ``EVC`` (``7E4``/``7EC``), ``INV``/``PEB`` (``75A``/``77E``),
``OBL``/``BCB`` (``792``/``793``), ``BCM`` (``745``/``765``), ``CLU``/``CLUSTER`` (``743``/``763``),
``CLIM``/``HVAC`` (``744``/``764``), ``EPS`` (``742``/``762``), ``SCU`` (``79D``/``7BD``),
``BIC``/``MIU`` (``714``/``734``), ``HU`` (``747``/``767``), ``VSP`` (``73F``/``761``),
``WSU`` (``7C6``/``7D1``), ``TCU``/``DCM`` (``7CA``/``7DA``), ``ACC`` (``75D``/``77D``),
``CSHV``/``RSAT4`` (``78A``/``7D7``).

**Shell Commands:**

- ``xsq dtc`` or ``xsq dtc read [ecu|all]`` — Query all 16 ECUs (or a single ECU by key,
  alias, or hex CAN ID) and display SAE codes (e.g. ``U0001-87``), raw 3-byte codes,
  device fault descriptions, failure types, and decoded UDS status flags.
- ``xsq dtc list`` — List supported ECUs and their TX/RX CAN IDs without sending CAN frames.
- ``xsq dtc ext <ecu> <dtc_hex>`` — Query UDS extended data (``1906``) for a 6-digit hex
  DTC (mileage ``0x80``, aging counter ``0x81``, occurrence counter ``0x82``).
- ``xsq dtc clear <ecu|all>`` — Clear diagnostic trouble codes (``14FFFFFF``) on one or all ECUs.
- ``xsq dtc json [ecu|all]`` — Output the scan result in JSON format (used by ``/xsq/dtc``).

**Example:**

::

    OVMS# xsq dtc read CLU
    === smart EQ DTC Scan (CLU) ===
    [CLU] Cluster (Instrument) (743/763): 3 DTC(s) (mask FB)
      #1 U0001-87 (C00187): Lost CAN communication or BUS OFF - missing message [status A8: confirmed, failedSinceClear, warningLamp]
      #2 U0001-88 (C00188): Lost CAN communication or BUS OFF - bus off [status A8: confirmed, failedSinceClear, warningLamp]
      #3 B1413-55 (941355): Error configuration - not configured [status A8: confirmed, failedSinceClear, warningLamp]
    --- Summary: 1/1 ECUs responded, 3 DTC(s) found (0 active) ---

    OVMS# xsq dtc ext CLU 941355
    [CLU] Cluster (Instrument) - DTC B1413-55 (941355): Error configuration - not configured
      Mileage           : 12345 km (status A8)
      Aging Counter     : 0 (status A8)
      Occurrence Counter: 1 (status A8)


-------------------------
GPS history log
-------------------------

When the smart EQ user enables the optional GPS history log in the vehicle web settings,
``SendGPSLog()`` emits a notify record of type ``XSQ-GPS-Log``. This log is only generated
when the vehicle is on, GPS lock is valid, and the relevant values changed since the last send.
The record format is:

::

   XSQ-GPS-Log,<odometer_0.1km>,86400,<latitude>,<longitude>,<altitude_m>,<heading_deg>,<speed_kmh>,<gpslock>,<latitude_age_s>,<network_quality>,<bat_power_kw>,<bat_energy_used_kwh>,<bat_energy_recd_kwh>,<bat_current_a>

The data fields are:

* ``odometer_0.1km``: current odometer value in tenths of a kilometer
* ``86400``: retention/validity period in seconds for the V2 history record
* ``latitude`` / ``longitude``: GPS position in decimal degrees, precision 6
* ``altitude_m``: altitude in meters
* ``heading_deg``: vehicle heading in degrees
* ``speed_kmh``: vehicle speed in km/h
* ``gpslock``: boolean GPS lock indicator (1 = locked, 0 = not locked)
* ``latitude_age_s``: age of the last valid latitude data in seconds
* ``network_quality``: current network signal quality / modem quality indicator
* ``bat_power_kw``: battery power in kW
* ``bat_energy_used_kwh``: energy used since trip start in kWh
* ``bat_energy_recd_kwh``: recovered energy since trip start in kWh
* ``bat_current_a``: battery current in amperes

This record contains location data and vehicle power/energy data, so it is considered
privacy-sensitive. For that reason the feature is disabled by default and must be
explicitly enabled by the user in the smart EQ web UI.


-------------------------
ADC factor history log
-------------------------

Whenever the 12V ADC calibration factor is recalculated and stored (either automatically during
12V charging or manually via ``xsq calcadc``), ``ReCalcADCfactor()`` emits a data notification
on subtype ``xsq.adc.log.factor`` of type ``XSQ-ADC-FactorLog``. The record format is:

::

   XSQ-ADC-FactorLog,1,2592000,<adc_factor_new>,<adc_factor_prev>

The data fields are:

* ``1``: record format version
* ``2592000``: retention/validity period in seconds (30 days) for the V2 history record
* ``adc_factor_new``: newly calculated 12V ADC calibration factor (precision 3)
* ``adc_factor_prev``: previous 12V ADC calibration factor (precision 3)


-------------------------------
12V undervoltage history log
-------------------------------

When a 12V undervoltage alert is triggered or cleared, ``smart12VHistory()`` records the voltage
in ``xsq.12v.undervolt.history`` and emits a data notification on subtype
``xsq.12v.log.undervoltage`` of type ``XSQ-12V-undervoltagelog``. The record format is:

::

   XSQ-12V-undervoltagelog,1,2592000,<12v_voltage>,<usm_12v>,<bms_12v>

The data fields are:

* ``1``: record format version
* ``2592000``: retention/validity period in seconds (30 days) for the V2 history record
* ``12v_voltage``: module 12V system voltage from ``v.b.12v.voltage`` in V (precision 2)
* ``usm_12v``: 12V USM voltage from ``xsq.evc.12v.dcdc[3]`` in V (precision 2)
* ``bms_12v``: 12V BMS clamp 30 voltage from ``xsq.bms.voltages[6]`` in V (precision 2)


-------------------------
DCDC charging history log
-------------------------

When DCDC logging is enabled and the 12V DCDC converter is actively charging, ``smartDCDCHistory()``
emits a periodic (every 60 seconds) data notification on subtype ``xsq.dcdc.log.charging`` of type
``XSQ-DCDC-charging``. The record format is:

::

   XSQ-DCDC-charging,1,864000,<12v_voltage>,<dcdc_volt>,<dcdc_volt_req>,<dcdc_load_pct>,<dcdc_power_w>,<dcdc_current_a>

The data fields are:

* ``1``: record format version
* ``864000``: retention/validity period in seconds (10 days) for the V2 history record
* ``12v_voltage``: module 12V system voltage from ``v.b.12v.voltage`` in V (precision 2)
* ``dcdc_volt``: DCDC 12V output voltage from ``xsq.evc.12v.dcdc[1]`` in V (precision 2)
* ``dcdc_volt_req``: DCDC requested voltage from ``xsq.evc.12v.dcdc[0]`` in V (precision 2)
* ``dcdc_load_pct``: DCDC converter load from ``xsq.evc.12v.dcdc[7]`` in % (precision 2)
* ``dcdc_power_w``: DCDC converter power from ``xsq.evc.12v.dcdc[2]`` in W (precision 0)
* ``dcdc_current_a``: DCDC converter current from ``xsq.evc.12v.dcdc[6]`` in A (precision 2)


--------------------------------
BMS contactor cycle history log
--------------------------------

Whenever the remaining HV battery contactor cycle counter changes between two BMS readings,
``PollReply_BMS_HVContactorCycles()`` emits a data notification on subtype
``xsq.bms.log.contactor`` of type ``XSQ-BMS-ContactorLog``. The record format is:

::

   XSQ-BMS-ContactorLog,5,2592000,<cycles_max>,<cycles_prev>,<cycles_now>,<cycles_diff>,<odometer_km>,<bms_mileage_km>,<can_soc_pct>,<can_soh_pct>,<usm_12v>,<contactor_state>,<bms_prod_data>,<bat_serial>,<evc_traceability>,<tcc_12v_24h>,<cchanges_1h>,<bms_id_data>

The data fields are:

* ``5``: record format version
* ``2592000``: retention/validity period in seconds (30 days) for the V2 history record
* ``cycles_max``: maximum contactor cycles (typically 200,000)
* ``cycles_prev``: previous remaining contactor cycle count
* ``cycles_now``: current remaining contactor cycle count
* ``cycles_diff``: contactor cycles decremented since previous reading (``cycles_prev - cycles_now``)
* ``odometer_km``: vehicle odometer in km (precision 1)
* ``bms_mileage_km``: BMS internal mileage from ``xsq.bms.mileage`` in km (precision 0)
* ``can_soc_pct``: CAN battery state of charge in % (precision 1)
* ``can_soh_pct``: CAN battery state of health in % (precision 0)
* ``usm_12v``: 12V USM voltage from ``xsq.evc.12v.dcdc[3]`` in V (precision 2)
* ``contactor_state``: HV contactor state text from ``xsq.bms.contact``
* ``bms_prod_data``: MP-encoded BMS production data from ``xsq.bms.prod.data``
* ``bat_serial``: battery serial number from ``xsq.v.bat.serial``
* ``evc_traceability``: MP-encoded EVC traceability data from ``xsq.evc.traceability``
* ``tcc_12v_24h``: 12V trickle charge count within the last 24 hours from ``xsq.12v.trickle.count``
* ``cchanges_1h``: number of contactor cycle changes within the last hour from ``xsq.bms.contactor.cycles[4]``
* ``bms_id_data``: MP-encoded BMS identification data from ``xsq.bms.id.ident.data``

