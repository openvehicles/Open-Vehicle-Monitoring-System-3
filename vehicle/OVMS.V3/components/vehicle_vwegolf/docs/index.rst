
=========
VW e-Golf
=========

Vehicle Type: **VWEG**

This vehicle type supports the VW e-Golf. OVMS connects to the J533 gateway module. We recommend a harness adapter
that connects to the existing connector.

-------
Adapter
-------

The adapter connects to the harness connector of the J533 gateway. It gives OVMS access to three CAN buses:

======================= ======== ================ =============================================================
Bus                     OVMS bus DB9 pins (H / L) Use
======================= ======== ================ =============================================================
Comfort CAN (KCAN)      can3     8 / 6            Data while the car is awake, and all commands
Powertrain CAN (FCAN)   can2     5 / 4            Battery current / voltage, charge data (listen-only)
OBD CAN                 can1     7 / 2            Battery and charger data (optional)
======================= ======== ================ =============================================================

While the car is awake, the gateway also sends the powertrain data on KCAN. On some cars, it does not send the
battery current and voltage (0x191) there. Thus OVMS always takes this frame from FCAN. During an AC charge, KCAN can
go to sleep. OVMS then takes the charge data listed in `Charging While KCAN Sleeps`_ from FCAN. For the OBD CAN, see
`OBD Diagnostics (optional)`_.

The adapter is an extension of the car harness. All pins are connected straight through. The CAN pairs are
twisted pairs (for example from CAT6 cable). The part number of the connector is VW 8E0972420. Buy the male and the
female connector.

.. image:: j533_to_ovms.svg

.. image:: adapter.jpg
    :width: 480px

------------
Installation
------------

You do not have to remove trim parts. The J533 gateway module is under the steering wheel, above the pedals.

.. image:: installing_position.jpg
    :width: 480px

.. image:: gateway.jpg
    :width: 480px

1. Lie face-up under the dashboard. Find the gateway module with its red connector.
2. Disconnect the red connector.
3. Connect the adapter between the red connector and the gateway module.
4. Connect the OVMS module to the adapter.
5. Put the OVMS module in a safe position in the dashboard.

-------------------
Basic Configuration
-------------------

Select the VW e-Golf vehicle module. OVMS shows data when the car is awake.

To use the optional OBD diagnostics:

1. Make sure that the OBD CAN is connected to can1 (see `Adapter`_).
2. Read the warning about the anti-theft alarm in `OBD Diagnostics (optional)`_.
3. Enter ``config set xvg obd.enable yes``.
4. Charge the car for a minimum of 10 minutes.
5. Enter ``xvg obd status``. Make sure that "Battery health" shows a capacity in Ah.

If ``xvg.b.variant`` shows 0, set the battery variant (see `Battery Variant`_).

----------------
Support Overview
----------------

=========================== ==============
Function                    Support Status
=========================== ==============
Hardware                    Any OVMS v3 (or later) module. Vehicle support: 2014–2021
Vehicle Cable               Harness adapter for the J533 gateway module (see `Adapter`_)
GSM Antenna                 1000500 Open Vehicles OVMS GSM Antenna (or compatible)
GPS Antenna                 1020200 Universal GPS Antenna (or compatible)
SOC Display                 Yes
Range Display               Yes (see `Range`_)
Cabin Pre-heat/cool Control Yes (see `Cabin Climate Control`_)
GPS Location                Yes, from the car (see `GPS`_)
Speed Display               Yes
Temperature Display         Yes (see `Temperatures`_)
BMS v+t Display             Yes, with the OBD diagnostics (see `Cells and Modules`_)
TPMS Display                No
Charge Status Display       Yes (see `Climate and Charge Status`_)
Charge Interruption Alerts  Yes, alert ``xvg.charge`` (see `Climate and Charge Status`_)
Charge Control              Start, stop and current limit (see `Charge Control`_)
Charge Profiles and Timers  Read and write (see `Charge Profiles and Departure Timers`_)
Window Heating              Yes (see `Window Heating`_)
Lock/Unlock Vehicle         No
Valet Mode Control          No
12V Charging Status         Yes (see `12V Charging Status`_)
Doors, Windows, Lights      Doors, locks, window positions, bonnet, lights (see `Doors, Windows and Lights`_)
Next Inspection             Distance and date (see `Next Inspection`_)
Battery Health              Yes, with the OBD diagnostics (see `Battery Health`_)
Web Pages                   Battery Monitor and e-Golf Dashboard (see `Web Pages`_)
=========================== ==============

The commands ``lock`` and ``unlock`` are not supported.

---
GPS
---

OVMS gets the GPS data from the infotainment system of the car (KCAN frames 0x484, 0x485 and 0x486). You do not
need a GPS antenna on the OVMS module. We do not know if cars without the navigation option send this data.

A GPS fix is a position that the GPS receiver calculates from the satellites. A 3D fix also gives the altitude.

=========================== ==============
Metric                      Meaning
=========================== ==============
``v.p.gpslock``             ``yes`` = the source has a GPS fix
``v.p.latitude``            Position. Without a fix, OVMS keeps the last position with a fix.
``v.p.longitude``
``v.p.gpstime``             Time of the position
``v.p.satcount``            Number of satellites in use
``v.p.gpshdop``             Horizontal precision, smaller is better
``v.p.gpssq``               Signal quality in %. OVMS calculates it from the satellites and the precision.
``v.p.altitude``            Altitude above sea level, only with a 3D fix
``v.p.direction``           Direction of travel, only at 5 km/h or more
``v.p.gpsmode``             Source of the data: ``CAR`` = the car, a different value = the GPS of the OVMS modem
=========================== ==============

You can also use the GPS of the OVMS modem. The modem GPS needs a GPS antenna on the OVMS module. To set the modem GPS
to on, enter ``config set modem enable.gps yes``.

OVMS selects the source automatically:

* If the modem GPS has a fix, OVMS uses the modem GPS.
* If the modem GPS has no fix for more than 20 s, OVMS uses the GPS data of the car.

