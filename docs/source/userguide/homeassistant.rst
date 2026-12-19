OVMS Home Assistant Integration
===============================

Overview
--------

The Open Vehicle Monitoring System (OVMS) integration for Home Assistant connects your electric vehicle to your smart home via MQTT, creating a seamless monitoring and control experience. This integration creates Home Assistant entities for the vehicle metrics your OVMS module publishes, as they arrive.

Features
--------

* **Real-time monitoring** of vehicle metrics (battery, climate, location, etc.)
* **Remote control** of climate systems, charging, and other vehicle functions
* **Automation integration** with Home Assistant's automation engine
* **Location tracking** with GPS accuracy estimation
* **Advanced battery analytics** including cell-level data with statistical analysis
* **Secure communication** with TLS/SSL support for MQTT connections

How It Works
-------------

The integration operates through these components:

1. Your OVMS module publishes vehicle data to an MQTT broker
2. Home Assistant subscribes to these MQTT topics
3. The integration automatically:

   * Transforms MQTT messages into appropriate Home Assistant entities
   * Creates sensors, binary sensors, switches, locks and a device tracker
   * Categorizes entities by function (battery, climate, etc.)
   * Maintains real-time state based on MQTT updates
   * Provides services for sending commands back to your vehicle

MQTT Overhead and Performance
------------------------------

Data Usage and Bandwidth
~~~~~~~~~~~~~~~~~~~~~~~~

The OVMS integration uses MQTT for communication, which is designed to be lightweight and efficient for IoT devices. Typical data usage depends on:

* Number of metrics being published
* Update frequency of metrics
* Message payload size

For most vehicles, the total MQTT traffic ranges from 0.04 MB - 1 MB per day with default settings, depending on how actively the vehicle is used and how many metrics are enabled. This averages to approximately 10 MB per month when your car is connected to WiFi while at home, and driven to work around 1 hour per day.

Memory and CPU Usage
~~~~~~~~~~~~~~~~~~~~

The integration's resource footprint on Home Assistant server is minimal:

* **Memory**: Typically 10-30MB RAM depending on the number of entities
* **CPU**: Negligible impact during normal operation (1-3% on average systems)
* **Storage**: Minimal state data, primarily in Home Assistant's database

Comparison with OVMS V2 Server
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

+----------------------+------------------------------------+----------------------------------+
| Aspect               | MQTT/Home Assistant Integration    | OVMS V2 Server                   |
+======================+====================================+==================================+
| Data Transfer        | 0.04-1MB/day (~10MB/month)         | 60KB/day baseline (~2MB/month)   |
+----------------------+------------------------------------+----------------------------------+
| Protocol Efficiency  | Moderate (MQTT is IoT optimized    | Higher (uses lighter MP protocol)|
|                      | but requires more bandwidth)       |                                  |
+----------------------+------------------------------------+----------------------------------+
| Server Resource Usage| Lower (leverages existing MQTT)    | Higher (dedicated server needed) |
+----------------------+------------------------------------+----------------------------------+
| Scalability          | Excellent (thousands of clients)   | Good (limited by server)         |
+----------------------+------------------------------------+----------------------------------+
| Historical Data      | Home Assistant's native history    | Built-in data retention          |
+----------------------+------------------------------------+----------------------------------+

The V2 server generally provides better efficiency and lower data usage than the MQTT integration, while the MQTT integration offers deeper integration with home automation systems.

Optimization Tips
~~~~~~~~~~~~~~~~~

To reduce data usage:

* **MQTT (server V3) needs significantly more bandwidth than the MP protocol used by V2.** This integration needs V3, so if data usage is a concern, tune V3 as described below.
* Don't activate the App's background service mode (currently only applies to Android).
* Don't activate GPS Streaming Mode (feature #8).
* Use longer update intervals (web UI: Config → Server V2/V3). They are the seconds between updates, so a higher value sends less.

For MQTT-specific optimization:

