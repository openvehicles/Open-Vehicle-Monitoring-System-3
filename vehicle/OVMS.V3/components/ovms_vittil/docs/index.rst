====================
Vittil Crash Reports
====================

Vittil is a crash reporting service for ESP32 firmware. With this component a
module that crashes sends a summary of the crash to a Vittil project on its
next boot. The project shows it decoded, with the task, the cause, the
backtrace as functions and source lines, and the last log lines before the
crash.

The component is off by default. A firmware built with it sends nothing
without a project key: the project's own, set in the build, or one set on a
module.

It runs beside the module's own crash record (``boot status`` and the debug
crash notification), which is unchanged. On a crash the SDK keeps its summary
first and then hands over to the ESP-IDF panic handler and the OVMS error
callback as before.

--------
Building
--------

Turn on ``Include support for Vittil crash reports`` under ``Component
Options`` in ``make menuconfig`` (``CONFIG_OVMS_COMP_VITTIL``). The SDK is the
component ``components/vittil``, and ``components/ovms_vittil`` connects it to
the OVMS configuration and events. With the option off nothing of either is
built.

The SDK sends through the module's own network stack: Mongoose on the network
manager task. The option needs Mongoose built with SSL/TLS
(``CONFIG_MG_ENABLE_SSL``), as Pushover does. The server is verified against
the root its certificate chains to, GTS Root R4, which the component carries
itself (``components/ovms_vittil/trustedca``). The module's trusted CA list
is not used for it and is unchanged.

-------------
Turning it on
-------------

Sign up in the Vittil app (https://app.vittil.io) and copy your project key
from Settings. Put it in the
``sdkconfig`` you build from, with the option::

    CONFIG_OVMS_COMP_VITTIL=y
    CONFIG_VITTIL_PROJECT_KEY="<key>"

That is all. Every build uploads its ELF file to the project after linking
(see Decoding), and every module flashed with the build reports to the
project from its first boot, with nothing to set on the module.

The key can only send crashes and pings into its own project. A project that
keeps it out of its repository adds the second line in its release build.

A single module can report to another project, with a key of its own::

    OVMS# config set vittil key <key>

Reporting with that key starts at once and after every boot from then on. It
is stored as a protected configuration parameter and is not shown by ``config
list``. A firmware built without a key reports only from modules that have
one set this way. To go back to the build's key, remove it and reboot the
module::

    OVMS# config rm vittil key
    OVMS# module reset

------------
What is sent
------------

All of it goes to the Vittil service over HTTPS, and only with a key.

A ping every 30 minutes on Wi-Fi, every six hours on the modem (both are build settings)
  The module's factory MAC address as its device id, the firmware version,
  the build id and three figures of free heap memory. The project uses it to
  show which modules are alive and on which version.

A crash summary, on the boot after a crash
  The id, the version, the build id, the ESP-IDF version, the reset reason,
  the uptime and the time of the crash, with what the panic left. That is
  the cause, the fault address, the CPU registers, the backtrace addresses,
  the name of the crashed task and the last 512 bytes of the log.

Log lines can carry locations, vehicle ids and network names. A firmware
built with ``CONFIG_VITTIL_SUMMARY_LOG_BYTES=0`` sends no log lines.

No vehicle metrics, no configuration values and no core dump are sent, unless
the firmware is built for full reports (below).

The summary is kept in RTC memory until the service has it. A module without
a network keeps it across reboots and sends it when a network is there. It is
lost if the module loses power before that.

--------
Decoding
--------

The service turns the addresses into functions and lines with the ELF file of
the build that crashed. A crash from a build whose ELF the project does not
have is shown with its addresses.

With the key in the build (``CONFIG_VITTIL_PROJECT_KEY``) there is nothing
to do: ``make`` uploads ``ovms3.elf`` to the project after linking, once for
each new ELF, a release build as any other. The upload never stops a build;
one that could not be made is tried again by the next build.

A module with a key of its own reports to a project the build did not upload
to. Upload that build's ELF file there once, with ``Upload ELF`` on the
issue's page in the Vittil app.

------------
Full reports
------------

A crash summary has the backtrace of the task that crashed. A core dump has
more: the arguments and local variables of each of its frames, the frames of
every other task, and the firmware's global and static variables. The SDK stores one in
flash at the crash and sends it on the next boot in place of the summary.

The firmware is built with ESP-IDF's core dump to flash: in ``make
menuconfig``, ``Component config`` > ``Core dump`` > ``Data destination`` set
to ``Flash`` (``CONFIG_ESP32_ENABLE_COREDUMP_TO_FLASH``).

The dump is stored in a ``coredump`` partition when the partition table has
one. The standard partition table has none, and an OTA update does not
change a module's partition table. With that setting alone, such a module
sends a summary.

To get a core dump on a module with no ``coredump`` partition, turn on a
second setting: ``Component config`` > ``Vittil`` > ``Advanced`` >
``Coredump in the NVS partition`` (``CONFIG_VITTIL_COREDUMP_NVS``). It works
on an installed module by OTA. The SDK then keeps the dump in the NVS
partition (16 KiB):

- At the crash, the dump is written into the NVS partition, cut to fit.
- On the next boot, before ``app_main()`` starts NVS, the SDK copies the dump
  to RAM and erases the partition. NVS starts empty and the firmware runs as
  before.
- Once the network is up, the dump is sent and the copy is freed. If the
  module restarts before that, the crash is sent as a summary.

A crash erases what NVS held. On OVMS that is the Wi-Fi calibration, which
is made again; the configuration is in the ``store`` partition and is not
touched. In 16 KiB a dump holds the crashed task, with its arguments and
local variables, the last log lines, and as many of the other tasks as fit
(7 to 11 in the tests on a module). If the crashed task alone does not fit,
the crash is sent as a summary.

For a whole dump, with every task and the global and static variables, add a
``coredump`` partition to the partition table and flash by cable. A table
that has a ``coredump`` partition always uses it. The NVS setting then does
nothing, and the NVS partition is not touched::

    coredump, data, coredump, <offset>, 256K

A dump larger than its partition is cut to fit, the global and static
variables first, then the other tasks. The crashed task is never cut. The report says what
was left out.

A core dump holds the stacks of all tasks and the firmware's static
variables, as they were at the crash. The heap is not in it. Stacks and
variables can hold any value the firmware was working with, so a dump can
carry more than log lines do.