The saved locations, the parking position and the theft alert use the GPS data. The theft alert is on by default. OVMS
sends the alert if the parked car moves more than 500 m.

To change this distance:

1. In the web interface, go to Config → Locations.
2. Select the tab "System Locations".
3. Set "Flatbed Alert Distance". To disable the alert, set the value to 0.
4. Select "Save".

If the signal quality is low when you park, for example in a garage, OVMS does not store the parking position. OVMS then
uses the first position with a good signal quality as the parking position.

.. warning::
  The car sends GPS data only while it is awake. While the car sleeps, the theft alert operates only with the modem
  GPS. To get the theft alert while the car sleeps, use the modem GPS.

-----
Range
-----

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``v.b.range.est``           Range that the instrument cluster shows
``v.b.range.full``          Range with a full battery
``v.b.range.ideal``         The part of ``v.b.range.full`` for the current SOC
=========================== ==========================================================================

* The car calculates ``v.b.range.full`` from the average consumption. Thus the value changes when the average
  consumption changes.
* The distance unit in the infotainment system (km or miles) has no effect on these metrics.
* With the OBD diagnostics, OVMS also calculates ``v.b.range.speed``: the range that the battery gains or loses in
  one hour.

-------------------
12V Charging Status
-------------------

``v.e.charging12v`` shows if the DC-DC converter charges the 12V battery. The e-Golf has no alternator. OVMS sets
the metric when one of these conditions is true:

* The HV system is active: KCAN frame 0x187, bit 15 (``HV_Bordnetz_aktiv`` of ``Motor_EV_01`` in opendbc).
* A charge is in progress.
* Remote climate control operates.

When KCAN has no traffic for 10 s, OVMS clears the HV system condition. During an AC charge with KCAN asleep, the
metric thus stays set.

OVMS Power Management (``power`` config) uses this metric to find if the 12V battery gets a charge.

These metrics show the output of the DC-DC converter (KCAN frame 0x3B1):

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``v.c.12v.voltage``         Output voltage
``v.c.12v.current``         Output current, for the 12V battery and all 12V consumers of the car
``v.c.12v.power``           Output power
=========================== ==========================================================================

OVMS updates these values only while KCAN is awake. While KCAN is asleep, OVMS keeps the last values. When the 12V
battery does not get a charge (``v.e.charging12v`` = ``no``), OVMS sets the current and the power to 0.

---------
Car State
---------

OVMS finds the state of the car from the messages on the CAN buses. It does not send messages for this.

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``xvg.v.state``             ``off`` (asleep, no bus traffic), ``awake``, ``charging``, ``on`` (ignition on)
``xvg.v.state.reason``      The reason for the state, for example ``ignition on``
=========================== ==========================================================================

* OVMS changes to ``charging`` or ``on`` when the condition is true for 30 s. When the condition is no longer true,
  OVMS changes the state immediately.
* ``v.e.aux12v`` is on in all states other than ``off``.

-------------------------
Doors, Windows and Lights
-------------------------

OVMS reads these values from KCAN while the car is awake. OVMS keeps the last values while the car sleeps.

================================ =========================================================================
Metric                           Meaning
================================ =========================================================================
``v.d.fl`` … ``v.d.rr``          Door open (standard metrics), ``v.d.trunk`` tailgate, ``v.d.hood`` bonnet
``v.e.locked``                   All doors locked (key fob, keyless entry or central-lock button)
``v.e.alarm``                    Anti-theft alarm has gone off
``xvg.v.d.lock.fl`` … ``rr``     Door locked, per door
``xvg.v.d.window.fl`` … ``rr``   Window position in % open (0 = closed, 100 = fully open, -1 = not seen yet)
``v.e.headlights``               Low beam, also when the automatic headlights switch it on
``xvg.v.e.sidelights``           Side lights, also on with the low beam
``xvg.v.rhd``                    Steering side reported by the car: ``yes`` = right-hand drive
================================ =========================================================================

* The unlock setting of the car (infotainment menu: all doors, single door or vehicle side) controls which doors a
  key fob press or a door handle unlocks. On a car locked from the inside, an inside door handle unlocks only its
  door.
* Each door reports its lock state. The per-door lock metrics show which doors are unlocked. ``v.e.locked`` changes
  to ``no`` when one door is unlocked.
* The car reports doors, windows and locks for the driver side and the passenger side. OVMS uses ``xvg.v.rhd`` to
  show them as left and right. This is tested on a left-hand-drive car and on a right-hand-drive car (UK). If a
  value shows on the wrong side, please report it in a
  `GitHub issue <https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3/issues>`_.
* After a module restart, the door metrics and ``v.e.headlights`` have no value until the car sends them. The
  per-door lock metrics and ``xvg.v.e.sidelights`` show ``no`` until the car sends them, also if a door is locked.
  The window metrics show -1. ``v.e.locked`` keeps its value over a restart.
* When the anti-theft alarm goes off, OVMS sets ``v.e.alarm`` to ``yes`` and sends an alert. OVMS sends a second alert
  when the alarm stops. The first alert comes 1 to 2 seconds after the car reports the alarm.
* ``v.e.alarm`` does not show if the alarm is armed. The panic button of the key fob and the hazard lights do not
  change it.

-------
Driving
-------

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``v.e.gear``                -1 = R, 0 = P or N, 1 = D or B
``v.e.drivemode``           Driving profile: 1 = Normal, 2 = Eco, 3 = Eco+
``xvg.v.recup``             Recuperation level: 0 = D0 (no recuperation), 1–3 = D1–D3, 4 = B.
                            -1 = not in D or B, or the car is asleep
=========================== ==========================================================================

---------------
Next Inspection
---------------

OVMS gets the data of the next inspection from the car while KCAN is awake.

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``v.e.serv.range``          Distance to the next inspection
``v.e.serv.time``           Date of the next inspection. The time of day is always 12:00.
=========================== ==========================================================================

If the inspection is overdue, the distance is negative and the date is in the past.

