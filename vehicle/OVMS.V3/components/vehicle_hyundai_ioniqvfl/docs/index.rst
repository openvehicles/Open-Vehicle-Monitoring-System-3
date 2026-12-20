=================
Hyundai Ioniq vFL
=================

**Hyundai Ioniq Electric (28 kWh)**

- Vehicle Type: **HIONVFL**
- Log tag: ``v-hyundaivfl``
- Namespace: ``xhi``
- Maintainers: `Michael Balzer <dexter@dexters-web.de>`_
- Sponsors: Henri Bachmann, Tóth Lajos
- Credits: `EVNotify <https://github.com/EVNotify>`_, `hokus15 <https://github.com/hokus15/pioniq>`_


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
Range Display               Yes
GPS Location                Yes (from modem module GPS)
Speed Display               Yes
Temperature Display         Partial
BMS v+t Display             Yes
SOH Display                 Yes
TPMS Display                Yes
Charge Status Display       Yes
Charge Interruption Alerts  Yes
Charge Control              No
Cabin Pre-heat/cool Control No
Lock/Unlock Vehicle         No
Valet Mode Control          No
Others                      Charge time estimation
=========================== ==============


--------------
Custom Metrics
--------------

======================================== ======================== ============================================
Metric name                              Example value            Description
======================================== ======================== ============================================
xhi.b.range.user                         134.56km                 Current maximum user range
xhi.b.soc.bms                            78.5%                    Internal BMS SOC
xhi.c.state                              128                      Charge state flags
xhi.e.state                              13                       General/ignition state flags
xhi.sleep                                no                       Sleep mode active (polling stopped)
======================================== ======================== ============================================


--------------
Custom Configs
--------------

======================================== ============== ========= ============================================
Config name                              Default value  …unit     Description
======================================== ============== ========= ============================================
xhi ctp.maxpower                         0              kW        Default charge power limit for charge time estimations, 0 = unlimited
xhi ctp.soclimit [1]_                    80             %         SOC level for secondary charge time estimation
xhi notify.charge.delay.ccs              15             Seconds   Wait time for DC charge power to ramp up before sending the notification
xhi notify.charge.delay.type2            3              Seconds   … same for AC charging
xhi range.ideal                          200            km        Ideal range of new battery
xhi range.user                           200            km        Typical maximum user range (updated automatically)
xhi range.smoothing                      10                       Number of SOC samples, 10=~5% SOC, 0=disable
xhi sleep.enable                         yes                      Stop polling while the car is off, see :ref:`ioniqvfl-sleep-mode`
xhi sleep.v12on                          13.3           V         12V monitor charging level (car is on or charging)
xhi sleep.delay                          120            Seconds   Idle time before polling is stopped
xhi tpms.pressure.warn                   230            kPa       Tyre warning at/below this pressure
xhi tpms.pressure.alert                  220            kPa       Tyre alert at/below this pressure
xhi tpms.temp.warn                       90             °C        Tyre warning at/above this temperature
xhi tpms.temp.alert                      100            °C        Tyre alert at/above this temperature
======================================== ============== ========= ============================================

The web UI features a configuration page for this in the vehicle menu.

.. [1] Setting ``ctp.soclimit`` does not imply an automatic charge stop, there is currently no charge control.


.. _ioniqvfl-sleep-mode:

----------
Sleep Mode
----------

The module needs to send requests (polls) to the car to get data, as the Ioniq has no CAN
broadcast traffic on the OBD port. Without sleep mode, the battery status is polled every second
even while the car is parked, which keeps the car's control units awake and drains the 12V battery.

With sleep mode enabled (default), the module stops all polling while the car is switched off
and not charging. No CAN frames are sent while sleeping.

The car state is detected by the standard 12V battery monitor (see ``vehicle aux monitor status``),
which the module enables automatically: while the car is switched on (READY) or charging, the
DC/DC converter charges the 12V battery well above 13 V. When parked, the voltage drops back to
about 12–12.8 V.

- **Sleep:** the 12V battery is not being charged, the ignition is off and no charge is in progress
  for ``sleep.delay`` seconds. The log shows ``SleepGate: SLEEP``.
- **Wakeup:** the 12V monitor detects charging (average above ``sleep.v12on``), or the ignition is on
  or a charge is in progress. The log shows ``SleepGate: WAKE``. A sudden 12V rise ("blip") while
  sleeping also restarts polling for 60 seconds to check the car state.
- After a module boot, polling stays active for 120 seconds to detect the vehicle state.

The metric ``xhi.sleep`` shows if the module is currently sleeping, ``v.e.charging12v`` shows
the 12V charging state as detected by the monitor. While sleeping, the app shows the last known
values (SOC etc.).

.. note::
  Polling less frequently while the car is off does not let the car sleep: requests sent to a
  sleeping bus are not acknowledged and get retransmitted by the CAN controller, which wakes up
  the control units again (measured: 12V current draw pulsing by about 1 A with a 15 second
  poll interval). So sleep mode stops sending completely.

.. note::
  Sleep mode depends on a plausible 12V reading. Check ``metrics list v.b.12v`` while the car is
  READY and while it's parked. If the READY value stays below ``sleep.v12on``, calibrate the 12V
  measurement (``config set system adc.factor12v …``) or lower the threshold.

To disable sleep mode and poll continuously as before, use ``config set xhi sleep.enable no``
or uncheck the option on the web configuration page.


----------
Debug Logs
----------

To see debug messages in your log, component ``v-hyundaivfl`` to log level ``debug``. You can do so
dynamically (``log level debug v-hyundaivfl``) or persistent by the logging configuration.

To see all PID poll results in your log, set log level ``verbose`` for component ``v-hyundaivfl``.
It's recommended to accompany this by setting log level ``debug`` for ``events``.

