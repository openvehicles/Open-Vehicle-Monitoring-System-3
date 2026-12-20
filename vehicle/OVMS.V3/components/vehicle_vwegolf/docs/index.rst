
=========
VW e-Golf
=========

Vehicle Type: **VWEG**

This vehicle type supports the VW e-Golf.
Connection is made via the J533 gateway module, preferably using a harness
adapter that plugs into the existing connector.

-------
Adapter
-------

The adapter connects to the harness connector of the J533 gateway. It gives OVMS access to three CAN buses:

======================= ======== ================ =============================================================
Bus                     OVMS bus DB9 pins (H / L) Use
======================= ======== ================ =============================================================
Comfort CAN (KCAN)      can3     8 / 6            Data while the car is awake, and all commands
Powertrain CAN (FCAN)   can2     5 / 4            Charge data while KCAN is asleep (listen-only)
OBD CAN                 can1     7 / 2            Battery and charger data (optional)
======================= ======== ================ =============================================================

While the car is awake, the gateway also sends the powertrain data on KCAN. During an AC charge, KCAN can go to
sleep. OVMS then uses FCAN, see `Charging While KCAN Sleeps`_. For the OBD CAN, see `OBD Diagnostics (optional)`_.

The adapter is an extension of the car harness. All pins are connected straight through. The CAN pairs are
twisted pairs (for example from CAT6 cable). The part number of the connector is VW 8E0972420. Buy the male and the
female connector.

.. image:: j533_to_ovms.svg

.. image:: adapter.jpg
    :width: 480px

------------
Installation
------------

Installation does not require removal of any trim pieces.
The J533 gateway module is located under the steering wheel, above the pedals.
Position yourself face-up under the dashboard — you should see the gateway
module with its red connector from there.

.. image:: installing_position.jpg
    :width: 480px

.. image:: gateway.jpg
    :width: 480px

Unplug the red connector, plug in the adapter, connect the OVMS module to the
adapter, and tuck it somewhere in the dashboard.

-------------------
Basic Configuration
-------------------

Select the VW e-Golf vehicle module. OVMS shows data when the car is awake.

To use the optional OBD diagnostics:

1. Make sure that the OBD CAN is connected to can1 (see `Adapter`_).
2. Enter ``config set xvg obd.enable yes``.
3. Charge the car for a minimum of 10 minutes.
4. Enter ``xvg obd status``. Make sure that "Battery health" shows a capacity in Ah.

If ``xvg.b.variant`` shows 0, set the battery variant (see `Battery Variant`_).

----------------
Support Overview
----------------

=========================== ==============
Function                    Support Status
=========================== ==============
Hardware                    Any OVMS v3 (or later) module. Vehicle support: 2014–2020
Vehicle Cable               Harness adapter for J533 gateway module (see above)
GSM Antenna                 1000500 Open Vehicles OVMS GSM Antenna (or compatible)
GPS Antenna                 1020200 Universal GPS Antenna (or compatible)
SOC Display                 Yes
Range Display               Yes
Cabin Pre-heat/cool Control Yes
GPS Location                Yes (decoded from KCAN frame 0x486)
Speed Display               Yes
Temperature Display         Yes (see list of metrics below)
BMS v+t Display             Yes, with the OBD diagnostics, while charging (see below)
TPMS Display                No
Charge Status Display       Yes
Charge Interruption Alerts  No
Charge Control              Charge-current limit, start/stop (see below)
Lock/Unlock Vehicle         No
Valet Mode Control          No
12V Charging Status         Yes (``v.e.charging12v``, see below)
Doors, Windows, Lights      Doors, locks, window positions, bonnet, side lights (see below)
Others
=========================== ==============

-------------------
12V Charging Status
-------------------

* ``v.e.charging12v`` is set while the DC-DC converter charges the 12V battery. The e-Golf has no alternator, so
  this is whenever the HV system is up: the HV-system-active bit of KCAN frame 0x187 (bit 15, ``HV_Bordnetz_aktiv``
  of ``Motor_EV_01`` in opendbc), HV charging in progress, or remote climate running. It clears when KCAN goes silent
* OVMS Power Management (``power`` config) relies on this metric to tell whether the 12V battery is being charged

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

All read from the comfort bus while the car is awake. The values are kept while the car sleeps (windows and locks
cannot change then).

================================ =========================================================================
Metric                           Meaning
================================ =========================================================================
``v.d.fl`` … ``v.d.rr``          Door open (standard metrics), ``v.d.trunk`` tailgate, ``v.d.hood`` bonnet
``v.e.locked``                   All doors locked (key fob, keyless entry or central-lock button)
``xvg.v.d.lock.fl`` … ``rr``     Door locked, per door
``xvg.v.d.window.fl`` … ``rr``   Window position in % open (0 = closed, 100 = fully open, -1 = not seen yet)
``xvg.v.e.sidelights``           Light switch in the side-light position
``xvg.v.rhd``                    Steering side reported by the car: ``yes`` = right-hand drive
================================ =========================================================================

* The car's unlock setting (infotainment menu: all doors, single door or vehicle side) decides which doors a key
  fob press or a door handle unlocks, and on a car locked from inside a door's inside handle unlocks only that
  door. Each door reports its own lock state: the per-door lock metrics show which doors are unlocked, and
  ``v.e.locked`` reads ``no`` as soon as one door is unlocked