------------
Temperatures
------------

=================================== =========================================================================
Metric                              Meaning
=================================== =========================================================================
``v.e.temp``                        Outside temperature
``v.e.cabintemp``                   Cabin temperature
``v.b.temp``                        HV battery temperature
``v.b.c.temp``                      Temperature of each battery module, with the OBD diagnostics (see
                                    `Cells and Modules`_)
``v.c.temp``                        Charger coolant temperature, during an AC charge with the OBD diagnostics
``xvg.c.temp.socket.ac`` / ``.dc``  Temperatures of the AC and DC contacts of the charge socket, with the OBD
                                    diagnostics (see `Charging Values`_)
=================================== =========================================================================

While the ignition is off, ``v.e.temp`` comes from the unfiltered value of the outside temperature sensor. While the
ignition is on, it comes from the filtered value of the instrument cluster (the value on the dashboard). VW's
telematics unit uses the same two sources.

---------------------
Cabin Climate Control
---------------------

* To start or stop climate control, enter ``climatecontrol on`` or ``climatecontrol off``.
* The target temperature is in profile 0 of the car. To change it, use the infotainment system (e-Manager) or
  ``xvg charge profile set 0 temp <°C>`` (see `Charge Profiles and Departure Timers`_).
* A climate start sets "climatise on battery power" in profile 0. Thus climate control also operates when the car
  is not plugged in.
* The ignition must be off. If the ignition is on, OVMS refuses a climate start and sends nothing to the car. The
  alert gives the reason "the ignition is on".
* If the ignition is on when a scheduled climate start is due, OVMS tries again every 10 s while the schedule is
  active. When the car is ready to drive (READY), the schedule stops.
* Climate control heats or cools the cabin only. For window heating, see `Window Heating`_.

These metrics show the settings of the climate control unit while KCAN is awake:

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``v.e.cabinfan``            Blower in %. The blower has 7 steps: 0 = off, step 1 = 14 %, step 7 = 100 %.
``v.e.cabinintake``         ``recirc`` = air recirculation, ``fresh`` = outside air
``v.e.cabinvent``           Air direction: ``screen``, ``face``, ``feet`` or a list, for example
                            ``face,feet``. ``auto`` = the car controls the air direction.
=========================== ==========================================================================

--------------
Window Heating
--------------

Remote window heating is a function of its own, separate from climate control, as in the car's own remote
control.

================================= ===========================================================
Command                           Function
================================= ===========================================================
``xvg windowheat on``             Start heating the windscreen and the rear window
``xvg windowheat off``            Stop heating the windscreen and the rear window
``xvg windowheat on|off front``   Windscreen only (experimental)
``xvg windowheat on|off rear``    Rear window only (experimental)
================================= ===========================================================

* To start window heating, the ignition must be off. If the ignition is on, OVMS refuses the start and sends nothing
  to the car.
* The car's own remote control always switches both windows. Switching one window only is experimental.
* A command is done when the car reports the heater state: running after ``on``, stopped after ``off``. If the
  car does not report this, the command fails with "not started by the car" or "not stopped by the car".
* If the heaters are already in the requested state, the command is done at once and OVMS sends nothing to the
  car, as VW's own telematics unit does. ``on`` does not restart or extend heating that is already running.
* If the car starts only some of the requested heaters, OVMS sends an info notification that names the heaters
  that did not start. The notification comes about 10 s after the start, or at once if the heating stops earlier.
* Window heating and climate are independent. Switching climate on or off does not stop window heating, and
  switching window heating on or off does not stop climate.
* A climate start, a charge start and a charge current change while charging clear the window heating setting in
  the car's profile 0. The former ``xvg charge profile set 0 frontwindow`` setting is removed; use
  ``xvg windowheat``.
* On some cars, the car switches the windscreen heating off after approximately 5 s, while the rear window
  continues to heat. This was seen on one car. The cause is the car's climate control unit, not OVMS. Other
  e-Golf owners report that windscreen heating works correctly.
* The metrics ``xvg.v.env.heated_front_window`` and ``xvg.v.env.heated_rear_window`` show if the car reports
  window heating as running (see `Climate and Charge Status`_).
* The window heaters use energy. This decreases the range when the car is not plugged in.

--------------
Charge Control
--------------

OVMS uses profile 0 ("Optionen") of the car for charge control. The charge locations (profiles 1–3) and the
departure timers do not change.

================================= ===========================================================================
Command                           Function
================================= ===========================================================================
``charge start``                  Start an immediate charge with the settings of profile 0
``charge stop``                   Stop the charge
``charge current <A>``            Set the current limit in profile 0, 2 A to 32 A (32 A = Max)
================================= ===========================================================================

* Before a charge start, OVMS examines the ignition and the charge cable. OVMS does not start the charge in these
  conditions:

  * The ignition is on. OVMS does not wake the car.
  * The charge cable is not plugged in.
  * The charge cable is not locked.

  In these conditions, OVMS does not change profile 0. It sends an alert with the reason, for example "the charge
  cable is not locked".
* When OVMS wakes the car, the car can lock the charge cable. Thus OVMS waits approximately 5 s for the lock. If the
  car does not report the cable status in this time, OVMS sends the charge start without this check.
* While a charge is in progress, OVMS does not examine the charge cable.
* OVMS also sends the charge start if the charging station gives no power. If the start fails and there is still no
  power, the alert gives the reason "no power from the charging station".
* ``charge start`` uses the charge limit of profile 0. If profile 0 has no limit (``xvg charge profile list``
  shows ``-`` under TgtSoC), the car charges to 100 %.
* OVMS has no command to go back to charging by departure timer after ``charge start``.
* ``charge current`` changes the current limit in profile 0. If no charge is in progress, OVMS changes only the
  current and does not start a charge. If a charge is in progress, OVMS also sets profile 0 as ``charge start`` does,
  and starts the charge again with the new current.
