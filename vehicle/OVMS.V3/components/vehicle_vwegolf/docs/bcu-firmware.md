# Battery Control Unit (BAP LSG 0x25): what the firmware accepts

Static analysis of the firmware of the e-Golf on-board charger (part 5QE915682), which hosts the BAP
Battery Control function (LSG 0x25). It answers three questions for anyone writing an ASG (client) for
this channel, as OVMS does:

- which SET requests the BCU accepts, with which payloads, and what it rejects;
- what the charger does with the stored profile values, in particular `maxCurrent`;
- when profile changes are written to flash.

The wire protocol and the OVMS implementation are described in [bat-ctrl-bap.md](bat-ctrl-bap.md).
Addresses below refer to software version 4120. They help anyone who wants to check the findings in the
same image; they are not needed to use the results.

> Use at your own risk. A wrong write can stop the car from charging (see `maxCurrent`) or reset all
> charge profiles (function 0x0D).

## Scope and method

- **Firmware:** software version 4120 (2019-04) for hardware 5QE915682 AF/AG/AP/BG/BH/BL/BM/CB/CC/M,
  project tag `EV_OBCSinglPhaseKLOMQB16P`. CPU: Infineon TriCore TC178x.
- **Which cars:** software versions 3017, 3018, 4006, 4017, 4114 and 4120 all advertise the same BAP
  function list (`78 07 fe e0`), which matches what the validated car (2020 e-Golf) sends on the bus.
  Version 4531 (hardware BB/BS/BT, Dec 2019) is a different build with more functions; it is not
  covered here.
- **Tools:** Ghidra, processor `tricore:LE:32:tc176x`. The application image loads at **0x80010000**,
  with a cached mirror at 0xA0010000. The first 64 KB of program flash hold the bootloader, which is not
  part of the flash file. The global base registers are 0, so all data is addressed absolutely.
- **Ghidra pitfalls:** Ghidra does not turn TriCore `movh.a` + `lea` pairs into cross-references, and
  its C output drops pointers passed as stack arguments. To follow a RAM variable, scan the raw image for
  `movh.a` followed by a load, store or `lea` with the variable's low 16 bits as offset, and read the
  disassembly around each hit.
- The BCU is also a BAP **client** of LSG 0x11 TimeDate (CAN 0x17331102): timers run on the instrument
  cluster's clock.

## BAP configuration

| address | content |
|---|---|
| `0xa00b6910` | LSG 0x25 descriptor: config `03 00 25 00 04 01`, static function bitmap `38 07 ff e0`, 18 functions |
| `0xa00b660c` | per-function table, 40 bytes per entry: LSG, function, class, flags, RX and TX buffer sizes |
| `0xa00b6944` | functions with segmentation buffers: LSG 0x11 {01, 03, 1b, 1c}; LSG 0x25 {14, 15, 16, 17, 19, 1a} |
| `0xa00b811c` | advertised config and function list: `03 00 25 00 04 01`, `78 07 fe e0 00 00 00 00` |

The static bitmap includes function 0x17 (timer slot 4) and omits 0x01; the advertised list includes
0x01 and omits 0x17. Timer slot 4 exists in the BAP layer but is switched off in the application.

## Request handling

Received requests are dispatched by (LSG, function):

| dispatcher | requests | LSG 0x25 handlers |
|---|---|---|
| `0x800ae278` | with data | 0x10 `80022958`, 0x13 `80022dd8`, 0x14 `80022ad8`, 0x15 `80022bd8`, 0x16 `80022cd8`, 0x17 empty stub, 0x18 `80022780`, 0x19 `80022a68`, 0x1a `800229f8` |
| `0x800ae5c8` | 1 byte | 0x0d `80022ec0` |
| `0x800ae638` | without data | 0x0e, 0x0f, 0x11, 0x12 (Get: send a status), 0x18 |

Handlers see three request kinds: SetGet with data, Get, and method start (only 0x18). A Get on any
property sends that property's status. Errors are sent back as a BAP error with one of these codes:

