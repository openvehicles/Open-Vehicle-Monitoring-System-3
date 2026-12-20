===============================
VW e-Golf: Dashboard web plugin
===============================

**Remote climate and window heating for the VW e-Golf (VWEG), plus battery health and a status overview**

- :download:`vwegolf-climate.htm`

Requires the VWEG vehicle module of a firmware newer than release 3.3.006 (``xvg windowheat``, car
state and battery health).

--------
Features
--------

- **Readiness strip:** SOC, 12V voltage, 12V charging, plug state, parked time, car state
  (asleep / awake / charging / on, with the reason). The 12V value turns red on a 12V alert.
- **Climate:** start/stop remote climate (``climatecontrol on|off``) with cabin, target and outside
  temperatures, BCU climate mode and state, and battery draw.
- **Target temperature:** 15.5–30.0 °C slider; "Save to car" writes charge profile 0
  (``xvg charge profile set 0 temp <°C>``), the same value the MIB shows.
- **Window heating:** front, rear or both (``xvg windowheat on|off front|rear|both``). Front only and
  rear only are experimental. Some cars switch the windscreen heating off after about 5 s.
- **Vehicle status:** read-only cards for vehicle (incl. per-door locks, window positions,
  sidelights), HV battery (incl. state of health, capacity in Ah, full cycles, cell spread, battery
  variant 190 / 300), charging and module metrics.
- **Charging values:** the card shows if power and current are from the mains or the battery side.
  With ``config set xvg obd.enable yes`` it also shows the efficiency (AC charging) and the energy of
  the current or last charge. These rows are hidden while there are no values.
- **Read battery data:** ``xvg obd read``, or ``xvg obd read wake`` after confirmation when the car
  is asleep. Needs ``config set xvg obd.enable yes``. The command returns at once; the values follow
  within seconds, or about a minute when the car has to be woken.
- **Last command:** the command sent and the module's reply; refusals ("another command is in
  progress", "The command was rejected …", "Not read: …") are highlighted.
- **Details (debug):** raw BCU climate, charge and plug metrics, car state reason, battery variant
  source and BMS mode, and a switch that shows the metric name under each value.

Opening the page never wakes the car: all status comes from metrics the module already has. When the
car is asleep (``xvg.v.state`` = off) or its state is unknown, every button asks for confirmation
before sending a command that wakes it.

------------
Installation
------------

From the plugin store (the module needs internet access):

1. Open the OVMS shell and enter ``plugin install vwegolf``.
2. Restart the module. The page *e-Golf Dashboard* is then in the Vehicle menu.

To update, enter ``plugin update vwegolf`` and restart the module.

The plugin store does not check the firmware version. Make sure that your firmware is newer than
release 3.3.006 before you install the plugin.

Manual installation
^^^^^^^^^^^^^^^^^^^

1. Save :download:`vwegolf-climate.htm` to your computer.
2. In the OVMS web UI, open Config → Web Plugins. Add an entry of type Page with the name
   ``vwegolf-climate`` and save the list.
3. Click the Edit button of the entry. Recommended setup:

   - Page:          ``/usr/vwegolf-climate``
   - Label:         e-Golf Dashboard
   - Menu:          Vehicle
   - Authorization: Cookie

4. Paste the file content into the editor and save. The page is then in the Vehicle menu.

To update, open the editor of the same entry and paste the new version.

Use only one of the two methods. If you change from the manual installation to the plugin store, remove
the manual entry first. If not, the page is in the menu two times.

-----
Notes
-----

- Climate and window heating commands are fire-and-forget: the reply only says the request was
  accepted. The status pills and badges update as the BCU reports, roughly every 13 s while awake. If
  a command is refused or fails, the web UI shows the reason in a pop-up alert.
- Right after a module restart, some fields show a default until the car has reported them: doors,
  trunk and hood "closed", sidelights "off", gear "P/N". The door locks show "–" if the car was locked,
  else "unlocked". Temperatures and power can show 0.
- The target temperature write blocks while the car wakes and answers (up to about 22 s).
- Scheduled climate preconditioning needs a firmware change (registering the framework's
  precondition schedule page) and is not part of this plugin.