* ``charge current`` accepts all whole values from 2 A to 32 A. The screen of the car shows only 5 A, 10 A, 13 A and
  Max. It shows all other values as 10 A, but the car charges with the value from OVMS. 2 A, 5 A, 10 A, 13 A and Max
  are tested on the car. The lowest value is 2 A, because at 1 A the car stops and starts the charge again and again.
* A climate start does not stop a charge that is in progress.
* If the charge is complete and the charge cable stays connected, a climate start does not start a new charge.
* If you stop a charge with ``charge stop`` and the charge cable stays connected, a climate start can start a
  charge again. The charge continues after climate control stops.
* While climate control operates, OVMS does not stop a charge. Stop climate control first.
* A charge start clears "climatise on battery power" in profile 0. Without this, a charge start without a cable
  started climate control on battery power. The next climate start sets the setting again.
* OVMS sends climate, window heating, charge start, charge stop and charge current commands one at a time. If one
  of these commands is in progress (usually some seconds), OVMS refuses a new one and sends an alert, for example
  "Charge refused: a Climate command is still running — try again shortly".
* If the car accepts a climate, charge or window heating start and then reports it as failed (for example, climate
  while the car is in use), the command ends at once with "not started by the car (it processed the start and
  reported it failed)". OVMS does not send it again.

------------------------------------
Charge Profiles and Departure Timers
------------------------------------

OVMS reads and writes the charge profiles and the departure timers of the car. Profile 0 ("Optionen") has the
settings for an immediate charge and for climate control. Profiles 1–3 are the charge locations. Each command wakes
the car if it is asleep, and shows the result after some seconds.

=================================================== ============================================================
Command                                             Function
=================================================== ============================================================
``xvg charge profile list``                         Show the profiles 0–3
``xvg charge profile set 0 <field> <value>…``       Change profile 0. Fields: ``current`` (2–32 A), ``minsoc``
                                                    (minimum charge level, 0–100 %), ``temp`` (target
                                                    temperature, 15.5–30.0 °C)
``xvg charge profile set 1|2|3 <field> <value>…``   Change a charge location. Fields: ``flags`` (``charge``,
                                                    ``climate`` or ``both``), ``current`` (2–32 A), ``soc``
                                                    (target charge level, 0–100 %)
``xvg charge timer list``                           Show the timers 1–3
``xvg charge timer set <timer> <HH:MM> <days> <p>`` Set a weekly timer with profile ``<p>`` (1–3) and switch it
                                                    on. Days: ``daily``, ``mon-fri``, ``weekends`` or a list,
                                                    for example ``mon,tue,fri``
``xvg charge timer enable <timer>``                 Switch the timer on
``xvg charge timer disable <timer>``                Switch the timer off
=================================================== ============================================================

* ``xvg charge profile list`` shows the operation of each profile (``chg`` charge, ``cli`` climate, ``bat``
  climatise on battery power, ``fw`` / ``rw`` windscreen / rear window heating), the current limit, the minimum and
  target charge levels and the temperature. ``-`` means "not set".
* You can change up to three fields in one command, for example ``xvg charge profile set 1 soc 80 current 13``.
* OVMS changes only the fields in the command. All other settings of the profile stay as they are.
* A current below 2 A or above 32 A changes to 2 A or 32 A. OVMS shows a note.
* The profile commands do not start a charge or climate control.
* ``xvg charge timer list`` shows for each timer: ``on``, ``off`` or ``?`` (not received), the time, the days and
  the profile. A one-time timer shows ``once`` and its date. OVMS cannot set one-time timers.
* The e-Golf has three departure timers.
* If another command is in progress, the command shows "another command is in progress". Try again after some
  seconds.

-------------------------
Climate and Charge Status
-------------------------

The battery control unit reports its plug, charge and climate status while the car is awake, about every 13 s and
on every change. OVMS shows it in these metrics:

=================================== =========================================================================
Metric                              Meaning
=================================== =========================================================================
``xvg.v.env.climate.state``         Remote climate: ``idle``, ``running``, ``completed``, ``aborted: <reason>`` …
``xvg.v.env.climate.heaterstate``   Remote seat / window heating, same values
``xvg.v.env.climate.mode``          ``climating``, ``heating``, ``cooling``, ``defrost``, ``ventilation`` (or ``none``)
``xvg.v.env.climate.heaters``       Seat / window heaters running, e.g. ``front window`` (or ``none``)
``xvg.v.env.climate.raw``           The car's climate status bytes, for diagnosis
``xvg.v.env.heated_front_window``   Windscreen heating running in a remote session
``xvg.v.env.heated_rear_window``    Rear window heating running in a remote session
``xvg.v.c.bcu.mode``                Charge mode: ``off``, ``AC``, ``DC``, ``conditioning`` …
``xvg.v.c.bcu.state``               Charge state: ``idle``, ``running``, ``completed``, ``aborted: <reason>`` …
``xvg.v.c.bcu.remaining``           Remaining charge time in minutes, in 5-minute steps (-1 = none)
``xvg.v.c.bcu.startreason``         What started the charge: ``timer 1`` … ``timer 3``, ``immediately`` …
``xvg.v.c.bcu.raw``                 The car's charge status bytes, for diagnosis
``xvg.v.c.plug.state``              ``plugged`` / ``unplugged``
``xvg.v.c.plug.supply``             Power supply: ``inactive``, ``active``, ``charging station connected``
``v.c.pilot``                       ``yes`` = the charging station supplies power, ``no`` = it does not
``xvg.v.c.plug.lock``               Charge port lock: ``locked`` / ``unlocked``
``xvg.v.c.plug.lockerror``          Charge port lock error: ``no error``, ``auto-lock error``, ``unlock error``
=================================== =========================================================================

* The value names come from VW's firmware. Most abort reasons are not seen on a car yet. A value that the firmware
  does not define shows as ``unknown (N)``. ``no data`` means that OVMS has not received a value yet.
* The climate metrics reset when OVMS receives nothing from the battery control unit for 30 s. Climate control
  cannot operate while the car sleeps. The plug and charge metrics keep their last values, because the car can
  charge while it sleeps.