| error | meaning |
|---|---|
| `0x41` | value out of range or malformed (wrong length, bad field value) |
| `0x42` | start refused in the current state (0x18) |
| `0x44` | the temperature unit in a profile-0 write differs from the unit currently in use |
| `0x46` | timer enable mask > 7 |

## Functions an ASG can write

| fct | name | SET payload | validation and effect |
|---|---|---|---|
| **0x0D** | SetFactoryDefault | 1 byte | bit0 = 1 resets all charge profiles and PowerProvider data to defaults and marks them for saving. **Never send.** |
| **0x10** | PlugState / lockSetup | 2 bytes | high nibble of byte 0 = lockSetup: `0` unlock, `1` lock, `F` no change; anything else → 0x41. Unlock raises a charge-cable unlock request when the unit reports the cable as lockable; the request clears itself after about 100 task cycles. Lock is stored but triggers nothing. The low nibble and byte 1 are ignored. |
| 0x11, 0x12 | ChargeState, ClimateState | — | read-only |
| **0x13** | TimerState (enable mask) | 2 bytes | byte 0 > 7 → **0x46**, so slot 4 (bit 3) is refused. Bits 0–2 enable slots 1–3; clearing a bit disables a slot only if it is programmed. Byte 1 is ignored. |
| **0x14–0x16** | timer slots 1–3 | 8 bytes | One-shot (byte 5 bit 0 = 1): 0x41 if year = `ff`, month outside 1–12, day outside 1–31, hour > 23 or minute > 59. Recurring (bit 0 = 0): 0x41 if hour > 23, minute > 59 or no weekday set. **Minutes need not be multiples of 5, and dates in the past are not refused.** The profile reference (byte 6) is not checked here. |
| **0x17** | timer slot 4 | 8 bytes | accepted by the BAP layer and then ignored. Not advertised. |
| **0x18** | Immediately (start / stop) | 2 bytes, method start | byte 0 = profile ID, used if ≤ 10 and the profile exists (profile 0 always, 1–10 when named), otherwise profile 0. Byte 1 bit 0 = start (1) / stop (0). See below. |
| **0x19** | profile array | ≤ 86 bytes | see below |
| **0x1A** | PowerProvider array | ≤ 137 bytes | same array handling as 0x19; record layouts not analysed |

### 0x18 start / stop

The profile ID only selects which profile's `operation` bits decide what a start or stop acts on:

| request | effect |
|---|---|
| start, profile has the charge bit | "charge now", if external power is present |
| start, profile has the climate bit | "climate now", if external power is present or profile 0 allows climate on battery (operation bit 2) |
| start, profile 0 operation2 bit 0 / bit 1 | front / rear window heating. operation2 exists only in profile 0, so this ignores the ID. |
| stop, profile has the charge bit | drop "charge now" |
| stop, profile has the climate bit | request climate stop |
| stop | clear the window-heating requests |
| error 0x42 | start of a charge profile without external power, or of a climate profile without external power while profile 0 forbids climate on battery |

The charging side does not receive the profile ID. It reads the request flags and the stored tables
of all profiles, so the current limit and target SoC of a "charge now" come from profile 0 (see
`maxCurrent` below), whichever profile ID was started.

After a start, the BCU waits until the function runs or a timeout passes, then sends the method result
`49 58 <bit0>` (1 = started).

**A stop while charging pulses "charge now".** If a charge is running and was not started by 0x18,
a stop briefly raises the "charge now" request before dropping it. The charge scheduler sees that as a
switch to immediate charging, and the following drop returns it to timer charging only if a departure
timer applies at that moment. This is why the OVMS charge stop (profile 0 armed for charging, then
`29 58 00 00`) leaves the car in immediate charging mode.

### 0x19 profile writes

Array header after the 2-byte BAP header: `[ASG id:4 | transaction:4] [mode] [start] [count] (records…)`.
The low nibble of `mode` is the record address (RA); bit 6 means a position byte follows. The reply
echoes `transaction | 0x80`.