* Configure appropriate update intervals in your OVMS module
* The module publishes metrics with QoS 0. The integration's QoS setting (default 1) applies to its own subscriptions and commands.
* Leave out metrics you don't need with the module's ``server.v3`` settings ``metrics.include`` and ``metrics.exclude``
* For large deployments, use a dedicated MQTT broker with optimized settings

Prerequisites
-------------

* Home Assistant 2026.8.0 or newer
* An MQTT broker that supports MQTT 5, such as Mosquitto or EMQX, and that both the module and Home Assistant can reach. The integration connects to it itself, with the details you enter during setup.
* OVMS module firmware 3.3.004 or newer recommended: from that version the module tells the integration each metric's unit
* OVMS Server V3 enabled

Installation
------------

Integration Installation
~~~~~~~~~~~~~~~~~~~~~~~~

1. Configure OVMS Module
~~~~~~~~~~~~~~~~~~~~~~~~

In your OVMS web UI:

1. Navigate to **Config → Server V3 (MQTT)**
2. Configure the following settings::

      Server: Your MQTT broker address
      Port: 1883, or 8883 with TLS
      Username/Password: If required by your broker
      Topic Prefix: leave empty for the default, ovms/<username>/<vehicle id>/

3. Save your configuration and start the server. To start it with the module, tick **Start server V3** under **Config → Autostart**.

The module connects with plain MQTT or MQTT over TLS, not over WebSockets. A topic prefix you enter replaces the whole default: ``ovms`` would give topics such as ``ovmsmetric/v/b/soc``. If you set one, end it with ``/`` and choose a matching topic structure in the integration.

2. Configure MQTT Broker Permissions
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The module and Home Assistant both publish and subscribe under the vehicle's topics: metrics, commands, command responses and metric requests. If your broker has access control, give both users read and write access to::

   ovms/<username>/<vehicle id>/#

With a topic prefix of your own, give access to that prefix followed by ``#`` instead. Home Assistant also needs read and write access to ``homeassistant/#`` for the connection test during setup.

3. Install the Integration
~~~~~~~~~~~~~~~~~~~~~~~~~~

Marketplace Installation (Recommended)
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

1. In Home Assistant 2026.11 or newer, go to **Settings → Marketplace** and search for **OVMS Home Assistant**. On older versions, search for it in **HACS** instead.
2. Download the integration
3. Restart Home Assistant

Manual Installation
^^^^^^^^^^^^^^^^^^^

1. Download ``ovms.zip`` from the latest release at https://github.com/enoch85/ovms-home-assistant/releases
2. Extract it and copy its ``ovms`` folder into the ``custom_components`` folder of your Home Assistant configuration
3. Restart Home Assistant

4. Set Up the Integration
~~~~~~~~~~~~~~~~~~~~~~~~~

1. In Home Assistant, go to **Settings → Devices & Services → Integrations**
2. Click on **+ Add integration** and search for **OVMS**
3. Enter the broker's address and your broker username and password. Leave the port empty to let the integration find it.
4. Choose the topic structure that matches the module (the default fits a module with an empty topic prefix), and enter the module's server username as **MQTT Username in Topic**
5. Enter the vehicle ID, as set under **Config → Vehicle** on the module. The integration suggests the ones it found.

Dashboard
---------

.. image:: homeassistant-dashboard.jpg

`Dashboard examples <https://github.com/enoch85/ovms-home-assistant/blob/main/custom-cards/dashboard.md>`_ for any car, each card with its YAML: the car with its battery, range and tire pressures, a map with the last day's trail, and `ApexCharts Card <https://github.com/RomRider/apexcharts-card>`_ charts of the battery and range, charging and the electricity price, the tire pressures and every cell.

Available Services
------------------

The integration provides several services to control your vehicle:

* **ovms.send_command**: Send any command to the OVMS module
* **ovms.set_feature**: Set an OVMS configuration feature
* **ovms.control_climate**: Control the vehicle's climate system
* **ovms.control_charging**: Control the vehicle's charging functions

Further actions are ``ovms.homelink``, ``ovms.climate_schedule``, ``ovms.tpms_map``, ``ovms.aux_monitor`` and ``ovms.refresh_metrics``. What each command does depends on what your vehicle supports.