* While the ignition is off, ``v.e.hvac`` follows the remote climate state (on while ``running``). While the ignition
  is on, or before OVMS has received the climate state, ``v.e.hvac`` comes from the climate control unit.
  ``v.e.heating`` and ``v.e.cooling`` follow the climate mode.
* A "power reduction" during climate control counts as ``running``: the car continues to heat with less power.
* Alert ``xvg.climate``: remote climate or seat / window heating stops or does not start, and the state shows the
  reason. OVMS sends the alert only if the function does not operate again within 15 s. OVMS does not send it when
  the driver switches the car on or opens it.
* Alert ``xvg.charge``: the car aborts a charge, or the charge port lock reports an error.
* When the battery control unit refuses a command, the alert and the command output show the error code of the car.
  Codes seen on a car also show a name: the car sent "start refused, charge plug not locked (error 0x42)" for a
  charge start without a charge cable, and with a cable plugged in but not locked. All other codes show as
  "unknown error (error 0xNN)".

--------------------------
Charging While KCAN Sleeps
--------------------------

During an AC charge, the car can stop the traffic on KCAN. FCAN then continues to send the charge data. When KCAN
has no traffic for 10 s, OVMS takes these values from FCAN:

* SoC (0x131), charging state, type and time to full (0x594), pack temperature (0x59E) and energy content (0x5CA)
* Pack current / voltage / power and charge current / power (0x191). These always come from FCAN, also while KCAN is
  awake.
* The plug, charge and climate status of the battery control unit (see `Climate and Charge Status`_)

Notes:

* ``v.b.range.est`` and ``v.b.range.full`` are not in this list. They keep their last values until KCAN wakes up.
  ``v.b.range.ideal`` continues to follow the SOC.
* FCAN sends approximately 900 frames per second. A hardware filter in the CAN controller lets only the frames above
  through (approximately 70 per second). Thus the CPU load stays low. OVMS sets the filter again each time ``can2``
  starts, for example after ``can can2 start``. For a capture without the filter, clear it with
  ``can can2 setaccfilter`` (no arguments).
* While KCAN is awake, OVMS ignores the FCAN frames, because KCAN sends the same values. The exception is 0x191: OVMS
  always takes it from FCAN, because some cars do not send it on KCAN.
* ``power can2 off`` stops the use of FCAN until ``can can2 start listen 500000`` or a module restart. Without FCAN,
  the battery current, voltage and power do not update, and the charge current and power do not show the battery side.
  Without mains values, ``v.c.voltage`` is a copy of the battery voltage. During a charge it then stays at the last
  known battery voltage, or at 0 V if there is none.

-------------------
Diagnostic Commands
-------------------

================================= ===========================================================================
Command                           Function
================================= ===========================================================================
``wakeup``                        Wake the car. If KCAN is already active, OVMS sends nothing. The command is
                                  successful when the battery control unit answers within 3 s. OVMS then keeps
                                  the car awake for 10 s (a wake session).
``xvg offline``                   End the wake session immediately. This also cancels a climate, charge, window
                                  heating, profile or timer command that is in progress.
================================= ===========================================================================

---------
Web Pages
---------

* **Battery Monitor** (Vehicle menu): the cell voltages and module temperatures. See `Cells and Modules`_.
* **e-Golf Dashboard**: a web plugin with climate control, window heating, the target temperature and a status
  overview. See :doc:`/plugin/v-vwegolf/README`.

---------------
Battery Variant
---------------

The e-Golf has one of two batteries: the "190" (24.2 kWh, 75 Ah, model years 2014–2017) or the "300" (35.8 kWh,
111 Ah, model years 2017–2021). Cars of model year 2017 can have either battery. The battery health values
depend on the variant. OVMS finds the variant from the VIN, which the car sends on KCAN.

* North American VINs identify the battery in characters 4–8: ``PP7AU`` / ``KP7AU`` = 190, ``PR7AU`` / ``KR7AU`` = 300.
* Other VINs (``ZZZAU``) identify only the model year: 2014–2016 = 190, 2018–2021 = 300.
* For model year 2017 with a ``ZZZAU`` VIN, the variant stays unknown. Set it with ``config set xvg variant 190`` or
  ``config set xvg variant 300``.
* A battery health read (see `OBD Diagnostics (optional)`_) can also identify a 300. Only a 300 can have more than
  80 Ah. OVMS stores this result and uses it before the VIN.
* A capacity below 80 Ah does not identify the variant, because a worn 300 can also have less than 80 Ah.
* OVMS always uses your setting first. To go back to automatic detection, enter ``config set xvg variant auto``
  (the default).
* OVMS keeps the last detected variant in ``xvg variant.detected``. Thus the variant is known after a module restart,
  before the car sends the VIN again.

=========================== ==========================================================================
Metric                      Meaning
=========================== ==========================================================================
``xvg.b.variant``           Battery variant: 190, 300, or 0 = unknown
``xvg.b.variant.source``    Source of the variant: ``config``, ``VIN``, ``VIN model year``, ``capacity``,
                            ``stored``, ``unknown``
=========================== ==========================================================================

--------------------------
OBD Diagnostics (optional)
--------------------------

OVMS can read battery and charge data from the control units of the car through the OBD CAN. OVMS only reads
data. It does not write data, change the coding or adaptations, or erase fault codes.

.. warning::
  On some cars, OBD requests cause an anti-theft alarm while the car is locked. This can occur if the adaptation
  "OBD Alarm" in control unit 09 is active. Examine this adaptation with VCDS or OBDeleven before you set the
  diagnostics to on. The setting is not the same on all cars. Some cars have the factory setting ``not_active``.

  If the adaptation is active, you have three options:

  * Keep the diagnostics off.
  * Enter ``config set xvg obd.enable.alarm_armed no``. OVMS then sends no OBD requests while the alarm is armed
    (see `Anti-Theft Alarm`_).
  * Set the adaptation ``IDE04928-ENG142249-Anti-theft protection-OBD Alarm`` to ``not_active``. The car then does
    not give an alarm if a person uses the OBD port while the car is locked. The other alarm functions do not
    change.

  To do a test after you set the diagnostics to on:

  1. Start a charge without a departure timer.
  2. Lock the car.
  3. Stay near the car for 2 minutes.
  4. If the alarm starts, unlock the car. Then enter ``config set xvg obd.enable no``.