- **A queued request with the same first byte (ASG id and transaction) is dropped.** Use a new
  transaction number for every write.
- **SET: exactly one record** (count = 1), else 0x41. The record length must match the RA's field
  set; a name must be shorter than 62 bytes.
- **GET:** count ≥ 1 and start ≤ 10, else 0x41. A reply carries at most 4 records.

Fields per record address:

| RA | fields |
|---|---|
| 0 | all |
| 1 | operation, maxCurrent, targetChargeLevel, providerDataId, name |
| 2 | operation, maxCurrent, targetChargeLevel, name |
| 3 | name |
| 4 | operation, maxCurrent, minChargeLevel, temperature, temperatureUnit, leadTime, holdingTimePlug |
| 5 | operation, operation2, maxCurrent, targetChargeLevel, providerDataId, name |
| 6 | operation, operation2, maxCurrent, targetChargeLevel |
| 7 | operation, operation2, maxCurrent, minChargeLevel, temperature, temperatureUnit, leadTime, holdingTimePlug, holdingTimeBattery |
| 15 | position only |

What a write stores and checks:

| field | stored for | check |
|---|---|---|
| position | 1–10 | > 10 and not `ff` → 0x41 |
| operation | every profile | none |
| maxCurrent | every profile | none; the charger uses only 1–32 (see below) |
| operation2 | **profile 0 only** | none |
| minChargeLevel | profile 0 only | > 100 → 0x41 |
| targetChargeLevel | profiles 1–10 only | > 100 → 0x41 |
| minRange, targetChargeDuration, targetChargeRange, unitRange, rangeCalc | **never stored** | — |
| temperature | profile 0 only | °C: raw 55–200 (15.5–30.0 °C); °F: raw 36–152; else 0x41 |
| temperatureUnit | profile 0 only | must equal the unit in use, else 0x44 |
| leadTime | profile 0 only | none |
| holdingTimePlug, holdingTimeBattery | profile 0 only | > 60 (minutes) → 0x41 |
| providerDataId | profiles 1–10 | none |
| name | profiles 1–10 | shorter than 62 bytes |

## maxCurrent

`maxCurrent` is the charge current limit per phase in whole amps. The car's own screen offers 5, 10,
13 A and Max (32 A) and shows any other value as 10 A, but that is display only: **the charger uses
any value from 1 to 32 as a plain cap**.

1. **Stored as written.** A SET stores any byte with no check and no error, and the BCU reports the
   stored byte back.
2. **Passed to the charger only if 1–32.** After each accepted write (`a001ff58`), and for all
   profiles at start-up (`a001fb90`), the BAP module copies maxCurrent into the charger's table only if
   1 ≤ value ≤ 32. For 0 and 33–255 the copy is skipped and the charger keeps the slot's last value.
   targetChargeLevel has the same kind of gate (≤ 100).
3. **Which profile counts.** The charging model (`a0059160`) takes two values from the table
   (`a0073158`): profile 0's maxCurrent and the maxCurrent of the profile assigned to the active
   departure timer.
4. **The limit.** `a0074d58` sets the charge current limit to the lowest of:
   - profile 0's maxCurrent for immediate charging, or the timer profile's maxCurrent for timer charging;
   - a 3-bit limit received over CAN: 0 → 6 A, 1 → 10 A, 2 → 13 A, 3 → 16 A, 4 → 32 A, anything else
     → no limit (sender not identified);
   - four further inputs that were not identified.

   The result has 0.5 A resolution.

Consequences:

- **1–32 A, including values the car's screen does not offer (7, 20 A …):** used as written. On the
  car, 2, 5, 10, 13 and 32 A have been tested.
- **0 or 33–255:** the write succeeds and is reported back. Until the next restart the charger keeps
  the previous limit. At start-up the charger's table is cleared to 0 and only values 1–32 are copied
  in, so after the next restart **the profile has a 0 A limit: the car does not charge with it.** On
  the car, a value above 32 stopped charging until the profiles were reset to factory defaults in the
  car's e-Manager menu. Writing a valid value should also restore charging (not tested).