* Left / right: the car reports doors, windows and locks per driver / passenger side. OVMS maps them to left / right
  using ``xvg.v.rhd``. Verified on a left-hand-drive car and on a right-hand-drive car (UK); please report
  anything shown on the wrong side in a
  `GitHub issue <https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3/issues>`_

---------------------
Cabin Climate Control
---------------------

* Temperature setpoint is set in the car's infotainment system (e-Manager)
* Climatise on battery power is force-enabled
* OVMS may show the car as charging/plugged-in even if it is not charging/plugged-in
* Climate control heats or cools the cabin only. For window heating, see `Window Heating`_
* The outside temperature ``v.e.temp`` comes from the outside sensor's unfiltered value while the car is switched off,
  and from the instrument cluster's filtered value (the one on the dashboard) while it is on, as in VW's own
  telematics unit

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

Charge control only applies to the default settings in the car, not the user defined charge locations/departure timers.

This means:

* Current limit does not apply by default if you have departure timers enabled because the car will not use the default settings.
* The moment you use the charge control feature the car will switch to the default charge profile (profile 0,
  "Optionen") and charge immediately with its settings, including its charge limit. Where profile 0 sets no limit
  (``xvg charge profile list`` shows ``-`` under TgtSoC), the car charges to 100% SoC
* You cannot switch back to your departure timer via OVMS, press the delayed charging button on the charge port

Furthermore to make it compatible with climate control:

* When climate control is started while charging you have to turn off climate control first before you can stop charging
* Enabling climate control while plugged in will cause the car to start charging again
* To avoid climate preconditioning from starting when using the charge start command while unplugged the flag "climatise on battery" is cleared
* Climate, window heating, charge start / stop and charge current commands run one at a time, as each one goes
  through the same profile in the car. A command sent while another is still running (usually a few seconds) is
  refused with an alert, e.g. "Charge refused: a Climate command is still running — try again shortly"
* If the car accepts a climate, charge or window heating start and then reports it as failed (for example,
  climate while the car is in use), the command ends at once with "not started by the car (it processed the
  start and reported it failed)". OVMS does not send it again.

Charge current limit accepts any whole amp value from 2A to 32A (32A = Max). The car's own screen only
offers 5A, 10A, 13A and Max and shows any other value as 10A (display only); the car charges with the
value that was set. 2A, 5A, 10A, 13A and Max have been tested on the car. 2A is the lowest value that
charges steadily: at 1A the car keeps stopping and restarting the charge.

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
``xvg.v.c.bcu.startreason``         What started the charge: ``timer 1`` … ``timer 4``, ``immediately`` …
``xvg.v.c.bcu.raw``                 The car's charge status bytes, for diagnosis
``xvg.v.c.plug.state``              ``plugged`` / ``unplugged``
``xvg.v.c.plug.supply``             Power supply: ``inactive``, ``active``, ``charging station connected``
``xvg.v.c.plug.lock``               Charge port lock: ``locked`` / ``unlocked``
``xvg.v.c.plug.lockerror``          Charge port lock error: ``no error``, ``auto-lock error``, ``unlock error``
=================================== =========================================================================

* The value names come from VW's firmware. Most abort reasons have not been seen on a car yet. A value the
  firmware does not define reads ``unknown (N)``; ``no data`` means nothing has been received yet
* The climate metrics reset once nothing has been received from the battery control unit for 30 s (climate cannot
  run while the car sleeps). The plug and charge metrics keep their last values, as the car can charge while asleep
* While the car is not switched on, ``v.e.hvac`` follows the remote climate state (on while ``running``). While it
  is switched on, or before the climate status has been received, ``v.e.hvac`` comes from the climate control unit
  as before. ``v.e.heating`` and ``v.e.cooling`` follow the climate mode
* A "power reduction" reported while climating counts as ``running``: the car keeps heating at reduced power
* Alerts: ``xvg.climate`` when remote climate or seat / window heating stops or does not start for a reason (sent
  only if it does not run again within 15 s, and not when the driver switches the car on or opens it);
  ``xvg.charge`` when charging is aborted or the charge port lock reports an error
* When the battery control unit rejects a command, the failure alert and the command's output give the car's
  error code. Codes seen on the car also get a name: "start refused, charge plug not locked (error 0x42)" was
  sent for a charge start with the charge cable unplugged, and with it plugged in but not locked. Any other code
  reads "unknown error (error 0xNN)"

--------------------------
Charging While KCAN Sleeps
--------------------------

The car keeps AC charging with KCAN asleep, and FCAN then still carries the charge frames. While KCAN is
silent (10 s without a frame), the module takes these from FCAN instead:

* SoC (0x131), pack current / voltage / power and charge current / power (0x191), charging state, type and time to
  full (0x594), pack temperature (0x59E) and energy content (0x5CA)
* The battery control unit's plug, charge and climate status (see `Climate and Charge Status`_)

Notes:

* The range estimate is not in this set: it keeps its last value until KCAN wakes up
* FCAN carries about 900 frames per second. A hardware filter in the CAN controller lets only the frames above
  through (about 70 per second), so the extra CPU load stays small. It is set again whenever ``can2`` restarts,
  e.g. after ``can can2 start``. For an unfiltered capture, clear it with ``can can2 setaccfilter`` (no arguments)
* While KCAN is awake, FCAN frames are ignored: KCAN carries the same values
* ``power can2 off`` stops the FCAN fallback until ``can can2 start listen 500000`` or a reboot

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
3. Lock the car. Keep the key a minimum of 20 yards (approximately 18 m) away from the car.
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