* The diagnostics are off by default. To set them to on, enter ``config set xvg obd.enable yes``. The read
  commands also need this setting.
* OVMS reads automatically only while the car charges. It does not read automatically while you drive, and it
  does not wake the car automatically.
* can1 stays on during the full charge. If the car does not charge, can1 is on only during a read command.
* The automatic battery health read starts only if the clock of the OVMS module is set.
* If a different tester uses the OBD CAN, OVMS stops its requests. Examples are an OBD dongle, VCDS, OBDeleven
  and ODIS. OVMS starts again 10 minutes after the last message from the tester.
* If can1 has errors, OVMS stops its requests until the car goes to sleep.
* To end one of these two pauses immediately, enter ``xvg obd resume``.

To send your own diagnostic requests on can1:

1. Make sure that the car is awake.
2. Enter ``xvg obd pause``.
3. Enter ``xvg obd status``. Do this again until the can1 line shows "off".
4. Enter ``can can1 start active 500000``.
5. Send your requests, for example with ``obdii can1 request``.
6. Enter ``can can1 stop``.
7. Enter ``xvg obd resume``.

Anti-Theft Alarm
^^^^^^^^^^^^^^^^

The setting ``xvg obd.enable.alarm_armed`` applies only if the diagnostics are on:

* ``yes`` (default): OVMS also reads while the alarm is armed.
* ``no``: OVMS keeps can1 off while the alarm is armed. The alarm is armed when you lock the car with the key fob
  or at the door handle.

If you set it to ``no``:

* OVMS reads no OBD data while the car charges with the alarm armed.
* The automatic battery health read starts after 5 minutes of the charge. If the alarm is armed at that time, OVMS
  reads the data when you unlock the car, if the car still charges.
* OVMS does not count the energy from the mains (``v.c.kwh.grid``).
* You can use ``xvg obd read`` when the car is unlocked or switched on. This command reads the battery data, but not
  the mains values of an AC charge.
* OVMS refuses ``xvg obd read`` and ``xvg obd ident`` while the alarm is armed. It does not wake the car.
* After a restart of the OVMS module, OVMS does not know the alarm state. It reads no data until the car sends the
  alarm state or until you switch on the ignition.
* If you lock the car from inside, OVMS stops the OBD requests when the car's CAN bus goes to sleep.
* If you lock the car during a read, OVMS stops the read. OVMS cannot cancel a request that it sent before you
  locked the car.

``xvg obd status`` shows the alarm state if the setting is ``no``.

Automatic Reads
^^^^^^^^^^^^^^^

While the car charges, OVMS reads this data:

================================================ ======================================================
Time                                             Data
================================================ ======================================================
Each minute                                      Battery management mode and the energy into the
                                                 battery. During an AC charge also the mains values
After 5 minutes, at most one time in 12 hours    Battery health, lifetime counters, parked time,
                                                 capacity history, insulation and current limits
After 5 minutes, then each 10 minutes            All cell voltages and module temperatures
================================================ ======================================================

``xvg.b.bms.mode`` shows the battery management mode: 0 standby, 1 HV active, 2 balancing, 3 or 4 external
charging, 5 error, 6 DC charging, 7 initializing, -1 not read.

Commands
^^^^^^^^

============================== ==========================================================================
Command                        Function
============================== ==========================================================================
``xvg obd status``             Shows if OVMS reads data. If OVMS does not read, it shows the reason. It also
                               shows the latest values and the last read
``xvg obd read``               Reads the battery data immediately: battery health, counters, parked time,
                               history, insulation, current limits and cells. The car must be charging,
                               switched on or awake
``xvg obd read wake``          The same, and wakes a sleeping car. OVMS keeps the car awake until the read is
                               complete (at most one minute). Then the car can go to sleep again. You can use
                               this command one time in 15 minutes, and not during a 12V battery alert
``xvg obd ident``              Reads the part numbers of the control units (see `Control Unit
                               Identification`_)
``xvg obd ident wake``         The same, and wakes a sleeping car. The limits of ``xvg obd read wake`` apply.
                               The 15 minutes apply to the two commands together
``xvg obd pause``              Stops all requests until ``xvg obd resume``, a module restart or a vehicle
                               module reload
``xvg obd resume``             Starts the requests again
============================== ==========================================================================

The result of a read shows after some seconds in the log and in ``xvg obd status`` ("Read (command)").

Battery Health
^^^^^^^^^^^^^^

=============================== =========================================================================
Metric                          Meaning
=============================== =========================================================================
``v.b.soh``                     State of health in %: the precise value if it is at most 6 months old. If
                                not, the estimate
``v.b.cac``                     Battery capacity in Ah (new: 75 Ah for the 190, 111 Ah for the 300)
``xvg.b.soh.vw``                Estimated state of health: capacity / capacity when new
``xvg.b.soh.precise``           Precise state of health from the last measurement
``xvg.b.soh.precise.date``      Date of the last read of the precise value
``xvg.b.soh.source``            The value that ``v.b.soh`` shows, and the reason
``xvg.b.c.cap``                 Capacity of each of the 88 cell groups in Ah
``xvg.b.c.soh``                 Capacity of each cell group in % of the capacity when new
=============================== =========================================================================

* OVMS needs the battery variant to calculate the state of health (see `Battery Variant`_). If the variant is
  unknown, OVMS shows only the capacities.
* The precise value is available only after a measurement procedure, see `Getting the Precise State of Health`_. OVMS
  shows the last precise value and its date until it reads a new one.