- Departure-timer charging uses the timer profile's limit, not profile 0's.
- Values below 6 A are below the usual charging minimum. On the car, 2 A charges steadily (the car
  estimated about 14 h from 66 % to 100 %). At 1 A the car keeps stopping and restarting the charge,
  probably because 1 A barely covers the car's own consumption while charging.
- On the car, a charge that is already running keeps its current after a profile edit until the charge
  is started again with 0x18. The static trace above found no latch between the BAP write and the limit
  calculation, so this happens further along the charger path (not traced).

## When profiles are written to flash

The profile table lives in RAM and is kept in data flash through AUTOSAR NvM, block 0x32 (RAM copy
`0xd000c920`, 0x37b bytes, defaults in flash at `0xa00be298`). It holds every profile field, including
names and maxCurrent.

- **Start-up:** NvM_ReadAll restores the block, and the BAP module copies it into its tables.
- **While awake:** in every cycle of the BAP task, the module copies its tables into the NvM block and
  marks the block changed (NvM_SetRamBlockStatus), whether or not anything changed. No code writes the
  block immediately (NvM_WriteBlock is never called for it).
- **Shutdown:** the only NvM_WriteAll call is in the ECU's shutdown sequence (EcuM state GO_OFF_ONE).

So the profiles are written to flash **once per ECU shutdown**. The number of profile writes while the
car is awake does not affect flash wear. Frequent changes, for example to follow surplus solar power,
add no flash writes.

## Charge mode: immediate or timer

The charge mode flag (ChargeState start reason 5 = immediate, 1–3 = timer) comes from one scheduling
state machine (`a0078288`). The flag is stored across sleep.

| input | effect |
|---|---|
| BAP 0x18 "charge now" request | rising edge → immediate; falling edge → timer, if a departure timer applies |
| a departure timer applies (next start ≤ now, with SoC and plug conditions) | without it, the mode stays at or falls back to immediate |
| next departure time changed (timer reprogrammed) | → timer |
| a received CAN bit, likely the "delayed charging" button | rising edge → timer |
| a received CAN bit (PDU 9, byte 4 bit 1) | clears the immediate latch |
| charge type 2 or 3 (likely DC) | always immediate |

There is no single BAP command that selects timer charging. Besides the button, the only
BAP-reachable switch to timer mode is changing the next departure time with a timer SET, which has not
been tested.

## Read-only functions

0x01 GetAll, 0x02 BAP-Config (6 bytes), 0x03 FunctionList (8 bytes), 0x04 Heartbeat (1 byte),
0x0E FSG-Setup (6 bytes), 0x0F FSG-OperationState (1 byte), 0x11 ChargeState (9 bytes),
0x12 ClimateState (7 bytes).

## Notes for ASG implementations

- Keep maxCurrent within 1–32 A. OVMS writes 2–32 A, because 1 A does not charge steadily.
- Use a new transaction number for every array write, and one record per profile SET.
- Do not send 0x0D.
- Timer slot 4 cannot be used. Timer minutes need not be multiples of 5.
- A non-zero profile can be started with 0x18 when it exists (`29 58 02 01`).
- Climate run time: holdingTimeBattery, holdingTimePlug (0–60 min) and leadTime are writable in profile
  0 (RA 0 or 7). Whether they set the run time of an immediate start has not been tested.
- Charge-cable unlock looks possible with `29 50 0f 00` (lockSetup 0). Untested; it only acts while
  the unit reports the cable as lockable.

## Open questions

- The vehicle-state inputs behind error 0x42 and the cable unlock are not traced to CAN signals.
- PowerProvider (0x1A) record layouts.
- How the timer scheduler treats the profile reference and dates in the past.
- The sender of the 3-bit CAN current limit and the four other inputs to the limit.
- Where a running charge latches its current.