MQTT Topic Structure
--------------------

The integration supports these MQTT topic structures:

* Default: ``ovms/username/vehicle_id/metric/...``
* Alternative: ``ovms/client/vehicle_id/...``
* Simple: ``ovms/vehicle_id/...``
* Custom: Define your own structure with placeholders

With an empty topic prefix, the module uses the default structure.

Secure MQTT with TLS
--------------------

For secure MQTT connections, you can configure TLS/SSL. This is especially important for remote connections.

Certificate Authority Setup
~~~~~~~~~~~~~~~~~~~~~~~~~~~

1. Generate certificates on your MQTT broker
2. Import the CA certificate to OVMS through the web interface:
   * Go to 'Tools' > 'Editor'
   * Create a folder at '/store/trustedca/'
   * Save your CA certificate as a .pem file in this folder
   * Run 'tls trust reload' from the OVMS shell

Configure OVMS for Secure MQTT
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

In the OVMS web UI:

1. Navigate to 'Config' > 'Server V3 (MQTT)'
2. Enable TLS
3. Set the port to 8883 (or your secure port)
4. Configure authentication if required
5. Save and restart the MQTT service

Home Assistant checks the broker's certificate as well. If your broker uses a certificate from a private CA, either make Home Assistant trust that CA, or turn off **Verify SSL/TLS Certificate** when you set up the integration. Locking and unlocking from Home Assistant needs TLS with a verified certificate: over plain MQTT, or with that check turned off, the lock entity refuses both and the integration offers no stored PIN.

Troubleshooting
---------------

If no entities are created:

1. Check if your OVMS module is publishing to the MQTT broker
2. Verify the topic structure matches your configuration
3. Enable debug logging by adding to your ``configuration.yaml``::

      logger:
        default: info
        logs:
          custom_components.ovms: debug

   *Warning! The debug output is substantial. It may fill your disk if you are not careful, don't leave it turned on.*

4. Verify ACL permissions in your MQTT broker
5. Run the ``ovms.refresh_metrics`` action to ask the module to send all its metrics again

Additional Resources
--------------------

For advanced usage, dashboard examples, and technical details, refer to the full documentation at:
https://github.com/enoch85/ovms-home-assistant

Manual Configuration (without the integration)
----------------------------------------------

As an alternative to using the integration, you can manually configure Home Assistant to work with OVMS using MQTT sensors defined in your configuration.yaml file. This approach gives you more control over which metrics are tracked and how they are displayed.

1. Setup MQTT Broker Connection
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Set up Home Assistant's MQTT integration with your broker, for example Mosquitto.

2. Configure OVMS
~~~~~~~~~~~~~~~~~

Follow the same MQTT configuration as above in your OVMS module.

3. Configure Home Assistant YAML
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Add MQTT sensors to your configuration.yaml file. Example sensors::

   mqtt:
     binary_sensor:
       - name: "OVMS 12V Battery Alert"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/b/12v/voltage/alert"
         payload_on: "yes"
         payload_off: "no"
         icon: mdi:car-battery
     sensor:
       - name: "OVMS GPS Latitude"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/p/latitude"
         icon: mdi:latitude
       - name: "OVMS GPS Longitude"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/p/longitude"
         icon: mdi:longitude
       - name: "OVMS GPS Signal Quality"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/p/gpssq"
         unit_of_measurement: '%'
       - name: "OVMS GPS Time Updated"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/p/gpstime"
         value_template: "{{ as_datetime(value | replace(' UTC', '+00:00')) }}"
         device_class: timestamp
       - name: "OVMS 12V Battery"
         state_topic: "ovms/USERNAME/VEHICLEID/metric/v/b/12v/voltage"
         value_template: '{{ value | round(1) }}'
         icon: mdi:car-battery
         unit_of_measurement: 'V'

Replace ``USERNAME`` with the module's server username and ``VEHICLEID`` with its vehicle ID. The GPS time template works when the module's time zone is UTC. Add additional sensors based on the metrics available from your vehicle.