* If an automatic read fails, OVMS tries one more time 10 minutes later in the same charge.
* After a module restart, ``xvg.b.c.cap`` and ``xvg.b.c.soh`` are empty until the next battery health read. To
  read them immediately, enter ``xvg obd read``.

OVMS keeps these values in the ``xvg`` config:

* The detected battery variant
* The last precise state of health
* The time of the last read
* A short car identifier from the VIN

If you move the module to a different car, OVMS erases the values of the previous car when it receives the new VIN.

Some metrics keep the data of the previous car until the next battery health read: ``v.b.soh``, ``v.b.cac``, the
lifetime counters and the parked time. ``v.c.kwh.grid.total`` does not go back to zero.

Getting the Precise State of Health
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The battery management system supplies the precise state of health only after a full charge from an almost empty
battery. The car must rest before and after this charge. The steps agree with the preparation for VW's dealer tests
"Battery Health Quicktest" and "Battery Health Status" (supplement to service bulletin 2071535).

Do not wake the car during the two 60-minute waits. For example, do not use remote climate, charge commands or
``xvg obd read wake``. OVMS does not wake the car automatically.

1. Make sure that the battery is warmer than 10 °C (outside temperature above 5 °C).
2. Drive until the charge level is below 10 %. A level below 5 % is better.
3. Lock the car. Keep the key a minimum of 18 m (20 yards) away from the car.
4. Wait 60 minutes.
5. Charge the battery to a minimum of 90 %. A charge to 100 % is better. Do not interrupt the charge.
6. Lock the car. Keep the key away from the car again.
7. Wait 60 minutes.
8. Enter ``xvg obd read wake``.

* ``xvg.b.soh.precise`` shows the value. ``v.b.soh`` shows it for 6 months, and then shows the estimate again.
* The battery management system erases the value after some time. Read it soon after the procedure. OVMS keeps the
  last value.
* If ``xvg obd status`` shows "Precise SOH: no value read yet", the conditions were not correct. Do the procedure
  again. If the last such charge was a long time ago, two or three procedures can be necessary.

Lifetime Counters
^^^^^^^^^^^^^^^^^

OVMS reads these counters together with the battery health. It keeps them after a module restart.

========================================== =================================================================
Metric                                     Meaning
========================================== =================================================================
``v.b.energy.recd.total``                  Energy into the battery since new, in kWh (charging and
                                           recuperation)
``v.b.energy.used.total``                  Energy out of the battery since new, in kWh
``v.b.coulomb.recd.total``                 Charge into the battery since new, in Ah
``v.b.coulomb.used.total``                 Charge out of the battery since new, in Ah
``xvg.b.cycles``                           Full charge cycles: energy out of the battery / battery size in
                                           kWh (24.2 for the 190, 35.8 for the 300)
``xvg.b.consumption.avg``                  Average consumption since new in kWh/100 km
``xvg.b.energy.share.regen``               Share of the energy into the battery from recuperation, in %
``xvg.b.energy.share.ac`` / ``.ccs``       The same from AC and from DC (CCS) charging
``xvg.b.time.charged.ac`` / ``.dc``        Hours of AC and of DC charging since new
``xvg.b.contactor.hv`` / ``.ccs``          Number of times that the main contactors and the DC charging
                                           contactors switched
========================================== =================================================================

* While the car charges, OVMS updates the energy and charge totals each minute.
* The average consumption is the energy out of the battery, minus the energy from recuperation, for the distance
  driven. It includes heating and all other use. It does not include charging losses.

Charging Values
^^^^^^^^^^^^^^^

During an AC charge, OVMS reads the charger each minute and shows the values of the mains side:

=============================================== ============================================================
Metric                                          Meaning
=============================================== ============================================================
``v.c.voltage`` / ``current`` / ``power``       Mains voltage, current and power. With two phases, the
                                                current is the sum of the two
``xvg.c.ac.u1`` / ``u2`` / ``i1`` / ``i2``      Voltage and current of each phase
``xvg.c.ac.p``                                  Mains power in kW
``v.c.efficiency``                              Power into the battery / mains power, in %
``v.c.kwh``                                     Energy into the battery during this charge, from the counter
                                                of the battery management system
``v.c.kwh.grid`` / ``v.c.kwh.grid.total``       Energy from the mains during this charge / in total
``v.c.temp``                                    Charger coolant temperature
``xvg.c.temp.socket.ac`` / ``.dc``              Temperatures of the AC and DC contacts of the charge socket
``xvg.c.source``                                Source of ``v.c.voltage`` / ``current`` / ``power``:
                                                ``mains`` or ``pack`` (battery side)
=============================================== ============================================================

* The efficiency includes all the energy that the car uses during the charge. For example, the cabin climate
  decreases the efficiency.
* During a DC charge, ``v.c.voltage`` / ``current`` / ``power`` show the battery side. They also show the battery side
  if the diagnostics are off. OVMS does not read the DC charger.
* If OVMS gets no mains values for 2.5 minutes, it shows the battery side. This occurs, for example, while a different
  tester is connected.
* OVMS counts ``v.c.kwh`` and ``v.c.kwh.grid`` only if the diagnostics are on.

Cells and Modules
^^^^^^^^^^^^^^^^^

The battery has 88 cell groups in 27 modules. Each cell group has three cells in parallel. OVMS reads all cell group
voltages and module temperatures while the car charges and with ``xvg obd read``. It shows them in these locations:

* The standard cell metrics: ``v.b.c.voltage``, ``v.b.c.temp`` and their minimum, maximum and deviation,
  ``v.b.p.voltage.min`` / ``max``, ``v.b.p.temp.min`` / ``max`` …
* The command ``bms status``
* The web page *Battery Monitor* (vehicle menu)

=============================================== ============================================================
Metric                                          Meaning
=============================================== ============================================================
``xvg.b.cell.delta``                            Difference between the highest and the lowest cell group in V
``xvg.b.cell.max.num`` / ``min.num``            Number of the highest / lowest cell group
``xvg.b.module.max.num`` / ``min.num``          Number of the warmest / coldest module
=============================================== ============================================================

