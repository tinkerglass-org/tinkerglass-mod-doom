# How the controllers reach Doom: reverse-engineering and internals

What is known about reading the **RC Motion 3** and the **FPV Remote Controller 3 (RC3)** on the
DJI Goggles 3 (`zv902`, firmware `01.00.1600`, kernel `5.4.123-rt59`), and how Doom uses it.
Everything was measured on that firmware. The raw captures named below are not kept in the repository. Each statement is marked:

- **measured**: seen in a capture or run of ours (the capture is named),
- **decompiled**: read from DJI's code (behavior only; no code, addresses or dumps are kept here),
- **upstream**: from [Riebart/dji-fpv-rc-3](https://github.com/Riebart/dji-fpv-rc-3) (README, `RESEARCH_LOG.md`, `rc3_input/`) or [LAP87/OpenDJI](https://github.com/LAP87/OpenDJI/tree/main/findings/protocol), not checked by us,
- **inferred**: a conclusion from the above, not proven.

Only the Motion 3 was available. **Nothing about the RC3 is verified on a device by us.**

## 0. Summary: what Doom does and why

- Doom reads the controller from its **radio frames** (about 200 a second), by **`ptrace` of the
  reading thread of `dji_gfsk_agent`**. That is the source for everything but one fallback.
- It gets the trigger lever, Back, joystick, wheel turns, wheel click and the yaw from them. It
  ignores `wheel_keys` while frames come, and uses it for the joystick, wheel turns and click only
  when none do (ptrace refused). `ext_key` and `ext_touch` are still opened but are dead while
  `dji_arhome` is stopped, so without frames there is no fire, no Back and no aim.
- A controller is taken for a Motion 3 once its stick mode (frame byte 16 bits 2..4) is 6 and its throttle has been seen at rest (1024 ± 24); an RC3
  rests at about 364, which would read as Back held. In RC3 mode the frames are read as an RC3.
- It has to: Doom stops `dji_arhome` for its whole run (it draws a plane that scrambles the 3D
  picture), and that ends DJI's `ext_touch` / `ext_key` events (cursor, trigger, Back).
- Why ptrace and not something simpler: every other way found either misses part of the frame
  (the DUSS diagnosis ring keeps 8 of 13 payload bytes), or needs a name that `dji_arhome` holds
  (the `0x1c06` mailbox), or changes DJI's processes more (preloading the agent), or is not
  validated (a hook in `dji_glasses`, polling the agent's memory). Section 9 lists all of them.
- The RC3 is delivered on DUSS at only **20 Hz** (the agent down-samples modes 3 and 4); only the
  device itself, which ptrace reads, has its full rate (section 6).

## 1. The paths

```
Motion 3 / RC3 --2.4 GHz--> nRF52810 --SPI slave--> /dev/slave_nrf52810_rx
                                                         |
                                       dji_gfsk_agent  (thread gfsk_data_io, ~200 frames/s)
                         .---------------------------------+----------------------------.
                         v                                 v                            v
   DUSS datagram to @/duss/mb/0x1c06           DUSS datagram to @/duss/mb/0x1c00      Doom: ptrace of the
   dji_arhome (Motion 3 only, mode 6)          dji_glasses (all modes; 20/s in 3, 4)  agent's read() of the device
     -> pointer, cursor on gfx1                  -> RC221::handleRadioPacket
     -> ext_touch (cursor, trigger),               -> wheel_keys (joystick, wheel turn, click)
        ext_key (Back)
```

1. **Radio frames**: the raw channels, unprocessed. Read by Doom (`src/rc_raw.c`).
2. **Input devices** (`/dev/input/event*`): what DJI's software makes of them. Two of the four
   devices (`ext_touch`, `ext_key`) are written by `dji_arhome`, which Doom stops while it runs.

## 2. The radio device `/dev/slave_nrf52810_rx` (measured)

- Char device `156:0`, driver `spi-slave-wl-mic-rx.ko`, SPI slave `f8048000.spi_slave`. Its sibling
  `/dev/master_nrf52810_rx` (`157:0`) is the SPI master side. `dji_gfsk_agent` has both open
  (`O_RDWR|O_NONBLOCK`).
- **Each frame goes to one reader only.** A second reader takes frames from `dji_gfsk_agent`: read
  flat out, ours got about 94 frames a second and DJI's pointer reports fell from about 190 to 100 a
  second. A reader pausing 15 ms between reads was tried first; the joystick stopped working in
  Doom then (section 11). The device cannot be mirrored.
- Exactly one thread, **`gfsk_data_io`**, reads the device (fd 5 of `dji_gfsk_agent`): **1031-byte**
  reads at about 197 a second. Measured here: the frame sits at offset **0** of the buffer. Upstream
  measured `0x20` in a 120 s capture of the same read (offset 0 in an earlier 5 s one), and `cat`
  returns **4096-byte slots** with the frame at `0x20` (upstream) or 0 (ours). The offset is not a
  property of the protocol: the agent **scans the buffer byte by byte for a start byte** (`0x96` or
  `0x69`) and then handles every record it finds (decompiled), so a reader has to do the same. Doom
  tries offset 0 and `0x20` only, which covered every read of ours.
- Frame rate from the agent's side: about 199.8 a second (upstream, 120 s capture); our trace
  numbers 197.5 a second.

### Frame structure

#### Reads and records

A read returns one SPI slot. In it the agent finds one or more **records**, each starting with a
start byte (`SOF`):

| SOF | Family | Used for |
|---|---|---|
| `0x96` | "RM" records (the 20-byte `0x96 0x14` frame is the stick record) | controller data and remote commands |
| `0x69` | "WL" records, another header layout (flag bits in bytes 1..2, a 5-bit field in byte 4, fields in bytes 5..6) | messages and text lines such as `sync time local:1718199951  ssfn:0`, `sync time not recv i/o sync:0`, `poll:239 io:0 io_ab:0 poll_ab:0 fm:1 m:0`, `upgrade:>spi:...` (upstream xxd). Not decoded |

All other bytes between records are padding (zero). About 1% of reads (38 of 23 609 upstream) carry
such a text record after the frame; about 1% have no start byte at all (249 of 23 976, 231 of them
entirely zero), and runs of such reads go with the longer gaps between frames. No read upstream
carried a second valid `0x96` frame, but we saw other `0x96` records inside `cat` slots (about 8% of
slots, lengths `0x1a`, `0x1b`, `0x17`), which were not decoded.

#### Envelope: bytes 0..6 of a `0x96` record

| Byte(s) | Meaning |
|---|---|
| 0 | `0x96` start byte |
| 1, 2 | total length, u16 little endian (`0x0014` = 20 for the stick record). The payload is `length - 7` bytes; the agent accepts payloads up to 1024 |
| 3, 4 | **checksum, u16 little endian**: the sum of bytes `5 .. length-1` (decompiled). Byte 3 is the low byte, byte 4 the high byte. A 15-byte payload sums to at most `0x0EF1`, so byte 4 is 0..14 (seen 0..6) |
| 5 | **type** (the agent uses the whole byte): `2` = stick/channel data, which the agent forwards; `1` = remote command (queued for another task); `0x14` = another message type (queued) |
| 6 | sub type: `0x00` in all stick records, other values used by commands |

The checksum check is the only validation the agent does besides the start byte and the length.
Worked examples (upstream fixtures, both verified here against the 16-bit rule):

```
other0 :  96 14 00 7e 02 02 00 01 91 90 26 00 00 00 00 00 1c ee 2a 00     sum(5..19) = 0x027e
idle   :  96 14 00 e9 00 02 00 00 00 04 20 5b 00 08 40 00 0c 00 0c 08     sum(5..19) = 0x00e9
```

Upstream first used `sum(f[4..19]) & 0xFF` (README, `gfsk_rc_decode.c`, `decoder.py`), then found
that `f[4]` is not covered ("checksum correction", their commit `37d6ca0`), and left the old rule in
some of their tools: it passes only when `f[4] == 0` (125 of 23 609 frames, 0.5%). Their research log
says checksum failures occur on 1..3 frames per 500 slots in raw captures and 0 in the traced reads;
decoders must skip, not assert. They never saw that `f[4]` is simply the high byte; `rc_raw.c` now
checks the 16 bits.

#### The 13-byte payload of a stick record (frame bytes 7..19)

The agent hands the payload to `gfsk_stick_fwd` and DUSS; frame byte `b` is DUSS datagram byte
`b + 17`, and Riebart's "payload" `frame[4..19]` makes his bit `n` our frame bit `n + 32`. Bit
numbers below are **frame bits** (`byte * 8 + bit`, LSB first).

| Byte | Bits | RC3 (upstream, stick record) | Motion 3 (ours) |
|---|---|---|---|
| 7 | 56..63 | `0x00`. **Bit 0 = 1 marks the non-stick "other0" record** (`0x01`) | seen `0x00`; the same flag in bit 0 |
| 8..13 | 64..107 | four 11-bit channels, LSB first: **roll 64..74, pitch 75..85, throttle 86..96, yaw 97..107** | the same: IMU roll, pitch, yaw, and throttle for the trigger lever and Back |
| 13..14 | 108..118 | fifth 11-bit channel, **wheel (gimbal dial)**: 108..118 | **not a channel**: 112 click, 113 counter-clockwise, 114 clockwise; 115..118 count up per frame (inferred), 108..111 wobble |
| 14 (bit 7), 15 | 119..127 | bit 119 and byte 15 are `0` | **joystick X**: 8 bits, 119..126 |
| 16 | 128..135 | `0x0c`: bits 2..4 = `011` = **stick mode 3** (inferred) | bits 2..4 = **6** (measured, every frame); other bits unknown |
| 17 | 136..143 | `0x00` | bit 5 (frame bit 141) = "pointer state", 1 in every frame; other bits vary |
| 18 | 144..151 | bits 2, 3 (`0x0c`): right 3-position switch (`0x00 04 08 0c`, return-to-rest) | **joystick Y** (rest 128) |
| 19 | 152..159 | bit 0 right shoulder, bits 2..3 left 3-position switch, bit 4 left shoulder (11 values `0x00`..`0x28` seen) | bit 5 record pulse, bit 7 mode blink; `0x08` or `0x04` at rest |

Channel layout, verified by upstream with a four-capture cross-talk matrix (each control moved
alone) and by alternating `0`/`2047` test patterns showing no bit bleed:

| Channel | Frame bits | Bytes | Rest (RC3) | Seen in single-control captures |
|---|---|---|---|---|
| roll | 64..74 | 8..9 | 1024 | 516..1544 |
| pitch | 75..85 | 9..10 | 1024 | 387..1665 |
| throttle | 86..96 | 10..12 | **364** (bottom) | 364..1496 |
| yaw | 97..107 | 12..13 | 1024 | 385..1674 |
| wheel | 108..118 | 13..14 | 1024 | toggles from bit 108 to 118 (`f13.4` .. `f14.6`) |

Value range: nominal 364..1684 with centre 1024; in 23 609 stick records none left 344..1704. The
yaw/wheel seam was settled by bit-toggle maps: `yaw.bin` toggled up to bit 107 (`f13.3`), `wheel.bin`
from bit 108 (`f13.4`); an earlier scan had them overlapping at one bit.

**What the agent reads from the payload** (decompiled; bit numbers are frame bits):
- bit 56 (`f7` bit 0): must be set for the drop rule below,
- bits 130..132 (`f16` bits 2..4): the stick mode,
- bit 153 (`f19` bit 1): part of the drop rule,
- the button/switch change detection (it sends a `0x0605` key-change message on a change): in
  mode 6 it looks at `f19` bit 0, bit 5 and bits 6..7 (the "record" value of its log line); in modes
  3 and 4 at bits 144 (`f18` bit 0), 152 (`f19` bit 0) and 157 (`f19` bit 5). That fits PR #10's C1 =
  `f18` bit 0 and the Shutter/Pause bits in `f19`, but which of these is which button on the
  RC3 is **inferred** from the bit tests, not verified.
- **Drop rule:** the agent drops a record when `f16` bits 2..4 are all set (mode 7), `f19` bit 1 is
  clear and `f7` bit 0 is set. That is exactly the other0 record.

#### The other0 record (a second record type with the same envelope; upstream, 120 s capture)

```
96 14 00 [chk] 02 02 00 01 91 90 [b10] 00 00 00 00 00 1c ee 2a 00
```

- About once a second (118 in 119.99 s, mean period 1.0115 s, min 1.0008, max 1.0610; every 201
  reads, min 200, max 212). It **takes the place of exactly one stick sample**: the gap from the
  stick record before it to the one after is 10 ms.
- Constant: `f4 = 02` (checksum high byte), `f5 = 02`, `f6 = 00`, `f7 = 01`, `f8 = 91`, `f9 = 90`,
  `f11..f15 = 00`, `f16 = 1c`, `f17 = ee`, `f18 = 2a`, `f19 = 00`. Only **`f10` varies** (57 distinct
  values in 1..63, 6 bits, irregular deltas, not a counter; an earlier "6-bit counter" guess was
  wrong). Meaning unknown.
- **Checksum-valid** under `sum(f[5..19])` (118 of 118), so a checksum cannot reject it. Decoded as a
  stick record it gives roll 145, pitch 594 (depends on `f10`), throttle 0, yaw 0, wheel 0. That
  caused upstream's Doom input jumps once a second (random weapon switches, brief backward/left
  movement) until they classified it.
- Separating bytes: `f7`, `f16` and `f17` each tell stick (`00`, `0c`, `00`) from other0 (`01`, `1c`,
  `ee`) on their own; **`f4` does not** (it is 2 for other0 and also for many stick records).
- Upstream's classifier: locate the frame, checksum, then other0 = `f4==2 && f7==1 && f16==0x1c &&
  f17==0xee`; any channel outside 344..1704 (valid 364..1684 ± 20) = unknown record, handled like
  other0; consumers hold the last stick values on any non-stick record. No unknown type occurred in
  two minutes of use (that does not prove there are none, e.g. at link loss or binding).
- On the Motion 3 the record has the same shape (`f7 = 01`, `f16 = 1c`), its bytes 8..15 and 17
  vary, and decoding it gives throttle 0 and random others. `rc_raw.c` drops frames with
  `f7 == 1 && f16 == 0x1c` and any with throttle 0 (71 such frames in 14 724 of our capture
  `rc-capture-motion-20261223-001030`).

#### The `f4` field

Only the checksum's high byte: values 0..5 here and upstream ({0:125, 1:3495, 2:10753, 3:7950,
4:1261, 5:25} in 23 609 stick records) just follow the payload's byte sum (the sum of 15 bytes with
centred sticks is about 0x200..0x300), flip between runs of about ten frames, and mean nothing
else. Do not use it to tell records apart.

#### Statistics of the upstream 120 s capture (sticks, wheel and switches moving all the time)

- 23 976 reads in 119.99 s (199.8/s), every read 1031 bytes; 23 727 with an accepted frame (0
  bad checksums), 249 with no start byte.
- 23 609 stick records (196.8/s) and 118 other0 (0.98/s).
- Spacing of accepted frames: median 5.005 ms, p99 5.607 ms, maximum 23.1 ms; 161 spacings above
  1.8x the median (not caused by other0, and not explained).
- 95.4% of consecutive stick records differ in their channel bytes (187.7 distinct samples/s).
- Channel means: roll 1084, pitch 1035, throttle 873, yaw 1048, wheel 1067.
- Rules compared on it: checksum alone keeps all 118 other0; the range check (all five channels in
  344..1704), the exact signature and byte 7 alone each keep all stick records and reject all other0.

### How Doom reads the device: ptrace of the agent's reads (measured)

Upstream's approach (`duss_ptrace_collector --read-nrf`). `src/rc_raw.c` finds the thread
`gfsk_data_io` of `dji_gfsk_agent` and the fd that points to the device, seizes that thread
(`PTRACE_SEIZE`, `PTRACE_O_TRACESYSGOOD`, no `EXITKILL`), follows it with `PTRACE_SYSCALL`, takes the
buffer address at the `read` entry and the first 64 bytes at the exit (`process_vm_readv`), resumes
the thread, and only then decodes. Only the reading thread is traced (tracing all threads, or
`strace -f`, slows the agent to about 20 Hz upstream). The tracee is not changed, and the kernel
detaches us if Doom dies.

Measured on the goggles: **1982 frames per 10 s (198 a second)**, longest gap between frames 11 to
31 ms, about **17 800 stops of the reader thread per 10 s (about 1780 a second: entry and exit of every
syscall the thread makes, not only its `read()`s)**, slowest handling 2.5 ms (once 21 ms). While traced, `gfsk_data_io` sits in state
`D` in `spislave_nrf52810_read`, which is its normal blocked read. Doom logs `radio: N frames in
10000 ms, longest gap ...` and the stop numbers every 10 s, so a slowdown shows in `tg logs`.

## 3. RC Motion 3 in the radio frame (measured: `rc-capture-motion-20261223-001030`)

| Control | Where | Values |
|---|---|---|
| IMU roll / pitch / yaw | channels at bits 64 / 75 / 97 (11 bits) | follow the controller's attitude; 0..2047; yaw wraps through 2047 -> 0, **2048 steps per full turn** (inferred from the wrap; the turn matches the game by feel, not measured with a protractor). Right turn = yaw increasing. At rest about roll 990, pitch 1025, yaw anything (the controller's own centre) |
| Trigger lever | throttle channel (bit 86) | rest exactly **1024**, pulled up to **1684** (the top of the stick range) |
| Trigger button | same channel | nudges it to about 1137 for the press |
| Back button | same channel | **364** (the bottom of the stick range) for as long as it is held |
| Joystick X | 8 bits from bit 119 (`f14.7` .. `f15.6`) | centre 128, left 0, right 255. DJI's thresholds (section 5): left below 0x68 (104), right above 0x98 (152) |
| Joystick Y | byte 18, 8 bits | centre 128 (0x80), up 255, down 0. DJI: down below 0x68, up above 0x98 |
| Record | byte 19 bit 5 (`0x20`) | only a ~0.2 s pulse at the press (**inferred**, one capture) |
| Mode | byte 19 bit 7 (`0x80`) | blinks (~0.1 s on/off) from the press on, not a held state (**inferred**) |
| Wheel click | bit 112 (`f14.0`) | 1 while pressed (pulses of ~140 ms measured) |
| Wheel counter-clockwise | bit 113 (`f14.1`) | 1 for 1..5 ms per detent, **a single frame at 200 frames/s** |
| Wheel clockwise | bit 114 (`f14.2`) | the same |
| Red button | not found | no bit differs from rest |

Other bits and fields:
- Bits 108..118 (Riebart's "wheel") are **not a channel on the Motion 3**: bits 112..114 are the
  three wheel buttons above (decoded from DJI's code, section 5, and checked against 18 909 frames
  and its 8 wheel events). Bits 115..118 count up by one per frame (**inferred**, a rolling
  counter), bits 108..111 wobble (**unknown**). Earlier notes called this field erratic: that was it.
- Frame bit 141 (`f17.5`, "pointer state" in DJI's code) is 1 in every frame of both captures.
- Bits 128..143 look like counters or noise; byte 19 is `0x08` at rest.
- Tilting the controller may change the yaw field (**inferred**: one tilted pose read about 14
  degrees off in an earlier capture), which would explain some aiming drift.
- Frame byte 16 bits 2..4 are the stick mode: **6** in all 18 396 frames of the glasses trace.

## 4. RC3 in the radio frame (upstream, not verified by us)

The byte map is in section 2 ("The 13-byte payload"). From Riebart's README and research log
(captures `dev/data/*.bin` of single controls, a 120 s capture with everything moving):

- Roll, pitch, throttle, yaw and the wheel (gimbal dial) are the five 11-bit channels; centre 1024,
  nominal 364..1684, none outside 344..1704; **throttle rests at the bottom (~364)**.
- Switches: right 3-position switch `f[18] & 0x0C` (values `00 04 08 0c`, momentary, return to
  rest; keep the raw mask, not an enum), right shoulder `f[19] & 0x01`, left 3-position switch
  `(f[19] & 0x0C) >> 2` (`00 04 08`), left shoulder `f[19] & 0x10`. Captures: `3pos_flip_l`
  (496 valid frames), `3pos_flip_r` (500), `l_shoulder` (495), `r_shoulder_10x` (502).
- Constant in stick records: `f[5]=02 f[6]=00 f[7]=00 f[15]=00 f[16]=0c f[17]=00` (the Motion 3 differs
  from this tail); `f[19]` takes 11 values `0x00..0x28`, not all mapped.
- **Not found:** the right trigger and "arm" controls; upstream thinks they live in another
  stream, message class or multiplexed slot, and suggests a DUSS trace with an aircraft connected.
  Payload bits 0..31 (`f[4..7]`) and the bits of `f[15..19]` outside the switch masks are not decoded.
- The bit offsets in upstream's text are of the 16-byte payload `frame[4..19]` (roll 32, pitch 43,
  throttle 54, yaw 65, wheel 76); add 32 for frame bits.

[tinkerglass-mod-doom PR #10](https://github.com/tinkerglass-org/tinkerglass-mod-doom/pull/10) hooks
`SpecialManager::specialPushChannelsValueToEw` in DJI's UI, which gets five channels plus a 32-bit
button word: **C1 = bit 16, Shutter/Record = bit 24, Pause/RTH = bit 28**. Compared with the radio
frame the word lines up with `f[16..19]` (bit 24 = `f[19] & 0x01` = right shoulder, bit 28 =
`f[19] & 0x10` = left shoulder), so Doom's RC3 mode reads the buttons from there
(**inferred**). Bit 16 (`f[18] & 0x01`) was never seen set upstream (`f[18]` only had `00 04 08 0c`):
**C1 is the least certain mapping**, although the agent's own button-change check in modes 3 and 4
tests `f18` bit 0 (section 2). Start/Stop produced no distinct wireless pulse (PR #10).
All of this needs checking on an RC3.

**What upstream learned about reading it** (their `duss_ptrace_collector`, `rc3_input`):
- A second reader of the device steals or splits frames and starves the agent; `strace` of the agent
  drops the stream from ~199 Hz to ~20 Hz (their ~20 Hz "mailbox ceiling" was this, and, for an
  RC3, the agent's own 20 Hz limit on the DUSS path, section 6); `ptrace` of only the reading
  thread with `PTRACE_SEIZE`, resuming the tracee before decoding, kept ~199 Hz at an average stop of
  **33 µs** (one 5 s run, 995 frames; no soak test).
- Tracing the whole process (`PTRACE_O_TRACECLONE`, every thread) is wasteful: only `gfsk_data_io`
  reads the device. A thread can have **one tracer only**: a second tracer (their collector next to
  an embedded reader, or `strace`) fails with `PTRACE_SEIZE`; Doom then logs "no radio frames" and
  retries every second.
- Needs root (`CAP_SYS_PTRACE`) and a permissive SELinux/`ptrace_scope`. An embedded library should
  not use `waitpid(-1)` (it eats the host's other children's statuses) or a process-wide signal
  handler to wake the worker.
- Consumers should hold the last stick values on any non-stick or rejected record, never treat it
  as a zero/centre sample; classify with the rules in section 2.
- Their DUSS-side decoder (`MODE_DUSS_SEND`: 37-byte datagram, `21 12 ad de`, class `0x1c`, sender
  `0x0e03`, 8-bit sequence at byte 12, channels at datagram bits 200/211/222/233/244, switches at
  bytes 34 and 36) matches section 6 (datagram byte `b + 17`, datagram bit = frame bit + 136),
  except that we find a 16-bit sequence at bytes 12..13 and the right 3-position switch at frame
  byte 18 = datagram byte 35, not 34 (**unresolved**).

## 5. DJI's side: from the packet to the input devices

### The input devices (measured: `input-capture-motion-20261223-003815`)

| Device | Event | Control |
|---|---|---|
| `wheel_keys` (event4) | `KEY 0x68 / 0x6d / 0x66 / 0x6b` | joystick up / down / left / right (real press and release; two at once on a diagonal) |
| | `KEY 0x150` / `0x14f` | wheel turn clockwise / counter-clockwise (one press and release per detent) |
| | `KEY 0x14d` | wheel **click** |
| `ext_key` (event2) | `KEY_BACK` (0x9e) | Back button |
| `ext_touch` (event1) | `ABS_MT_TRACKING_ID` 0 .. -1, `ABS_MT_PRESSURE` | trigger lever, and trigger button (the button also reports pressure 10) |
| | `ABS_MT_POSITION_X/Y` | the AR cursor, 200+ reports a second |
| (none) | | **Record, Mode and red button produce no input event** |

`ext_touch` axes: slot 0..10, X 0..1919, Y 0..1079, tracking id 0..65535, pressure 0..255.
`gpio_keys` (event0) and `omc_keys` (event3) are the goggles' own buttons.

**The cursor is a flat-screen projection of the pointing direction** (measured):
`x = 960 + f * tan(yaw)` with `f` about 3600 px (45 degrees right gave x = 4455, 45 degrees left
-2830), valid within roughly +-80 degrees; beyond that it wraps in 16 bits, so it cannot give full
turns (an `atan` reconstruction was tried and dropped for that reason). The positions can be far
outside the 1920x1080 screen. This is why aiming from the cursor got more sensitive away from the
centre.

**Who makes the devices** (measured): all four controller input devices (`ext_touch`, `ext_key`,
`omc_keys`, `wheel_keys`) are created through `/dev/uinput` by **`dji_glasses`**: the kernel log
names it (`(dji_glasses) input: ext_touch ...`), and `wheel_keys` is created by its thread
**`RCinfoCheckTime`** (three threads of that name). The key events are written by its thread
**`event_task`**. They are created again, with new `inputN` numbers but the same `event1..4` nodes,
every time `dji_glasses` restarts, which every tinkerglass session restart does (`tg dev push`,
`--undo`): four times in the first 4 minutes of one boot. A process that opened one before is left
with the old device. Doom is started from `dji_glasses` and inherits its device and uinput fds
(visible in `/proc`); that is how tinkerglass starts apps, not something Doom does.

### The DUSS datagram

The agent sends the payload (frame bytes 7..19) as a 37-byte datagram to an abstract socket, by
`sendto` for each frame: `21 12 ad de` | 4 bytes (machine, destination) | source `0x0e03` | sequence
u16 | attribute | id `0x0002` | set `0x0001` | length 13 | 13-byte payload at offset 24. **Frame byte
`b` is datagram byte `b + 17`**; DJI's own packet struct starts one byte before the channels (`packet
bit = frame bit - 56`). The sequence number is the agent's 16-bit frame counter.

### `dji_arhome` (measured from logs and `/proc`)

- It gets the pointer message through `@/duss/mb/0x1c06` from `dji_gfsk_agent` (Motion 3, mode 6
  only): the four channels A (roll), E (pitch), T (throttle), R (yaw) as 11-bit fields, and masks.
- Its log lines: `handleMCPointerChannels() 0x0102 size 13 ... A:.. E:.. T:.. R:.. A_M:.. E_M:..
  R_M:.. pointer_state:1 active:1 seq_id:..` (once a second), `updateRayPose() PointerInfo: ray pos:
  pointer yaw/pitch: <radians>`, `recenterRayPose`, `pointer_recenter: recenter when enable`,
  `vr_pointer: send recenter action to glasses`. DJI **recenters the pointer itself** when it is
  enabled, so the cursor is not an absolute direction.
- The service is controlled by the property `dji.arhome_service` (`/system/etc/init/dji_arhome.rc`:
  `=1` starts, `=0` stops it). Its display config (`/system/etc/gui/zv90x_ar_disp.json`) puts it on
  plane `DUSS_DISP_PLANE_GRAP1` (VOP0 gfx1), 1920x1080 ARGB, blending order 1.
- **At 3D timing (1280x720) its gfx1 plane scrambles the picture** and `core.display` does not hide
  that plane. Only a plane's owner may change its blending (the kernel refuses others), and every
  `dji_arhome` start makes `dji_glasses` blend its GUI plane again. Doom therefore stops the service
  for the whole run (`dji.arhome_service=0`) and starts it again on exit.
- **Stopping it** ends the `ext_touch` and `ext_key` events (cursor, trigger lever and button,
  Back). `wheel_keys` kept working (joystick measured; wheel turn and click are on the same device,
  **inferred**). Hence the radio frames for fire and Back.
- It also has an AR command "3d stop displaying and config" (`ar_home_ew_platform_cmd`); its message
  format was not reverse-engineered.

### `dji_glasses` (decompiled; `libapp_util.so`)

1. `dji_gfsk_agent` sends the datagram to `dji_glasses` (`@/duss/mb/0x1c00`) in every stick mode;
   its thread `MB_Socket_Receiver` receives it.
2. `RC221::handleRadioPacket` (RC221 is the Motion 3's class; the RC3 has its own, not decompiled)
   takes the packet, in packet terms (frame bits in brackets):
   - bit 85 (frame 141) is passed to `MCPointer::ControlCenter::updateMCPointerState`;
   - bits 56, 57, 58 (frame 112, 113, 114) are **wheel click, counter-clockwise, clockwise**: key
     codes `0x14d`, `0x14f`, `0x150`, each as a level: a press when it goes 0 to 1, a release when
     it goes back;
   - **only if `getLocalPointerState()` is true**: joystick X (packet bits 63..70, frame 119..126)
     below `0x68` is key `0x66` (left), above `0x98` is `0x6b` (right); joystick Y (packet byte 11,
     frame byte 18) below `0x68` is `0x6d` (down), above `0x98` is `0x68` (up). The in-between
     values are the dead zone.
3. A button object per key (`RCButtons`, `RCButton`) turns the levels into press and release and
   writes them with `uinput_utils_send_key_event` from the thread **`event_task`** (measured: all
   key events in the trace came from it).
4. `updateMCPointerState(bool)` stores the bit as the local pointer state and calls the registered
   callbacks only when it changes ("mc pointer state change from X to Y" in the log). It does
   nothing if the system property **`dji.debug.gs.mcpointer`** is set to anything but `enabled`
   (unset counts as enabled). So the **joystick keys exist only while that state is 1**; the wheel
   keys do not depend on it.

Checks against the trace `glasses-trace-20261223-111240` (a Motion 3, DJI's UI running): predicting
the key edges from the frames with the rules above gives exactly what `dji_glasses` wrote: 3
clicks, 3 counter-clockwise, 2 clockwise detents (of 3 turned: DJI missed one too), and each
joystick direction once; the same rules on the `rc-capture-motion-20261223-001030` frames (about
half the frames) find 1 click, 3 clockwise and 2 counter-clockwise detents and the four directions,
and nothing in the 25 other steps. The wheel pulses are **1..5 ms wide**, so a reader has to see
every frame: the ptrace reader does (it sees every `read()`), a reader that sleeps between reads
does not.

Consequence: Doom gets the joystick, the wheel turns and the click from the same radio frames it
already reads (no `wheel_keys`, no DJI pointer-state gate), so it does not depend on `dji_glasses`
staying in a good state.

Not covered: Record and Mode. Their frame bits (byte 19 bit 5 and bit 7, section 3) are not the
ones read here; on a press `dji_glasses` receives one extra datagram (set `0x06`, id `0x05`, 49
bytes, from `0x0e03`) each, and the red button none. No key event is made for any of the three.

## 6. `dji_gfsk_agent`: the stick path (decompiled; the binary has symbols)

**Path.** `gfsk_data_io_task` reads 1031 bytes from the SPI slave, checks the start byte, validates
the u16 checksum, takes type (byte 5) and length from the header, and for **type 2** calls
`gfsk_stick_fwd(payload = frame + 7, length)`. Type 1 goes to the remote-command queue, other types
to a message queue. Nothing else in the process sees the stick payload.

**`gfsk_stick_fwd`.**
1. Drops the frame ("stick_proc: drop") when payload bits 2..4 of byte 9 are all set (mode 7: the
   bogus once-a-second record of section 2), bit 25 of payload bytes 9..12 is set, or bit 0 of byte 0
   is clear. Otherwise it increments a 16-bit frame counter (the "seq_id" of the log line).
2. **Stick mode = bits 2..4 of payload byte 9 (frame byte 16), taken straight from the radio
   payload.** The controller sets it. There is no config, property or request in the agent that
   overrides it, so **mode 3 or 4 cannot be switched to 6** from our side (patching the agent's
   memory is not an option, and would hand an RC3 to `dji_arhome`'s pointer code, which does not
   know it).
3. By mode:

   | Mode | Controller | Sent per frame |
   |---|---|---|
   | 6 | Motion 3 (measured) | the frame to `0x1c06` and to `0x1c00`, **every frame (about 200/s)** |
   | 3 | unknown (RC3 or another) | the frame to `0x1c00` **only if at least 50 ms passed since the last one: 20/s** |
   | 4 | unknown (RC3 or another) | same as 3, own change-detection state |
   | other | | nothing |

   The rate limit is a plain time check on the boot-time clock in microseconds; the frames in
   between are not queued. The radio side delivers every frame at full rate in all modes. **An
   RC3's stick data is therefore down-sampled to 20 Hz on DUSS**, for `dji_glasses` as well, and
   `dji_arhome` never sees it. This is the "20 Hz on the mailbox" of the RC3 upstream.
4. In every mode, when the 13 payload bytes differ from the previous frame's, it compares the
   button/switch bits and sends a key-change message (id `0x0605`, 25-byte payload) to `0x1c00` on a
   change. These are events, not a stream; they are why a button press on an RC3 is not lost at
   20 Hz.
5. Once a second it logs, at error level into logcat, `stick_proc: gfsk_stick_fwd, freq: <n>Hz, curr
   seq_id: <n>, stick mode: <n>` (measured: `199Hz`, mode `6`), and `drop` lines. This is the
   cheapest way to see the controller's mode and rate: `logcat -d | grep stick_proc`.

**Hosts and routing.** The destinations (`0x1c06`, `0x1c00`) are hard-coded in the agent. Its
config (`/system/etc/gfsk_agent_cfg.json`) only has `host_id 0x0e03` and `local_router_host_id
0x1c01` (its event-forwarding socket, commands only). There is no subscription call and no
broadcast, so a third party cannot ask for a copy.

## 7. How Doom uses this

| Input | Source |
|---|---|
| Aim (Motion) | radio frame yaw (2048 steps per turn), 1:1 at sensitivity 5, low-passed (`MOTION_SMOOTH` 0.12), applied per game tic in `G_HeadAim` (not when the ticcmd is built: Doom builds several ahead) |
| Motion 3 or not | only a controller in stick mode 6 whose throttle was seen within 24 of 1024 is read as a Motion 3 (`radio_armed`); an RC3 rests at about 364, which would be Back held, and its throttle passes through 1024 (so the position alone is no identity). Forgotten at a 500 ms silence |
| Fire | throttle above 1050 (off below 1030): the lever and the trigger button |
| Back (tap use, double tap jump, hold pause) | throttle below 600 (off above 800) |
| Joystick | radio frame: X from bit 119 (8 bits), Y byte 18, DJI's thresholds 104 and 152 (section 5); used instead of `wheel_keys` while frames come, which are then ignored (no duplicate keys) |
| Wheel turn | frame bits 114 (clockwise: previous weapon) and 113 (counter-clockwise: next), pulses counted by `rc_raw.c` and taken at 60 Hz (at most 4 per tic) |
| Wheel click: recenter | frame bit 112, see below |
| RC3 | channels and button word from the radio frame, section 4; sticks centred at 1024 with on/off deflections 210/115, C1, Shutter and Pause bits 16, 24, 28 |
| No frame for 500 ms | every controller input is released (`stale_ms`) |
| Record, Mode, red | nothing: no input event and no stable bit |

**Recenter.** The wheel click and the pause-menu item run `view_recenter()`, VR style: the view
turns back to the forward direction (`dg_yaw_base`) and the controller yaw from **200 ms before the
click** becomes zero (pressing the wheel moves the controller by several degrees; seven clicks in
3 s measured a 10 degree creep). "Forward" is `dg_yaw_base`, the direction the game faced when the
aim last started from zero. It is re-derived at the start of a level (`G_DoLoadLevel`), after a
teleport (`p_telept.c`) and when the Controls option changes. A HUD message "Recentered" is shown
(`dg_message`). Logged as `recenter: ...`.

**`dji_arhome`.** `arhome_stop()` sets `dji.arhome_service=0` at the start of `main`, and an
`atexit` handler restarts it (first stopping `rc_raw`, which detaches from the agent). SIGINT and
SIGTERM take that path; **SIGKILL leaves `dji_arhome` stopped until the goggles restart.**

**Aim problems found on the way:** the AR cursor (flat-screen projection, wraps beyond about
±80 degrees) is no basis for aiming (section 5); head and controller aim used to be applied when
the ticcmd was built, which made the turn lag and overshoot.

Constants are in `contract.json` (`ctrl_raw`, `ctrl_key`); the build generates
`gen/tg_doom_contract.h` from it. The engine changes are `g_game.c` (`G_HeadAim`, a `dg_message`
hook, the base reset on level load), `p_telept.c` (base reset on teleport) and `dg_look.h`.

## 8. Dead ends

- Aiming from the `ext_touch` cursor (section 5).
- A second reader on the device (`cat`, or reads with a 15 ms pause): it takes frames from DJI.
  With it, Doom's joystick stopped working, while the click still arrived in a test with and
  without it; whether that is the cause was not settled.
- `ptrace` of the thread that *sends* the DUSS datagrams (`local_router_ta`): it worked for a 2 s
  `strace`, but ptrace of the agent's reads is simpler and gives the full frame.
- Making DJI's gfx1 plane transparent (refused by the kernel for a non-owner), or taking its plane
  over and restarting the service (works, but needs a GUI re-hide hack): stopping the service is
  simpler.
- Upstream's `rc3_input` ptrace library (it traces every thread, installs a signal handler and uses `waitpid(-1)`).

## 9. Other ways to get the frames (all evaluated, none used)

| Way | Verdict |
|---|---|
| **Bind `@/duss/mb/0x1c06`** (measured with a throwaway probe) | With `dji_arhome` running the bind fails (`EADDRINUSE`); with it stopped, as Doom does, it works and gives 198 datagrams a second, no sequence gap in 10 s, longest gap 15 ms. Full frame, no ptrace. Mode 6 (Motion 3) only: an RC3 never reaches `0x1c06`. The name must be held for the run and closed before `dji_arhome` restarts. Removed in favor of one source |
| **Own mailbox / DUSS client** | No. The agent's destinations are hard-coded (section 6); a free host only receives what some DJI service already sends to it (core.hub gets the MCU attitude only because it sends one message to the MCU, section 10) |
| **Diagnosis ring** (SysV shm key `0xDA000000`, 4208640 bytes, mode 0666) | `/system/etc/dji.json` has `mb_diagnosis` active with no filter: every DUSS client records each message into it, 196 records/s per destination, newest under 1 s old. But a record keeps **only the first 8 payload bytes** (frame bytes 7..14): channels roll to yaw and the wheel bits, **not** the joystick (X bits 120..126, Y byte 18). Records are variable length, the format is private, and it works only while SELinux is permissive. Rejected: it cannot carry the whole frame |
| **DUSS `capture`** (shell command via the `00/89` request) | A match rule in one process's bus that prints the message as hex text through DUSS's own log (level and logd rate limits at 198/s). Not a data path. `duss_shell` also cannot start here: its default role binds `0x1c01` and friends, taken (`bind` fails with 98). The framework's dump module (`duss_dump_*`) is a stub |
| **`duss_event_sniffer_set`** | Not a tap: it appends a route descriptor used for peer discovery (invite / capability / path plan) |
| **Agent debug properties** (`dbg.gfsk_msg_gls_rc`, `dbg.gfsk_msg_rc_gls`, `dbg.gfsk_dump_all_hb`, polled every second) | They trace DUSS *event* messages (commands) and heartbeats, not the stick payload |
| **Agent logs** | `/blackbox/flight0207/gls_gfsk/GFSK-*.log` is the modem's text log, the DLS channels carry chip logs: no frames. Logcat has the once-a-second `stick_proc` line (rate and mode) |
| **`LD_PRELOAD` of `dji_gfsk_agent`** | It is an init service (parent `/init`): preloading needs its rc changed (`/system`, forbidden) or stopping it and running it ourselves (radio link drops) and breaks safety invariant I2 (no code of ours in DJI's init-spawned processes except `dji_glasses`). Rejected |
| **`recvfrom` hook in `dji_glasses`** (not built) | `dji_glasses` already receives every frame in full (thread `MB_Socket_Receiver`, `recvfrom(fd, buf, 65536, MSG_DONTWAIT, NULL, NULL)` on the `0x1c00` socket; `libduml_frwk` calls it through its PLT, so a preloaded `recvfrom` wins; our loader is already preloaded there). Measured from the glasses trace: all 13 payload bytes, joystick, wheel and lever all present; the agent's sequence numbers give 197.5/s; under `strace` the thread got 85.6% (it was stalled and the socket queue of 229376 B / 600 datagrams overflowed), without `strace` it should lose none. Full rate for the Motion 3 only: the `0x1c00` copy of an RC3 is 20 Hz (section 6). Not validated in Doom |
| **Polling the agent's memory** (`pread` of `/proc/<pid>/mem`, no ptrace attach) | The agent keeps the **latest payload per stick mode** next to its 16-bit frame counter in its data segment (one copy per mode, updated every frame and **not** rate-limited). Verified live on the Motion 3: 196.8 counter changes a second over 4 s, no counter gap, longest wait 11 ms at a 0.5 ms poll. It would also give an RC3 its full rate (not tested). The offsets belong to one build (guard with size and hash, re-derive for another), a poll sees only the latest frame so a 1..5 ms wheel pulse is lost when the poller stalls, and a read can straddle an update. Needs root and permissive SELinux like ptrace |
| **Switching mode 3/4 to 6** | Not possible: the mode comes from the controller's payload (section 6) |

Context from outside: OpenDJI found the same shm segment as the reason a `duss_shell` from a plain
ADB shell fails (`EACCES` on `shmget` and on the `@/duss/mb/*` sockets, because DJI's SELinux/LSM
setup hides the service domains from the `su` context). Here both work because the goggles are
SELinux **permissive** (the host's server sets it, AGENTS.md trap): the ptrace reader, the
mailbox and the ring all depend on that.

## 10. What core.hub already does with DUSS

(`device/core/hub/duss.h`, `mcu_duss.c`, `imu.c`; the only DUSS user in tinkerglass core.)
- It loads `libduml_frwk.so` with `dlopen`, runs `duss_sketch_initialize`, builds a route table for
  a service/role pair from `/system/etc/dji.json` and creates a framework client **as a host that
  the table defines and nobody holds**: `test/diag` = `test:7` (`0x1e07`) and
  `media_service/media_player` = `test:3` (`0x1e03`).
- With `test:7` it **sends** (`duss_event_send_sync_v2`): `0x15/0x31` to `imu:2` (`0x1902`, the MCU,
  routed through `dji_sys`) to switch the head-attitude stream on and off. With `test:3` it
  **receives**: `0x15/0x32` at 100 Hz arrives because the MCU's stream is addressed to `test:3` and
  `dji_media_server` relays it there; the hub registers a dynamic command
  (`duss_event_register_dynamic_command_with_user_data`, set `0x15`, id `0x32`) to get it.
- It runs in a helper process (the hub binary again), never in the hub, never in `dji_glasses`.
- A client at `test:7` can also **send to the agent** (`0x0e03`; the agent's route table lists
  `0x1e07`). The agent's requests are about the radio, not the sticks: pairing, frequency mode,
  `query_peer_rc_info` (every 1 s), power and signal-quality pushes, test commands. None starts a
  stick stream to another host.
- Taking `0x1c06` through the framework (the `ar_home` route table, a real client with a dynamic
  command for the stick message) would work like the raw socket bind and needs the same stopped
  `dji_arhome`.

## 11. Joystick that stopped working (resolved)

Once, after Doom had run for a while, the Motion 3's joystick (not the trigger, Back or aim)
stopped working in Doom; restarting Doom did not help, a reboot did. At that time the joystick and
wheel came from `wheel_keys`, which `dji_glasses` creates and which depends on its pointer state
(section 5: the joystick keys exist only while that state is 1). Doom now reads them from the radio
frames and the fault is gone. Fire, Back and aim, which were already read from the frames, kept
working during it, so the fault was on the `wheel_keys` side. The exact cause was not found; the
`wheel_keys` fallback has the same exposure.

If a joystick stops again while frames come, `getevent` on `wheel_keys` against the radio frames
tells whether the controller, DJI's conversion or Doom is at fault.

## 12. Open questions

- Record, Mode and red button: no input event and no stable bit found. Their frames may be a record
  type that Doom does not parse (extra `0x96` frames inside slots), or they may go elsewhere (the
  camera or recording services?). On Record/Mode the agent sends an extra `0x0605` message to
  `0x1c00` (log "C1: %d, C2: %d, record: %d"), which Doom does not see.
- What bits 108..111 and 128..143 mean on the Motion 3.
- Whether the Motion 3 trigger button and lever differ in the radio frame beyond the throttle value
  (1137 against up to 1684).
- The whole RC3 mapping, above all C1 (section 4), and whether the RC3 is stick mode 3 or 4.
- Whether the ptrace reader's stops of the agent's reader thread (about 1780 a second) have a side effect on DJI's
  pointer or on `dji_glasses` over a long session.
- The 45-byte `dji_arhome` → `dji_glasses` messages (`src 0x1c06`, id/set `2/0x53`, 21-byte payload,
  about 200/s); not decoded.

## 13. Quick checks

- `logcat -d | grep stick_proc`: the agent's once-a-second line with the controller's stick mode and
  rate.
- `tg logs --mod=doom`: Doom's `radio:` lines (frames, longest gap, reader stops every 10 s).
- Do not leave a reader on the radio device: every frame it reads is one DJI's software does not
  get.
