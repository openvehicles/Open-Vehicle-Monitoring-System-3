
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

The adapter connects to the J533 gateway harness connector, giving access to
the Comfort CAN (KCAN) and Powertrain CAN (FCAN) buses.  While the car is
awake, everything the module reads arrives on KCAN: the J533 gateway rebroadcasts
the powertrain/HV frames (VIN, gear selector, SoC, pack current/voltage, speed)
onto KCAN.  During AC charging the car lets KCAN sleep, so the module also
listens on FCAN (listen-only, it never transmits there) and uses it only while
KCAN is silent, see `Charging While KCAN Sleeps`_.

The adapter extends the car harness — pins are connected straight through,
with the CAN pairs run as twisted pair (e.g. from CAT6 cable).  The
connector part number is VW 8E0972420 (buy both male and female).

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

After selecting the VW e-Golf vehicle module, data should start flowing in
once the car is awake.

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
BMS v+t Display             No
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