OVMS compares each cell group and each module with the average. The limits are added to the standard deviation:

========== =========== ======== ======================================================================
Level      Cell group  Module   Result
========== =========== ======== ======================================================================
Warning    20 mV       2 °C     Shown in ``bms status``, no notification
Alert      30 mV       3 °C     Shown in ``bms status``, and OVMS sends a notification
========== =========== ======== ======================================================================

* To change the limits, use ``bms.dev.voltage.warn`` / ``alert`` and ``bms.dev.temp.warn`` / ``alert`` in the
  ``vehicle`` config. To stop the notifications, set ``bms.alerts.enabled`` to ``no``.
* The voltage check starts after five reads. This is approximately 50 minutes of charging after a module restart.
* The battery has no liquid cooling. Thus some modules become some degrees warmer than other modules during a charge.
  The difference depends on their position in the battery.
* If this causes temperature alerts, increase the limit, for example with
  ``config set vehicle bms.dev.temp.alert 5``.
* The bars on the Battery Monitor page show the range of each value since the last reset of the statistics. A module
  restart or "Reset min/max" on the page resets them. Thus, after a charge, the bars show the range of the full charge.
* It is not known which cell groups are in which module.

Capacity History
^^^^^^^^^^^^^^^^

The battery management system records the capacity of each module one time in each quarter (91 days). The record
starts when the battery is made. It has space for 40 quarters (10 years).

=============================================== ============================================================
Metric                                          Meaning
=============================================== ============================================================
``xvg.b.hist.cap.mod.01`` … ``.27``             Capacity of each module per quarter in Ah, oldest first
``xvg.b.hist.soh.mod.01`` … ``.27``             The same in % of the capacity when new (needs the battery
                                                variant)
``xvg.b.hist.cap.min`` / ``max``                Lowest / highest module per quarter, in Ah
``xvg.b.hist.steps``                            Number of recorded quarters
``xvg.b.hist.first``                            Number of quarters at the start that have the same value in
                                                all modules
=============================================== ============================================================

* OVMS shows the values as the battery stores them. The first quarters can have the same value (or 0) in all modules.
  These are probably start values and not measurements.
* ``xvg.b.hist.first`` is also the position of the first measured value in the lists (the count starts at 0).
* To calculate the approximate age of the battery, multiply the number of quarters by 91 days.
* It is not known what occurs when all 40 quarters are full. To keep the history for a longer time, record the metrics
  outside the car, for example with MQTT and Home Assistant.
* OVMS does not keep the history after a module restart. It reads the history again in the next charge or with
  ``xvg obd read``.

Parked Time
^^^^^^^^^^^

The battery management system counts the time that the car is parked. It divides this time into 6 charge-level bands
and 8 temperature bands.

=============================================== ============================================================
Metric                                          Meaning
=============================================== ============================================================
``xvg.b.time.parked``                           Total time parked since new, in days
``xvg.b.time.parked.full``                      Time parked in the highest charge-level band, in days
``xvg.b.time.parked.full.share``                The same in % of the total
``xvg.b.time.parked.empty``                     Time parked in the lowest charge-level band, in days
``xvg.b.time.parked.cold`` / ``.hot``           Time parked in the three coldest / the three warmest
                                                temperature bands, in days
``xvg.b.time.parked.state``                     All 48 counters in days: the 6 charge-level bands of the
                                                first temperature band, then of the next
=============================================== ============================================================

* The limits of the bands are not documented. The highest charge-level band probably starts above 90 %.
* For "cold" and "hot", OVMS uses the assumed limits of the VW e-Up (below 0 °C, above 30 °C). These limits are
  possibly not correct for the e-Golf.
* VW's battery report uses the name "idle time fully charged" for ``xvg.b.time.parked.full``. In this report, the total
  idle time can be less than the time fully charged (a share above 100 %).
* ``xvg.b.time.parked`` does not have this problem, because it is the sum of all 48 counters.
* OVMS keeps ``parked``, ``full`` and ``full.share`` after a module restart. The other values are empty until the next
  read.
* Each read writes all 48 counters to the log in hours, with the charge level and the battery temperature. Compare two
  reads to see which bands increased.

Insulation and Current Limits
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

=============================================== ============================================================
Metric                                          Meaning
=============================================== ============================================================
``xvg.b.insulation.sys.pos`` / ``sys.neg``      Insulation resistance of the high-voltage system outside the
                                                battery, positive and negative side, in kΩ
``xvg.b.insulation.bat.pos`` / ``bat.neg``      The same for the battery
``xvg.b.insulation.min``                        The lowest of the four values
``xvg.b.limit.charge`` / ``.discharge``         Maximum charge / discharge current that the battery
                                                management system permits now, in A
``xvg.b.limit.charge.pred``                     "Predictive" charge limit of the battery management system,
                                                in A
``xvg.b.limit.discharge.pred``                  "Predictive" discharge limit, in A
=============================================== ============================================================

* The monitor in the battery measures the insulation. Good values are in the megohm range. Insulation rules for
  electric vehicles specify a minimum of approximately 40 to 200 kΩ for a battery of this voltage.
* 10210 kΩ is probably the highest value that the car can show.
* OVMS does not send alerts for these values. The car monitors the insulation and shows a fault.
* OVMS reads the values near the start of a charge or with ``xvg obd read``. The current limits change during a charge:
  they decrease while the charge level increases.
* One hour after the read, OVMS marks the metrics as stale.

Control Unit Identification
^^^^^^^^^^^^^^^^^^^^^^^^^^^

``xvg obd ident`` reads the software part number, the software version and the hardware part number of these control
units:

* Battery management (J840)
* Charge manager (J966)
* Charger (J1050)
* Gateway (J533)

OVMS writes the result to the log and shows it in ``xvg obd status`` below "Control units". There are no metrics for
this data. Use it for bug reports, or to see if a workshop changed the software. For a full list of the control units,
use a diagnostic tool such as OBDeleven or VCDS.
