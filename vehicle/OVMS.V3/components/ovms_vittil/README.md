# Vittil crash reports for OVMS

[Vittil](https://vittil.io) is a crash reporting service for ESP32 firmware.
With this component, an OVMS module that crashes sends a summary of the crash
on its next boot. You read it at [app.vittil.io](https://app.vittil.io),
decoded: the task, the cause, the backtrace as functions and source lines,
and the last log lines before the crash.

The component is off by default and needs no code changes. It runs beside the
module's own crash record (`boot status`), which is unchanged.

`ovms_vittil` is the glue between OVMS and the Vittil SDK. The SDK itself is
the submodule `components/vittil`
([github.com/vittil-io/vittil](https://github.com/vittil-io/vittil)).

## Quickstart

1. Fetch the SDK into your OVMS tree.

       git submodule update --init vehicle/OVMS.V3/components/vittil

2. Sign up at [app.vittil.io](https://app.vittil.io) and copy your project
   key from [Settings](https://app.vittil.io/settings). Add these two lines
   to the end of `vehicle/OVMS.V3/sdkconfig`.

       CONFIG_OVMS_COMP_VITTIL=y
       CONFIG_VITTIL_PROJECT_KEY="ecr_your_project_key"

3. Build and flash. Once the module is on the network, it shows as Live on
   the [Devices](https://app.vittil.io/devices) page.

       make defconfig
       make flash

4. To test, call `abort()` once. After the reboot, the crash is on the
   [Issues](https://app.vittil.io/issues) page, decoded.

The build uploads `ovms3.elf` to your project after linking, so there is
nothing to do for decoding.

## Example

The stock OVMS firmware, built with Vittil on and crashed from its own
console.

    git clone --recursive https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3.git
    cd Open-Vehicle-Monitoring-System-3/vehicle/OVMS.V3
    cp support/sdkconfig.default.hw31 sdkconfig

Add the two lines of step 2 to the end of `sdkconfig`, then build and flash
with the module on USB.

    make defconfig
    make flash

On the module's console, join your Wi-Fi network and crash it. The third
line keeps the module on Wi-Fi after the reboot.

    OVMS> enable
    OVMS# config set wifi.ssid "your network" "your password"
    OVMS# config set auto wifi.mode client
    OVMS# wifi mode client
    OVMS# module fault

After the reboot, the crash is on the
[Issues](https://app.vittil.io/issues) page.

## Configuration

All are build settings, in `sdkconfig` or `make menuconfig`. Only the first
two are needed.

- `CONFIG_OVMS_COMP_VITTIL` (default `n`) builds the component and the SDK.
- `CONFIG_VITTIL_PROJECT_KEY` (default empty) is your project's key. Without
  one, nothing is sent.
- `CONFIG_VITTIL_PING` (default `y`) is the ping that shows a module as Live.
  With `n`, only crashes are sent.
- `CONFIG_VITTIL_PING_INTERVAL_S` (default `1800`) is the seconds between
  pings on Wi-Fi.
- `CONFIG_OVMS_VITTIL_MODEM_PING_S` (default `21600`) is the seconds between
  pings on the cellular modem.
- `CONFIG_VITTIL_SUMMARY_LOG_BYTES` (default `512`) is the log kept in a
  crash summary, about six lines. With `0`, no log lines are sent.
- `CONFIG_VITTIL_ELF_UPLOAD` (default `y`) uploads the ELF at every build
  that changes it.

One module can report to another project with a key of its own, set on its
console. It goes before the build's key.

    OVMS# config set vittil key <key>

A core dump can be sent in place of the summary. It adds the arguments and
local variables of each frame, the other tasks, and the global and static
variables. Where the dump is kept depends on your partition table.

With a `coredump` partition in the table, set one line. The dump is kept in
that partition. Adding the partition to a module means flashing by cable.

    CONFIG_ESP32_ENABLE_COREDUMP_TO_FLASH=y

    coredump, data, coredump, <offset>, 256K

With no `coredump` partition (the standard partition table), set two lines.
The dump is kept in the NVS partition (16 KiB). This works on an installed
module by OTA.

    CONFIG_ESP32_ENABLE_COREDUMP_TO_FLASH=y
    CONFIG_VITTIL_COREDUMP_NVS=y

In the NVS partition the dump is cut to fit. The global and static variables
are cut first, then the other tasks. The crashed task is never cut. On the
next boot the dump is moved to RAM and the NVS partition is erased before
NVS starts, so the firmware runs as before. A crash erases what NVS held. On
OVMS that is the Wi-Fi calibration, which is made again.

A table with a `coredump` partition always uses that partition. The second
line then does nothing, and NVS is not touched. With no `coredump` partition
and only the first line, a crash arrives as a summary.

Every setting, with its range and what it costs, is at
[vittil.io/docs](https://vittil.io/docs) and in the
[SDK's configuration page](https://github.com/vittil-io/vittil/blob/main/docs/reference.md#configuration).

## How it works

- At a crash, the SDK writes a summary (the cause, the registers, the
  backtrace addresses, the task's name and the last log lines) into RTC
  memory. Then it hands over to the ESP-IDF panic handler and the OVMS error
  callback as before.
- On the next boot, once the network is up, the summary is sent to your
  project over HTTPS. It is kept until the service has it, across reboots.
- It is sent through the module's own network stack, Mongoose on the network
  manager task. The server is verified against a root certificate the
  component carries (`trustedca`). The module's trusted CA list is not used.
- The service turns the addresses into functions and source lines with the
  ELF file the build uploaded.
- No vehicle metrics and no configuration values are sent.

## More

- [docs/index.rst](docs/index.rst), this component's page in the OVMS user
  guide, has what is sent, word for word, and full reports.
- [The SDK's README](https://github.com/vittil-io/vittil#readme) has how it
  works in detail and its footprint.
- [vittil.io/docs](https://vittil.io/docs) has all the documentation.
