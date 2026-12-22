# A4000 findings, round 2 (2026-11-15)

Follows `HANDOFF.md` steps 1-4. Everything here is read from `a4000_app_0x40000.bin` (flash 0x40000 up). **[V]** = read directly in the
code; **[?]** = inference. Tools: `dis_sh2.py <image> <hexaddr> <hexlen>` (SH-2, literal pools resolved; capstone prints immediates in
decimal) and `xref.py <image> <hexvalue> [hi]` / `xref.py <image> --regs <lo> <hi>` (who loads a literal).

## 1. Serial ports (handoff step 2)

* The only BRR writes in the image are at 0x942D2 (`mov #0x1B,r5` -> BRR0 0xFFFF81A1) and 0x942DA (-> BRR1 0xFFFF81B1) **[V]**. SMR0 and
  SMR1 are both written 0 (8N1, clock = phi/1). N = 27 gives 31,250 baud at phi = 28 MHz (28e6 / (32 x 28)) **[V arithmetic; clock assumed 28 MHz]**.
  So **both SCI channels are MIDI-rate**. There is no second baud rate for a debug UART in the literal scan.
* SCI0 is set up for receive only (SCR = 0x50: RIE + RE, at 0x9430A); SCI1 for transmit and receive (SCR |= 0xF0, at 0x94318) **[V]**. This
  matches the service manual's RxD0, RxD1, TxD1 pins. SCI0 is configured only when the word at 0x01728E16 is non-zero (section 3).
* Init routine: 0x94214 (registers an RTOS handler 0x94170 through 0x193150; port pin setup through 0x192710 with pins 4-7).

## 2. The "console" (handoff step 2 - corrects the handoff)

* `Address` at 0x1A6748 / 0x1A6D31 are **UI labels** (`Address / Length / Time`, `Address / Level / Pan`), not a prompt; nothing
  references them by literal **[V]**.
* `More? (Y/N) :` (0x1CECA8) is used by code at 0x16F3CC and belongs to a **trace-buffer dump command** (`Trace buffer is not used.`,
  `Buffer area top address`, `Ring buffer status`, `No trace entry.`). The strings after it (`SIO rcv Main DBT MIDI LED ... TGM EG ... SCSI ...`)
  are the **task-name table** of the OS **[V]**.
* All `init ...` boot messages (0x197A9C `init SPM`, 0x197AA8 `init ADR`, `init SWP`, `CHECK SIMM!!`, `SIMM ERROR!!!!!!`, `init FDC`, ...) go
  through one printf-style function, **0x170714** **[V]**: it takes the format on the stack, formats with 0x193510, and sends each character
  to **0x1705F0**, with `\n` expanded to `\n\r` **[V]**.
* 0x1705F0 does not touch a UART. It fills a 1-byte request at 0x015BD390 and calls the RTOS service 0x41214 with id 4, then 0x4114C to wait **[V]**
  (the `SIO xmit` task). **Which UART that task drives is not traced yet.** At 31,250 baud, a text console on the MIDI port is possible but
  unconfirmed **[?]**.
* Output is enabled by the word at **0x01728E14** and the test in 0x170870 (section 3).
* **Emulator hook:** a native hook at 0x1705F0 (the single character sink; `r4` = character, gate word 0x01728E14 must be non-zero) would log the
  whole boot text without any serial model. Set 0x01728E14 = 1 from the harness, or satisfy the probes below.
* `MST:V%.1s.%.3s SLV:V%.1s.%.3s  BOOT:%.11s` (0x197ADC, printed from 0x43FDC) shows that the boot block has an 11-character version string
  that the application prints. The boot block (or an HLE stand-in) must provide it **[V that it is printed; location not found yet]**.

## 3. Board probes in `main` (0x40400)  - new, and the most useful result

`main` copies the vector table (0x100 longwords, 1 KB) from 0x40000 to RAM 0x015EDF7C, then probes hardware and stores flags (words) in RAM:

| Flag word | Set from | What the probe does |
|---|---|---|
| 0x01728E16 (SCI0 on) | 0x4054C == 0 | writes 0x55AA, 0xAA55 to **0x00400000/02**, reads them back, memcmp equal -> 1 **[V]** (the 32 KB SRAM? **[?]**) |
| 0x01728E14 (console on) | 0x405DA != 0 | byte at **0x00900019**: write 0x0A, delay, read back 0x0A; write 5, read back 5; write 0 -> 1 **[V]** |
| 0x01728E1A | 0x4063A != 0 | 16-bit at **0x00800000**: writing n (0-7) must read back (low byte) **1 << n** **[V]** |
| 0x01728E18 | bit 0 of byte at 0xFFFF83B3 | flag = 1 when the bit is 0 **[V]** |

After the console and 0x01728E1A probes, 0x170870 is called: **it returns the byte at 0x00F80003**, but 0xFF while the console flag is 0 **[V]**.
Then **console flag = 0 unless bit 3 of that byte is set**, and **SCI0 flag = 0 unless bit 2 is set** **[V]**. So 0x00F80003 is a
jumper / DIP / mode register: bit 3 = console, bit 2 = SCI0 **[V that it gates; what it physically is: ?]**.

Emulator requirements from this: RAM that reads back at 0x400000; a read/write byte at 0x900019 (SCSI window); a one-hot decoder at 0x800000
(write n, read 1 << n); a readable byte at 0xF80003. Setting that byte to 0x0C (bits 3 and 2) turns on the console and SCI0.

## 4. BCR2 sites (handoff step 3, partly)

* The 18 BCR2 (0xFFFF8622) sites are **not** the bus setup. At 0x40730 the same pattern is a **flash status poll**: it sets BCR2 bit 0, writes
  `0x00700070` (Intel/Sharp "Read Status Register" on both 28F800B5, 32-bit bus) to flash address 0x00040000, clears BCR2 bit 0, reads it back
  until `(x & 0x00800080) == 0x00800080` (ready on both chips), then writes `0x00FF00FF` ("Read Array") and calls the callback at
  0x01551EF0 (the vector-table word at 0x40030, copied by `main`) **[V]**. The other sites (0x43C5A/6A, 0x18E74E..0x18E7B0) are the same
  family and will be the erase / program commands **[?, not read]**.
* So the flash model needs at least the commands 0x70 (status) and 0xFF (read array), plus program and erase. BCR2 bit 0 is toggled around the
  command write, so it may matter for the real bus timing but not for a flat flash model **[?]**.
* The initial BSC setup (areas 0-3 widths, wait states, DRAM) is **not** in the application: this still needs the boot block or an HLE guess
  (step 6 of the handoff). The firmware writes BCR2 only as above.

## 5. Interrupt priority (side finding)

0xFFFF834E and 0xFFFF8350 (written at 0x43CEA-0x43D16) are IPRD / IPRE of the SH7040 family INTC (0xFFFF8348 = IPRA ...), not part of the BSC
**[V from the register map in the plan]**.

## 6. Still open (in order)

1. Which UART the `SIO xmit` task (RTOS id 4, service 0x41214) drives: trace the handler for device 4.
2. Initial BSC values (boot block): decide dump vs HLE.
3. What 0x00F80003 and 0x00800000 are (jumper register; one-hot decoder). 0x00880000 from the plan's list is a separate device.
4. Erase / program flash commands in the 0x18E7xx and 0x43C5x functions.
5. ENI / SMI / SPF / EEPROM / IDE: not started.

## 7. Round 3: first boot in the emulator (2026-11-15)

What `aseries_boot` shows (interpreter, 28 MHz, console jumper byte = 0 so the firmware does not print through its own SIO driver):

* **Reset and kernel:** the CPU starts at 0x451B4, `main` copies the vector table to RAM and the HI-SH7-style kernel comes up. Kernel services
  are called through a vector in the RAM table (`VBR + 0xFC`) with a function code in r0: 0x41214 (code -283) sends a message, 0x4114C (-284)
  receives one (r4 = buffer, r5 = mailbox id). The tick is **CMT0**: CMCOR0 = 0x88B7 = 35000 at phi/8, i.e. 10 ms **[V]**.
* **Console on early (DIP bit 3 set):** the first character's request waits for the SIO task, and the SCI is not initialised yet (BRR still 0xFF),
  so the init task blocks. A real unit with the jumper off never takes this path. The boot log therefore cannot be had this way; the
  alternative is a hook inside the printf function (0x170714) **[V that it blocks; hook not done]**.
* **EEPROM on port E:** PE11 = SCL, PE12 = SDA (data register 0xFFFF83B0, direction 0xFFFF83B4); routines 0x19222C (SCL high), 0x192274 (SCL low),
  0x1922BC (SDA high), 0x192304 (SDA low), 0x19234C (SDA as input, read) **[V]**. After a write the firmware polls with start + control byte until
  the chip acknowledges, so an EEPROM that never answers hangs the boot at 0x192442 **[V]**. `src/eeprom24.hpp` models a 24LC32 (blank = 0xFF).
* **PE2** is polled low before every LCD command (0x127190); reads as 0 = ready **[V that it is polled, ? what it is]**.
* **LCD:** SED1335 at 0xE80001 (data) / 0xE80003 (command, status), byte accesses; A0 = address bit 1 **[V]**. The firmware sets 320 x 80, graphics,
  two layers (SAD1 0x0000, SAD2 0x0C80, 3200 bytes each), display on, and clears it; the frame stays blank until something draws **[V]**.
* **Panel scan:** 0x128450 reads a byte at 0xA00000 after selecting a line on port A (0xFFFF8380) and port E. Latch-like writes go to 0x600000,
  0xA80003, 0xB80000, 0xF00000 and 0xA00001 / 0xA00003. These are the ENI gate array and its LED / matrix lines **[?]**.
* **Steady state at 3 s:** every task is waiting; the task at 0x130818 waits on mailbox 3 and compares the 16-bit value with 0x2E0 and 0x110 (maybe
  A/D readings **[?]**). The SWP30B (0xD80000) and the SIMM are not touched yet.

Next: find who sends to mailbox 3 and what the init task waits for; then the ENI panel (0xA00000 and friends) and the SWP30B.

## 8. Round 4: the slave processor and the sound-engine window (2026-11-15)

**The 0x400000 window is a dual-port memory shared with a second processor [V protocol, ? identity].** The master (SH7043A) writes a
command packet at 0x400000, then rings a doorbell by writing a signed word to **0x400FFE** (routine 0x12F58C). The slave answers by writing a
status word to **0x400FFC** and pulling **IRQ0** (vector 64, handler 0x1307B4). IPRA = 0xD000 (level 13) and ICR bit 7 are set at 0x43EE8-0x43F0A.

ISR (0x1306AC) reads the status word (0x12F578) and dispatches:

| Status | Effect |
|---|---|
| 0 | ignored |
| -8..-4 (table at 0x1306E4) | sets bits in kernel event flag 16: -8 = 0x10, -7 = 0x01, -6 = 0x08 (0x1306FE: flag 20 mask 8), -5 = 0x04, -4 = 0x02 |
| 0x080E | event flag 16 mask 4 (reply to command 0x080D "read versions") |
| 0x2001 | event flag 16 mask 0x20 |
| anything else | queued (16-entry ring at 0x015A5ED8) and sent to mailbox 3; task 0x130818 classifies it (ranges 0x110..0x2F9) |

Master-side acks are **negative** doorbell values (e.g. 0xFFFA = -6 from 0x12F718) and must not be answered, otherwise the two sides ping-pong.

Version read (0x1305E8): packet 0x080D, wait for flag 16 mask 4, then read 4 bytes at **DPM 0x710** and **0x714**; they are printed by 0x43FBA as
`SLV:V%.1s.%.3s` (the major digit is byte 1 of 0x710, the three minor characters come from 0x714). The emulator answers with placeholder
" 1  " / "000 " (so `SLV:V1.000`); the real slave version is not known.

The HLE stand-in is in `Impl::run_cycles`: doorbell write -> after 4000 cycles write the reply to 0x400FFC and raise IRQ0; the line drops when the master
reads 0x400FFC. Only 0x080D is answered specifically (reply 0x080E); every other positive command is echoed (replace once the packets are decoded).

Result: the boot log now continues `MST:V1.50A SLV:V1.000  BOOT:<garbage>`, `init SMI by SIM`, `init SWP`, `CHECK SIMM!!`.
`BOOT:` prints 11 characters from the boot block version string [boot block not dumped; garbage until it is].

**0xD80000 = sound-engine registers (SWP30B?) [?].** 0x16A32C polls the word at **0xD8021E**: bit 15 or bit 14 set = data present, read as pairs at
0xD8029C / 0xD8029E; both clear returns A205 ("empty") and the caller 0x16B6A4 retries up to its timeout (3 M reads before this was modelled). The
emulator reports 0x8000 and plain words elsewhere. New touched windows: 0x980000 (writes from 0x1247B4), 0x600000, 0xA00000, 0xA80000, 0xB80000, 0xF00000.

### Round 4b: boot completes to the splash screen

Slave command replies that get the master past each wait (kernel event flag 16, task wait at 0x13065E):

| Command (doorbell) | Reply | Why |
|---|---|---|
| 0x080D read versions | 0x080E | flag 16 mask 4; 4 bytes each at DPM 0x710 / 0x714 |
| 0x100B (packet: addr 0x00980000, 0x04D2162E) | 0xFFF8 (-8) | flag 16 mask 0x10 |
| 0x8042 | 0xFFFB (-5) | flag 16 mask 4 |
| 0x4000 | 0xFFF8 (-8) | accepted, boot continues |

Doorbell values -16..-1 are master acks and are never answered; 0x8042 and similar values look negative as int16 but are commands.

Boot text now runs: `init VDM by ooshima`, `init TIM`, `init MDD`, `init WMM`, `init AID`, `init PNL v0.02`, `init EFM`, `init TGM`, then the SED1335 shows the
"YAMAHA PROFESSIONAL SAMPLER A5000" splash (the image is shared by A4000 and A5000, as "A4000/5000" in the file name says). A panel scan task then runs every 50 ms,
walking a one-hot pattern (0xFFFE, 0xFFFD ...) through 0xB80000 / 0xF00000 and reading 0xA00000: that is the next device to model.

## 9. Round 5: A4000 only - model detection, FDC, boot to the main screen (2026-11-16)

**Model detection [V].** One firmware image serves A4000 and A5000. The flag word 0x01728E16 (set by the 0x400000 read-back probe at 0x4054C) selects
the model name tables (0x17E906, 0x185890: set = A5000 / "Sampler A5000", clear = A4000) and the splash logo. On an A4000 nothing answers at 0x400000.
So the **dual-port memory + slave processor of section 8 is A5000-only**: it is now behind `Options::a5000` (`--a5000`, off by default) and an A4000 run
never touches it. Without it the boot line reads `MST:V1.50A SLV:V-.---`, the splash is the A4000 logo.

**IRQ1 is a wired-OR of peripheral interrupts [V].** Handler 0x44F4A (vector 65, IPRA level 4) calls 0x44EC6, which reads **port F (0xFFFF83B3)**, inverts it, and
dispatches: bit 4 -> FDC (0x18C45A), bit 3 -> 0x188CE0, bit 6 -> 0x170E6C, bit 7 -> 0x182598, bits 2..7 -> 0x44EBC.

**FDC at 0xE00000 [V], uPD765-style:** 0xE00001 read = main status (bit 7 RQM, 6 DIO, 4 busy; the code waits for (st & 0xF0) == 0x90 before each parameter byte and
0x80 before a command), 0xE00001 write = control (0xFF, 0xE1, 0xD1 are written there), 0xE00003 = data, 0xE00005 bit 6 = interrupt pending. Commands seen: 0x07
recalibrate, 0x08 sense interrupt, 0x0F seek, 0x04 sense drive, 0x0E dump registers (10 bytes), 0x46 read data (8 parameters, 7 results) and a vendor
command **0x2B with 3 parameters** (0xDE or 0xD7, 0x10 or 0x08, 0x00) sent from 0x18C608. With no disk the controller answers read data / read ID with ST0 = 0x48 (not
ready) and raises the interrupt at the start of the result phase; recalibrate / seek raise it with ST0 = 0x20.

Result: no further stalls. `init DDM ... start CDM task`, `mLAN post initialize.` and the main screen **PLAY-SmpSel** with the factory samples (pulse 3,
saw up, sine wave, square, triangle) appear at about 40 s of machine time (`Device_Connect=0`: no SCSI device found). Still open: the SCSI controller at 0x900000
beyond the probe byte, the real boot block string (`BOOT:`), panel scan (0xA00000 / 0xB80000 / 0xF00000, so no keys yet), 0x980000, 0x880000, 0x600000/0xA80000, IDE, SWP30B audio, and the
LCD renderer's CG-ROM / overlay approximations (a menu box in the screenshot is drawn over the list).

## 10. Round 6: front panel, faster boot, browser build (2026-11-16)

**Keys [V].** 0x1283E8 reads one key row from **0xA00000** (byte, active low). It first drives PA0 high and PE4 / PE5 high, then pulls one
low: row 0 = PE4, row 1 = PE5, row 2 = PA0. 0x1286C8 builds the key word `~row0 | ~row1 << 8 | ~row2 << 14` (so row 1 has 6 keys and
its bits 6 / 7 overlap row 2 bits 0 / 1). Key codes = bit numbers in that word, named by the test-mode table at **0x1A9428**:

| code | key | code | key | code | key |
|---|---|---|---|---|---|
| 0 | PROGRAM (F1) | 7 | ASSIGNABLE | 14-18 | KNOB1-5 push |
| 1 | SAMPLE (F2) | 8 | AUDITION | | |
| 2 | EASY EDIT (F3) | 9 | PLAY | | |
| 3 | EFFECT (F4) | 10 | EDIT | | |
| 4 | SETUP (F5) | 11 | REC | | |
| 5 | CONTROL (F6) | 12 | DISK | | |
| 6 | COMMAND | 13 | UTILITY | | |

Every code was pressed in the emulator from a fresh boot and gave the expected screen (PROGRAM -> PLAY-PgmSel, EFFECT -> PLAY-EfSetup,
COMMAND -> Command Select, EDIT -> EDIT-Waveform, UTILITY -> UTIL-TotalEQ, KNOB5 push -> the DUPLICATE item of the F5 menu ...).
Codes 19-21 (row 2 bits 5-7) also do something (UTIL-KeysSet for 20 / 21) and are not named in the table.

**Encoders [V].** 0x128540 reads **0xA00001** (encoders 1-4, two bits each: bit 2n = moved, bit 2n+1 = direction) and **0xA00003** (encoder 5,
bits 0 / 1), then writes 0 to 0xA00001 to clear the latches. The panel task polls every ~5.7 ms. Direction bit 1 = clockwise (next item) fits
what the screens do [?]. The emulator feeds one step per encoder per 6 ms.

**LEDs [V latch, ? wiring].** **0xB80000** (word, active low) is written by 0x127B6E. Bit n lights the LED of key n: PLAY-SmpSel shows PLAY + SAMPLE,
EDIT shows EDIT + PROGRAM, UTILITY shows UTILITY + PROGRAM. At power-on the firmware runs an LED chaser through bits 9-13, 6-8, 5-0 (50 ms each).
0xF00000 (0x0421, 0x0621, 0x2421, 0x9423 ...), 0x600000 (6) and 0xA80003 (7) are other control latches, not decoded.

**FDC, faster boot [V].** Sense drive status (0x04) must report **READY low** with no disk. With READY set the firmware believed a disk was in,
retried reads with 1.2 s / 4.9 s timeouts and the boot took ~32 s. Now: `init FDC` at 2.0 s, `Device_Connect=0` at 7.25 s, all tasks created at 9 s,
keys respond from 10 s. The remaining 5 s is the driver's own motor spin-up waits (CTL 0xE1, then 120 ticks; 0x18C3F8). E00005 bit 0 = 1 makes
0x18C40C skip the drive and the boot spins; 0 lets it continue (meaning not known). An unwritten EEPROM gives `[SPM] Bad EEPROM data! Try factory set!` once.

**SCSI [?].** Device scan at 28.5 s (old timing) touches 0xC80008 / 0A / 0C / 0E (word writes 0x0808, 0x0000, 0xA0A0) and reads 0xD0000C / 0xC8000E
through the helpers 0x1880A6 (write) / 0x1880C6 (read), one try per ~1 ms, 40 tries. Reads return 0 for now; the controller is not identified.

**Browser build.** `web/build_wasm.sh` compiles the core with plain clang for wasm32-wasi (the JIT compiles out; libc++abi has no exceptions,
two stub symbols in `web/aseries_wasm.cpp`). The interpreter runs at ~3.9x real time under Node. `web/make_page.py` inlines the wasm and the
glue into the panel page so it works from a `file://` URL (worker from a Blob).

## 11. Round 7: SCSI, IDE, floppy data, the debug monitor (2026-11-16)

**SCSI = Fujitsu MB89352 SPC at 0x800000 [V].** The driver (0x180B16.., channel table at RAM 0x015D85E0, 12 bytes per channel) keeps the
chip base **0x00800000**; register n is the byte at **0x800001 + 2n** (INTS = 0x800009, SERR = 0x80000F, PCTL = 0x800011). The boot probe at
0x4063A that looked like a "one-hot decoder" is the SPC's BDID register (write the id, read back 1 << id). Its interrupt is IRQ1 via port F bit 7
(handler 0x182598). Command waits use event flag 2 with a **30 s time-out** (0x182330, timer 0x19325C, 3000 ticks). With nothing answering,
every DISK-mode entry hung for 30 s per command. The model (`src/mb89352.hpp`) has no targets: SELECT ends in a selection time-out
(INTS bit 2) after 250 us. DISK mode now opens (DISK-PgmLoad, empty device list).

**IDE / ATAPI at 0xC80000 [V pattern, ? purpose: CD-ROM].** Command block at 0xC80000 + 2n (n: 1 error, 4/5 byte count, 6 drive/head, 7 status/
command), alternate status at 0xD0000C. The driver writes drive/head 0xA0 and command 0xA0 (ATAPI PACKET) and polls status. An empty bus now reads 0xFF.

**Floppy data [V].** Sector data moves by the DMAC: channel 0, CHCR 0x4041 (external request, destination increment, byte, no interrupt),
source 0xE00003. S-MU2000's DMAC keeps registers only, so the board moves the bytes when READ / WRITE DATA executes (`fdc_dma` in a4000.cpp:
SAR / DAR / TCR updated, TE set, DEI raised when IE is set). **ST3 bit 3 is the drive's disk-change latch** (0x18C760 needs it set on the first sense
after an insert, then clear after its seek to cylinder 1 and back): set by insert / eject and while empty, cleared by a step with a disk in.
READ DATA with N = 3 is used when the word at 0x015D8C68 is 0x400 (1024-byte sectors). Every command and parameter byte is followed by a 1-tick
sleep (dly_tsk(1) at 0x412C0), so the driver is slow by design.

**Two controller details that made the mount crawl [V]:**
* **0xE00005 bit 0 = motor running.** `motor_on()` (0x18C3EC) stops the motor-off timer (timer 3, restarted with 488 ticks after each operation)
  and, only when bit 0 is clear, writes CTL 0xE1, sleeps 120 ticks (spin-up) and recalibrates. Bit 4 of CTL low = motor on (0xE1 on, 0xFF / 0xD1 off).
* **Command 0x0E has no result phase** on this controller (it is sent after every operation and never read back). Answering it like the 82077's
  DUMPREG left 10 bytes in the FIFO; with the motor reported off every time, the spin-up path's FIFO flush hid that, at the cost of 1.2 s per operation.

With both, a FAT12 1.44 MB image mounts during boot (boot sector + FAT at 4.6 s, root directory at 7.2 s) and DISK-PgmLoad lists the
volume (label, `FD`). Mount bookkeeping: AutoMntr (task 7, entry 0xA9B00 -> 0xAD210) checks the drives every 150 ticks under the Mount (6) and
GFM MSD (8) semaphores; the DISK screens (task PMT) wait on Mount.

**(Solved in section 14.)** **Open: inserting a floppy while running.** The emulator raises the 765's ready-change interrupt (ST0 = 0xC0) on insert / eject; the IRQ1 handler
reads it with SENSE INTERRUPT into its ring (0x015D8C80), but only the driver's own command wait reads that ring, and after boot nothing polls
the drive (no FDC traffic, also not on entering DISK mode). How the real unit notices a new disk is not found yet; a floppy that is in the drive
at power-on mounts. The panel page asks for Reset after an insert.

**Kernel services, more names [V].** -280 = wait semaphore (r4 = id), -279 = signal semaphore, -271 = sleep (r4 = ticks), -275 / -276 = clear /
wait event flag (r4 = flag, r5 / r6 pattern, r7 mode), -257 = create task (r4 = id, r5 = entry, r6 = priority), -258 = start task. Semaphore
table: kernel blocks at **0x01519C38** (4 bytes each: first / last waiting task when taken), owner table 0x016B8AFC, names at 0x1CEDF8 (8 chars each).

**DBUG+ debug monitor [V].** With the console on (DIP bit 3) the DBT task prints a menu: `t`/`T` task status, `s` semaphores, `f` event flags,
`q` queues, `b` trace buffer, `e`/`d` DBT_printf on/off, `E` dump EEPROM, `L`/`l` LEDs, `w` switches, `h` LCD hard copy. It reads through
getchar 0x170658 (from SCI0, which an A4000 does not enable). The emulator feeds it: `aseries_boot --dip 0C --monitor-at MS "T|s|"` (`|` = Enter).
The putc hook (0x1705F0) returns at once, so a console-on boot no longer waits for the SIO task.

Debug aids added: `A4K_PROF=from_ms,to_ms` (PC histogram by 256-byte page), `A4K_TRACEPC=addr,...` (registers when those PCs run), `A4K_WATCH=addr,len` (log CPU writes to a DRAM range with PC / PR),
`--dump-dram FILE`, `--serial TEXT` (bytes into the receiving SCI), `--floppy IMG`.

## 12. Round 8: SCSI disks and CD-ROMs (2026-11-16)

**MB89352 protocol as the driver uses it [V from traces].** Own id 6 (BDID; "SelfID" on DISK-Setup). The bus is scanned when DISK mode is
entered, not at boot. Selection: TEMP = own | target bit, TCH/TCM/TCL = time-out, SCMD 0x21 (select). Command, status and message bytes, and small
data-in replies, go by the **manual REQ/ACK handshake**: SCMD 0xE0 (set ACK) / 0xC0 (reset ACK) per byte, writing TEMP (command) or reading TEMP
(data in, status, message), with PCTL set to the phase each time and PSNS polled. Block data uses a **DMA transfer**: SCMD 0x80 with TC = count,
DMAC channel 0 (CHCR 0x4041) from **0x800021** (the DMA data port) to memory. Disconnect after COMMAND COMPLETE raises INTS bit 5.

Model: `src/mb89352.hpp` (SPC: select / time-out, manual handshake, program and DMA transfer, phase mismatch -> service required) and
`src/scsi_disk.hpp` (target: TEST UNIT READY, REQUEST SENSE, INQUIRY, READ CAPACITY, READ/WRITE 6/10, MODE SENSE/SELECT, READ TOC ...;
UNIT ATTENTION after reset). MODE SELECT's block descriptor sets the block length: the A4000 switches a CD-ROM to **512-byte blocks** for some reads.

**Mounting [V].** DISK -> F5 (DISK-Disk) lists the bus: ID, MAKER, NAME (from INQUIRY), MOUNT. Knob 2 moves the cursor, **knob 3 turns MOUNT
on**. A FAT16 hard-disk image (no partition table) then shows as a volume (its label) on DISK-PgmLoad / SmpLoad / Volume. DISK-Setup also has
"TopPartition", so partitioned disks are expected too [not tried].

**CD-ROM [V commands, ? formats].** With a CD-ROM at id 4 and MOUNT on, the firmware loops: READ TOC, MODE SELECT 512, READ CAPACITY, READ block 0 and 1,
MODE SELECT 2048, READ block 16 (ISO9660 volume descriptor) and block 8. A plain ISO9660 disc is not listed as a volume; a real A-series / Akai
sample CD image is needed to go further.

**The list is made once [V, V2 firmware].** Correction to the above: the bus is scanned the first time a DISK page asks, not every time DISK mode is
entered.  The scan (0x130E68 -> 0x18585C: a select and an INQUIRY for ids 0-7, about 5 s of machine time) is run by 0x15D508 only while the word at
**0x16B1A88** is 0; it then sets the word to 1, and DISK-Disk / PgmLoad / SmpLoad answer from the list in RAM from then on.  A CD put on the bus
after that stays out of the list until a reset (the same when it is taken off: it stays in).  The page's own state reset (0x15D2CA, on event 0x10000)
clears the word; nothing in the DISK pages, PLAY / DISK key presses or the MOUNT knob does.  Clearing the word by hand (two bytes) with the CD
attached makes the next page entry or redraw scan again and list it (tried: CD at id 4 added while DISK-Disk was up; MOUNT stays on for a CD that
was mounted before).  The plugin does that when a CD or hard-disk image is mounted or taken out while running (`scsi_rescan`), after checking the
three code words that address the flag (0x15D378, 0x15D52C, 0x15D6C8).  An image attached while the scan is under way (its ~5 s) can still be missed.

Not tried yet: saving (Command Save needs a destination folder chosen through its pages), so the write paths of both SCSI and floppy are untested.

## 13. Round 9: the SWP30B, sound (2026-11-16)

**Core.** RS7007's SWP30 core (S-MU2000's, calibrated on the RS7000's SWP30B) runs at 44.1 kHz, caught up to the CPU's cycle count on
every access to its window and at the end of every run slice.  The CPU window is **0xD80000-0xD81FFF** (16-bit, mirrored to 0xD8FFFF);
byte offset / 2 is the chip's register index, as on the MU2000 and RS7000.  The output goes through a 5 Hz high-pass (the analog outputs
are AC-coupled; the chip idles at +312).

**Wave-memory port [V from the firmware, 0x16A2A0-0x16A6BA].** Address 0x11C/0x11E (word address, 25 bits), count 0x19C/0x19E, command
0x21C: **0x4000 = write, 0x8000 = read**, 0 = idle (the RS7000 uses 0x5000 / 0x9000).  Writes: wait until 0x21E's low byte is 0, write
0x29C (high half) then 0x29E (low half, stores and steps the address).  Reads: one check of 0x21E bit 15 or 14 (else error A205), then up
to 8 words read back to back from 0x29C / 0x29E.  Patched into the core behind `set_a4000_wave_port`.

**Sample counter [V].** The delay at 0x1699CE writes 0x8000 then 0x001F to 0x30E and waits until 0x30F reaches its count: 0x30F counts
samples.  Without it the boot stops in that loop.

**Sample memory [V from the firmware's free list + service manual].** 4 MB on the board (IC534/535, two 16 Mbit DRAMs) plus SIMMs in
pairs (2 x 4 / 8 / 16 / 32 MB, 72-pin); with 4 x 32 MB the on-board 4 MB is unused (128 MB).  The firmware keeps it as **one block that
ends at word 0x2000000**: its free block starts at word 0x1F00000 with no SIMMs, 0x0F00000 with 64 MB of SIMMs (halfword addresses at
0x16B1D60 / 0x16B1D4C).  The memory test (in 0x12580E) programs the SMI (IC516, D65621, 8 word registers at **0x980000**, 6-bit data)
and the SWP's DRAM config register 0x69C (0xD1F0 / 0xD000 / 0xD0F0), writes 0x162E04D2 and tests the neighbour 0x200 / 0x400 words away,
then walks the address bits of every 8 MB block.  Model: flat RAM, top-aligned, SMI ignored.  0 / 32 / 64 / 128 MB of SIMMs give
FREE MEMORY 4096 / 36864 / 69632 / 131072 kB, the manual's figures; 8 and 16 MB SIMM pairs come out as 4 MB (the SMI's decoding would
be needed, as on the RS7000).  At power-on the firmware writes its five built-in waves (pulse 3, saw up, sine wave, square, triangle)
at the top of the block.

**Checks.** AUDITION on "sine wave" plays a clean sine at 369.9 Hz (MIDI 66, -0.7 cent); with Rch ASSIGN set to "=Smp" (knob 4 on
PLAY-SmpSel) MIDI note 60 plays 261.56 Hz and note 72 523.11 Hz.  Native: 14 s of machine time in 2.8 s with sound; wasm: 1.9x real time
in Node.  Not checked: effects (MEG programs), sampling (0x7000 recording; there is no audio input), the A/D path, outputs other than the
stereo pair.

## 14. Round 10: floppy changes, DISK-Import, files from the browser (2026-11-16)

**Floppy changes [V].** The driver's media check (0x18C756, called whenever a DISK page wants the floppy: 0x1501A4 <- 0x14D36A <- 0xAF314
"FDDRV:") does SENSE DRIVE STATUS and looks at ST3: READY (bit 5) clear -> A905 "no drive" and the flag **0x015D8C7C** is set, after which
0x18C756 answers A905 without touching the FDC until the next power-on (only the init at 0x18CDE4 runs the full check, 0x18C888, again).
READY set and DSKCHG (bit 3) set -> a seek to cylinder 1 and back, then A900 = "changed", which makes the file system remount.  So the
drive is a PC-type drive whose READY is always on, and the change shows only in the DSKCHG latch, which a **step** clears once a disk is
in (a recalibrate at cylinder 0 issues no step).  Model: ST3 READY always set, latch set by insert / eject and while empty, cleared by a
seek or recalibrate that moves the head; no ready-change interrupt.  A floppy inserted or ejected while running is now seen on the next
DISK page (spin-up and the FAT read take about 5 s, during which the panel drops keys, as the real unit would).  AutoMntr (0xAD210)
only re-checks a floppy that is mounted (removal), every 1.5 s.

**Address 0 [V].** DISK-Import hung in 0x14F5E2, which counts '\\' in a path by calling strchr (0x194198) until the string ends; when
no separator is left strchr returns 0 and the loop goes on from address 1, ending only on a zero byte there.  On the unit address 0 is
the boot block, whose reset vector points into the block itself (byte 1 = 0).  The stand-in boot block now has its reset PC at 0x400,
a three-instruction jump to the application's entry, so address 0 reads 00 00 04 00.

**Import [V].** DISK, F6 (DISK-Import) lists WAV and AIFF files (also Akai and others: "Import File?", "Export WAV?", "Export AIFF?");
knob 4 picks the file, a push on knob 4 asks "Import File?", knob 5 = YES.  A 220 Hz WAV on a FAT12 floppy (or a FAT16 volume) comes
in as sample "TESTSINE" and auditions at 220.01 Hz.

**The page's file routes** (web/aseries_vdisk.js, web/aseries_web.js): the panel's floppy library -> the floppy drive; its Drive Image
Browser -> SCSI id 0 (a CD-ROM image -> id 4), read from the File in 1 MB slices (`BlockStore` / `HostStore` in src/scsi_disk.hpp: the
A4000's writes stay in the core, 512 bytes at a time, and "save SCSI" downloads the original with them on top); its Folder Browser ->
a floppy or disk image goes to the drive or the bus, any other file is put on a FAT12 floppy made for it (up to 1,457,664 bytes) or
on a FAT16 volume "FOLDER" at SCSI id 5 whose data area is the File itself.

## 15. A3000 volumes (2026-11-16)

Three A3000 sets (PhatBeats Vol 1, VL-1 Rhythm, CrystalSynth; zips of the A3000's floppy files) load on the emulated A4000.  An A3000
volume is a FAT floppy whose files have 8.3 names with a running number as the extension (`SMP_2999.008`, `001_____.002`), an empty
`A3000_SY.0nn` and `YAMAHA.SYM`: byte 1-16 the volume name, then 38-byte entries in extension order with the long name and folder
(`\PROG\001`, `\SBNK\BounceFilter`, `\SMPL\SMP 036790`, `\SBAC\OCEAN`, `\SEQU\VL-1 128.08 BPM`), and the folder list from 0x2167.

**At power-on the A4000 loads such a floppy by itself** ("Now Loading..." with the A3000 names): VL-1 Rhythm (251 KB) in about 24 s of
machine time, ending on UTIL-Sequence with its sequence, which plays (knob 5); CrystalSynth (1.3 MB) in about 65 s, ending on program
001 OCEAN of its 8 programs (OCEAN, DECAY 1, BELLFLUT, SPARKLE, CRYSTAL, SYNCLAV ...), which plays a slow pad from MIDI notes; PhatBeats
(1.25 MB, sample banks only) in about 58 s, its breaks in PLAY-SmpSel, which audition.

The page turns a .zip of such files (from the floppy slot, the floppy library or the folder browser) into a FAT12 floppy, or a FAT16
volume at SCSI id 5 when the files do not fit: the files of the folder that holds YAMAHA.SYM, under their own 8.3 names, labelled with
the volume name (web/aseries_vdisk.js `fromZip`).

## 16. The A5000's slave processor (2026-11-16)

The A5000 board has a second SH7043A (IC75, HD6437043AE00F in the A5000 parts list; the A4000 list has none) with its own flash
(IC61/62), DRAM (IC65/66), SWP30B (IC506) and effect DRAM (IC504), and a dual-port memory (CY7C136 x 2, IC63/64) shared with the master.

* `0475slv1.pgm` ("A5000      sl C", V1.50) has the master file's format: decoded it is SH-2 code for 0x40000 (reset PC 0x43D98) with the
  HI-SH7 kernel and its own tasks (TGM, EFM, EFM_CNT, EFM_TEMPO, DBT).  `decode_pgm` takes both headers.
* Slave map: 0x000000 flash, 0x400000 the dual-port memory, 0x800000 an expansion probe (write 0 / read 1, write 1 / read 2 at
  0x40598: absent on the board), 0x900011 + 2n a 16550-type UART (probed at 0x404EE: write 10 / 5 to 0x900019, read back), 0x980000
  SMI, 0xD80000 SWP30B, 0xF80003 DIP byte, 0xF80007 LED latch (12-15), 0x1000000 DRAM.  IRQ0 (vector 64 -> 0x44054) is the mailbox,
  IRQ3 (vector 67 -> 0x43698) the UART.
* Dual-port memory: 4 KB (2 K x 16) mirrored through 0x400000-0x407FFF on both buses.  The master writing 0xFFE pulls the slave's IRQ0
  until the slave reads it; the slave writing 0xFFC pulls the master's IRQ0 until the master reads it (the CY7C136 mailboxes).  Messages:
  master 0x080D = "versions" (the slave answers 0x080E with its version at 0x710 / 0x714: "SLV:V1.50A"), negative words are acks.
  The stand-in used without the slave firmware (`--a5000` alone) gets through "SYNC NEGO" but stops at "init TGM".
* Both CPUs run in turns of 1024 cycles; both chips render from one sample counter.  The slave chip's MELO outputs go into the
  master chip's MELI inputs (as on the MU2000): the slave routes its voices to MELO 2/3 (mixer route 0x0002), and the master firmware
  routes MELI 2/3 (mixer inputs 0x52 / 0x53) to the same MEG input as its own voices.  A 32-note chord sounds 104 voices, 53 of them on
  the slave; without the MELI path the level drops by the expected ~3 dB.  The slave chip reads the same sample memory.
* MIDI: the A5000's master SCI0 receives (SCR 0x50) as well as SCI1: SCI1 is MIDI IN A, SCI0 MIDI IN B (`serial_input(bytes, 1)`).
* Slave DIP bit 3 with the UART present starts the slave's DBUG+ monitor ("A5000 Slave V1.50A", task list); the master then waits at
  "init DPM", so the normal setting is 00.  The slave's own DAC pair (the A5000's extra outputs [?]) is not used yet.

## 17. The SPF gate array and the REC pages (2026-11-16)

0x880000 is IC11 (D65636GF "SPF", XS369A00): two serial audio inputs (the PCM1800 A/D converter IC807 and the digital input),
read by DMA.  Registers (16-bit): 0 the input FIFO, 2 and 4 control (the "init ADR" test at 0x171B7C writes A008 / 2451 and reads them
back; 0x880004 bit 3 turns DMA requests on), 6 status: bit 8 the frame clock, bit 1 FIFO empty.  REC (0x170C46) masks interrupts and
waits for bit 8 to go 1 then 0, then starts DMAC channel 0 (SAR 0x880000, external request, 124 words a block); with nothing at
0x880000 it waited forever, which froze the emulator on the REC key.  The model: the registers, the frame bit from the cycle count,
FIFO never empty, and one stereo pair of silence per sample through the DMAC channel.  The REC pages, the level meter and recording
(knob 5 GO, knob 4 START, knob 5 FINISH) work.

**The input (0.7.0).**  `Board::audio_input` queues 44.1 kHz stereo frames; each frame the machine renders takes one pair from the queue
(silence when it is empty, the last pair dying away at 7/8 a frame) and puts it through the DMAC channel as two words, signed 16 bit, left
first.  Checked with the firmware (`aseries_boot --audio-in-sine 1000:A --script "REC,W1000,F2,W1500"`): the REC page's level meter
rises 4 pixels for each doubling of A (A = 0.0625 .. 0.5; 1.0 reaches the top), so the words are signed, 16 bit and full scale at 0 dBFS.
The converter runs whether or not the DMA is on (a frame is used up either way), so a recording starts with what is playing then.  Not
modelled: the PCM1800's own filter, the digital input (DIRCCK / DIRCLD ...), the analogue gain of REC VOL beyond the plug-in's scaling.

## 18. Floppy speed (2026-11-16)

Loading a full floppy took about a minute of machine time, with the CPU 96 % in the kernel's idle loop.  The floppy driver calls
dly_tsk(1) (0x412C0, one 10 ms tick) after every byte it writes to the FDC's data register (0x18C1DE, returning to 0x18C200) and after
every result byte it reads (0x18C2DE -> 0x18C2FA; also 0x18C28C, 0x18C2D4), so a 9-byte command and its 7 result bytes cost 160 ms;
before using the drive it sleeps 120 ticks (-> 0x18C42E).  The CRYSTAL disk made about 5,700 of those calls.  `Options::fast_floppy`
(default on; `--real-floppy` turns it off) returns from dly_tsk at once when it is called from those five places; the emulated FDC is
ready at once, so nothing else changes: the same disk's reads now end 5.4 s after power-on, against about 66 s.  The remaining FDC traffic is the drive's disk-change poll every 1.5 s.

## 19. CD-ROM images (2026-11-16)

An A4000 CD-ROM is read like its hard disks: a FAT volume on the disc.  A 64 MB FAT16 image (mformat, volume label CDTEST, one WAV)
mounted as a CD-ROM at id 4 shows as the volume CDTEST on DISK-Disk / PgmLoad, and DISK-Import loads its WAV.  The firmware's commands
for a CD-ROM: TEST UNIT READY, INQUIRY, REQUEST SENSE, READ TOC (allocation 0x324, format 0, LBA), MODE SELECT (block length 512),
READ CAPACITY, READ(10).

`src/cd_image.hpp` turns image files into the disc the target serves: 2048-byte user data per LBA (raw sectors: after the 16-byte sync
+ header, or 24 bytes for MODE2 form 1, chosen from each sector's mode byte; MODE2/2336: after the 8-byte subheader) and a track list
for READ TOC (format 0 and 1, LBA or MSF).  Cue sheets: FILE (BINARY, WAVE: after the RIFF header), TRACK (AUDIO, MODE1/2048,
MODE1/2352, MODE2/2352, MODE2/2336, CDI), INDEX 00 / 01, PREGAP, POSTGAP; within a file a track runs from its first index to the next
track's.  Audio sectors and gaps read as zeros (a real drive refuses them).  Checked: the CDTEST volume as .iso, as a MODE1/2048 cue,
as raw MODE1 and MODE2 .bin (with and without a cue), as a raw .img, as one .bin with a data and an audio track (INDEX 00 pregap), and
as two files (data + audio with PREGAP): all mount, and the WAV imports from the .bin/.cue (`tests/cd_image_test.cpp` checks the
sectors and the TOC).  Not emulated: PLAY AUDIO / READ SUB-CHANNEL (the REC-CDDACtrl page plays CD audio into the sampler's input).

**ISO 9660 discs (Yamaha's factory CD-ROMs).**  A factory sample CD (Guitar/Bass, volume XY010A0, ISO 9660 with the volumes as folders:
`<vol>\F001\PROG`, `SBNK`, `SBAC`, `SMPL`, a `0000` file of names in each) showed in DISK-Disk and mounted, but no volume appeared: after the
FAT probe (512-byte blocks, LBA 0 and 1) the firmware sets 2048-byte blocks and reads the volume descriptors from LBA 16 (0x14C3A0;
"CD001" is matched at 0x14C724) with a *program transfer* (SCMD 0x84): it polls SSTS and reads DREG eight bytes at a time while DREG
full, one at a time while not empty, until SPC busy clears (0x181B40).  The SPC model queued a program transfer's bytes and completed it
at once, so the loop ended without reading and the descriptor buffer stayed empty.  Now the SPC stays busy during a program transfer,
DREG hands over the target's bytes as they are read (SSTS: DREG full with 8 or more waiting, empty with none), and the command completes
when TC runs out or the target changes phase.  With that the disc shows as GUITAR/BASS, its volumes list (Ba11 Finger ...) and a
program loads and plays (DISK-PgmLoad, LOAD, YES).

## 20. Clicks while effects change (2026-11-17)

Loading a program (the first of the Guitar/Bass CD's, ALM Fing) and changing programs while AUDITION is held both gave full-scale clicks,
some of them coming back a few tens of ms later.  Recorded with the boot tool (`KEY+` / `KEY-` hold a key across other script steps) and
traced with `WTRACE` / `WTRACE_LEN`, each one is an effect change: the firmware zeroes the effect's MEG constants, clears its reverb RAM
region (0x80E / 0x80F), rewrites its MEG program (0x40F address, 0x44E/0x44F/0x48E/0x48F data) and offsets, then writes the new constants.
Around each stage it sets sy50 / sy51 / sy52 (0xA0E, 0xA0F, 0xA4E) to 0x40 / 0x40 / 0x7f and back to 0x5a / 0x27 / 0x5a afterwards, the
values they get at boot.  Nothing used those registers.

The click itself is the new program's first sample: an instruction multiplies a register (m10) that the old effect had left at
0x400080 and saturates; the value runs to the left output (m30) and into a reverb delay line, hence the echo.  The MEG JIT, the region
skip and the baking make no difference (the interpreter does the same), and latching an instruction's four words until the last one did
not help either: it is not a torn instruction.

The emulator now (a) mutes the outputs while sy52 = 0x7f, with a 32-sample ramp each way, and keeps the MEG running underneath, which is
how the firmware evidently expects the hardware to behave, and (b) clears the m / r / t registers a MEG instruction writes when its code
changes, so a new effect starts from silence instead of the old effect's leftovers.  (a) alone leaves the echo; with both, the volume load
and the audition test have no clicks left (largest sample step during the load: the mute's own 1 % DC step; during the audition, the
largest second difference drops from 4762 to 274).  Both are A4000-only patches (third_party/PATCHES.md).  What sy50-52 do on a real chip
is not known; a mute is the reading that fits how the firmware uses them.

## 21. The editor's SysEx (2026-11-17)

The firmware speaks the A4000/A5000 MIDI data format (the owner's manual appendix, page 274 on; Yamaha's A5000 editor uses it).  What
the editor relies on, as checked against the emulated firmware:

* Identity request `F0 7E 7F 06 01 F7` -> `F0 7E 00 06 02 43 00 41 5A 03 ...`: family number 0x1DA (A4000), 0x1DB (A5000); the bulk
  header's model is "0474" / "0475".
* Dump request `F0 43 2n 7A "LM  0474" xx name(16) F7`, xx = OL (object list, name "Object List"), PG (program "001".."128"), SB,
  SP, WD.  A bulk is `F0 43 0n 7A {count(2, 7-bit) body checksum}* F7`, bodies under 4096 bytes, the first starting with the
  26-byte header; the data is nibbles, high first; the checksum is the XOR of the body.  The layouts are the manual's: program
  408 + 56 per assigned sample (easy edit), sample bank 312 + 20 per member, sample 336 (112 header + the 224-byte sample parameter
  block).  The object list lists each program followed by what was loaded with it; banks and some samples come at the end, so a
  program's contents come from its PG dump.
* A wave dump (WD) is one message per block, each with the header and a 2-byte block number; block 0 carries a 73-byte object
  header (type 2 at 0, name at 2, word count at 20) and 1960 data bytes, the others 2032; 16-bit big-endian words.
* Parameter change: object select `F0 43 1n 58 00 name(16) type F7` (program 20, bank 17, sample 16), then object edit
  `F0 43 1n 58 01 P1..P6 data F7` (data in nibbles, 1, 2 or 4 bytes).  Sample parameters are P1 = 2, P2 = 3..88 (the manual's
  table); a bank's own value is the same on the bank, its "value enable" bit is P1 = 1, P2 = 4, P3 = parameter.  A program's
  settings for its n-th assigned sample are P1 = 2, P2 = n / 100, P3 = n % 100, P4 = 2..32.  A parameter request
  (`F0 43 3n 58 01 P1..P6 F7`) is answered with select + edit.  No message on the screen, no protect.
* Object link change `F0 43 1n 58 04 upper(16) type lower(16) type on F7` puts a sample or bank into a program (or takes it out).
  A sample that belongs to a bank is not linked on its own.
* New samples: a sample bulk (SP) and then its wave bulk (WD), back to back.  Bulk Protect (UTILITY, SysEx; on at every boot) must be
  off: firmware V2 keeps it in the byte at 0x15F7236.  After each bulk the firmware shows "MIDI Bulk was received." and holds the
  next bulk until the box is confirmed (knob 5); a bulk for a new object sent before that is lost.  The sample block has a hidden
  pitch word at 54 (and 56 for R), which the firmware plays from: 1024 x (original key - 1) / 12 + 1024 x log2(44100 / rate)
  - 1024 x fine / 1200 (fits every sample checked to within 3); a bulk has to carry it.
* MIDI IN at 16 times 31,250 baud loses bytes of a wave bulk; 8 times keeps a short one but loses bytes of a long one (a 4 s wave)
  unless there is a pause after every block (20 ms is enough: the firmware stores the block meanwhile); the editor sends that way.  build/aseries runs SCI1 that fast (the SCI's
  bit clock divided, an A4000 patch in sh_sci) only while the editor transfers.
* Stereo samples: the sample bulk names both waves (L at 64, R at 80), clears "mono sample" (bit 1 at 40 of the parameter block) and
  carries the R copies of original key, rate, fine tune, pitch word, start, length and loop; then one wave bulk per side, back to
  back, each confirmed.  Both voices play in the middle until the expand width (108) is raised: at +63 the left wave is heard only
  on the left output and the right only on the right (checked with 440 Hz left / 660 Hz right).  The editor imports a stereo file
  that way, with the width at +63.  (The Guitar/Bass CD's samples are all mono, the "-L" waves of stereo originals included.)

## 22. The editor's import through an emulated disk (2026-11-17)

Sending a sample as a SysEx bulk (section 21) takes about 45 s for a 2 s stereo file even at 8 times the MIDI speed; the firmware's
own WAV import from a disk takes under 0.2 s.  So the editor builds a FAT16 volume holding the files (16-bit WAV, a `smpl` chunk for
a loop, 8.3 names from the file name: A-Z 0-9 _ -, `_2`.. when taken), uploads it as a SCSI disk image ("A4K-EDITOR.img", 8 MB and
up with 1 kB clusters so the upload is quick) at a free id, and has build/aseries press the keys ("ed-keys", a step list run in machine
time, unpaced meanwhile):

* DISK, then F5 until the title reads "Disk" (F5 toggles Disk and Setup: a second press lands on Setup, where the next encoder moves
  change SelfID; every page change is checked against the title's pixels, x 26-89, y 3-11).
* Disk page: knob 2 (E1) picks the id row (the list runs past SCSI 7 into the IDE rows, so -24 first reaches the top), knob 3 (E2)
  MOUNT off and on, so the firmware reads the new volume.  A row shown as "------" mounts all the same.
* F6, Import (title checked): E1 picks the drive (in id order; +8 reaches the last, the editor's disk), E3 (knob 4) the file.  With
  VIEW = ALL "<Current Dir>" is listed first, so the first file is one step down unless the IMPORT label (x 200-239, y 72-79) is
  already shown.  Knob 4 = IMPORT, only when a file is selected; then "Import File? Are you sure?" (x 0-159, y 57-66), knob 5 = YES.
  Knob 5 without the box cycles VIEW (ALL / SMP BANK / SAMPLE / SEQUENCE), which is kept in the EEPROM, so YES is pressed only once
  the box is seen.
* The sample is named after the 8.3 name; its waves "SMP nnnnnn -L / -R".  A stereo WAV comes in as a stereo sample with the expand
  width at +63.  Then the editor reads the object list (each file there, else an error), links the samples into the program and sets
  their keys by SysEx.
* Encoder acceleration: detents closer than about 30-40 ms count extra, so exact moves go one detent per 40 ms; only the "go to the
  end" moves (|d| > 10) go at the panel's 6 ms.
* Timing (build/aseries on the test machine): upload 0.3-0.4 s, key script 4-6 s, object list and program update 1-2.5 s; one to three
  files, a 2 s stereo one included, 6-10 s in all.  The A5000 behaves the same.

## 23. Program-wide settings and effects over SysEx; names for values (2026-11-17)

Found with parameter requests to the running firmware (what it answers, what it accepts), the LCD, and the firmware's own tables.

* Program parameters are object edits on the program (object select type 20, name "001".."128") with P1 = 1: P2 0 name (8 bytes, read only),
  1 / 2 controller reset / note-on toggle per MIDI channel (P3 0-31: A01-A16, B01-B16), 3 AD in on, 4 AD in source, 5 AD in L pan, 6-9 AD L
  output 1, level, output 2, level, 10 program level, 11 LFO cycle, 12 LFO sync, 13 transpose, 14 LFO tempo, 15 LFO wave, 16-18 portamento type,
  rate, time, 19 S/H speed, 20 number of samples (2 bytes, read only), 21 effects, 22 program controls (P3 control 0-3, P4 0 device, 1 function,
  2 type, 3 range), 23 effect 1-3 connection, 24 LFO initial phase, 25 LFO reset MIDI channel, 26 LFO reset note, 27-31 AD R pan, output 1,
  level, output 2, level, 32 effect 4-6 connection, 33 step wave total steps, 34 step wave slope, 35 step values (P3 0-15).  One byte each
  except where said.  A value out of range is ignored (not clamped).
* Effects: P2 = 21, P3 = effect 0-2 (0-5 on the A5000), P4: 0 on (1 = on, 0 = bypassed: the LCD shows the effect as "---"), 1 input level,
  2 output level, 3 pan (±63), 4 type, 5 parameter (P5 0-15, 2 bytes signed), 6 output (0-5: StereoOut, AsgnOut L&R, 1&2, 3&4, 5&6, DIG&OPT),
  7 width (-126..0).  Connection 0-4: 1/2/3, 1→2/3, 1→2→3, 1/2→3, 1→2←3.  Setting the type loads that type's own settings.
* Effect types: 97 (0-96).  The SysEx value is the firmware's internal number; the LCD lists them in another order and shows the position
  ("046/Chorus" is type 28).  The firmware: the position→type table (97 bytes at offset 0x172cfc of the decoded program image), a
  (group, index) byte pair per type (0x172c38), the type names per group (a code switch at 0xaff34), the parameter names (lists in the order of
  the YAMAHA XG effect blocks, 0x19222c) and, per type, the order the sampler shows and addresses them in (16-byte rows, switch at 0xbd7dc):
  parameter P5 = k is the k-th one on the LCD ("1/Dry/Wet Balance, 2/LFO Frequency, ..." for Chorus).  The ranges were taken by asking:
  web/aseries_editor.js has the resulting table (FX).  The value tables (LFO Hz, EQ / filter frequencies, reverb time, room size, ...) are the
  firmware's display tables.
* Sample parameter names checked on the LCD: loop mode 0-5 "-->", "-→0", "→0→", "←--", "One→", "One←"; control function 0 off,
  1 PitchModDepth, 2 AmpModDepth, 3 CutoffModDepth, 4 Cutoff Bias, 5 Fltr Q/Width, 6 Pan Bias, 7 Pitch Bias, 8 Level, 9 LFO Speed, 10 LFO
  Delay, 11 AEG Atk, 12 AEG Rel, 13 PEG Atk, 14 PEG Rel, 15 FEG Atk, 16 FEG Rel, 17 Pitch Bend, 18 StartAddress, 19 FEG AllLevel, 20
  CutoffDistnc, 21 Filter Gain, 22 PortamentR/T, 23 AEG Dcy, 24 AEG SusLevel, 25 FEG Dcy, 26 FEG Init, 27 FEG SusLevel, 28 PEG Dcy, 29 PEG
  Init, 30 PEG SusLevel, 31-36 Ctrl1-6 Range (the firmware's name list is in another order); control device = the controller number;
  outputs 1 and 2 as in the manual's table; filter types, EQ types, pitch bend types, AEG attack mode from the firmware's lists.

## 24. Clicks on program and effect changes, again (2026-11-17)

Recorded with the boot tool (the Guitar/Bass CD's programs, PLAY, F1, knob 2 through the programs with and without AUDITION held; then
random effect types by SysEx under a held note) and traced with WTRACE:

* The 32-sample mute of section 20 cut a playing sound in 0.7 ms and back: a click of its own.  Now the outputs run 384 samples late,
  so the mute fades out before it starts and back in after (raised cosine, 8.7 ms each way).  (m45: no delay any more; the effect
  writes wait for the fade-out instead: section 32.)
* Full-scale clicks with no note playing, echoing every 22 ms: during the hold the half-written program still produced saturated
  samples, and they went into a delay line (the region was enabled); the mute hid them then, but they came back from the delay memory
  after it.  Every delay-memory region is now off during the hold (writes dropped, reads 0, as the firmware's own 0x80E bits do); the
  firmware's real 0x80E value is kept and read back.
* The notes of the old program stop with the fastest release (0x09 = 0xfe00): -40 dB in 1 ms, which clicks.  A voice's attenuation
  now rises by at most 0x20 a sample (-40 dB in 5 ms; slower releases are unchanged).  Mixer levels turned down at once fade down too
  (2 steps of the attenuation a sample).
* Left: a retriggered voice (a new note on a voice still sounding) restarts at once; low-level DC steps (about -43 dBFS) from some
  effects' first samples.


## 25. A folder drive the A4000 formatted (2026-11-17)

* Reported: after DISK's format of a folder drive, every write-back said "no boot signature", so nothing the A4000 saved reached
  the folder.  The volume reader wanted 0x55AA at the end of sector 0 (and of the boot sector), as a PC writes; the A4000's format
  leaves it out **[V: the message]**.  What the format puts in sector 0 (a boot sector, or a partition table and a boot sector further
  on) is **[?]**: no firmware run here.
* Now: a boot sector is recognised by its BPB (512-byte sectors, a power-of-two cluster size, 1 or 2 FATs, reserved sectors and FAT
  size not 0, a root directory, inside the disk; a jump byte or a media byte), at LBA 0, else at each partition of the table, else at
  the first such sector in the first 4096.  Each volume found is written back (the first into the folder, others into
  `PARTITION n`).  A disk with none: the message shows sector 0's first 16 bytes and keeps the first MB in the temp folder.
  `tests/folder_disk_test.cpp` checks a partitioned disk with both signatures cleared, and an empty disk.
* Then (m26): after the A5000's format, sector 0 starts `59 41 4D 41 48 41 5F 64 65 76 33` = "YAMAHA_dev3" **[V: the report]**, a
  string the firmware has (0x38F488, 0x38FE7C, 0x3941A4, near "PARTITION -A" and "EMI-DOS" FAT12 / FAT16 boot sector templates
  at 0x38F18F on).  So the A4000's own hard-disk format is a Yamaha header sector and FAT partitions; where the partitions start is
  **[?]** (not in the first 4096 sectors of a 256 MB disk).  The write-back now looks for boot sectors on the whole disk, volume after
  volume.  With none, the message lists the disk's first runs of non-empty sectors.

## 26. A drive attached while running; the A4000's own disk format (2026-11-17)

Both with the firmware in `aseries_boot` (new `--script` steps: `C:id:image` attaches a CD-ROM now, `O:id:file` writes a SCSI disk
image out).

* **A drive attached while running [V].** DISK-Disk's list (ID, MAKER, NAME) comes from a bus scan: at power-on, when DISK-Disk is
  first shown, and when a MOUNT setting is turned.  A CD-ROM attached while DISK-Disk has already been shown stays "--------"; waiting,
  PLAY / DISK, or F5 to DISK-Setup and back do not scan again.  Knob 2 to its id and knob 3 MOUNT on does: the line then reads
  EMULATED CD-ROM, on, and the volume (CDTEST) shows on DISK-PgmLoad.  No reset needed; the notes now say the line shows ---- until
  MOUNT is on.
* **FORMAT [V].** COMMAND on DISK-Disk -> DISK Command Select (SAVE, FORMAT, COPY_VOL, SYS_FILE / BACKUP, CD-DA, LOAD_OS; knob pushes
  pick).  Command Format: FormatType Logical, DrvID, PartitionName "New Partition", NumberOfPartitions 1; knob 1 EXEC, knob 5 YES.  On a
  256 MB disk it writes: LBA 0-3 and 5 "YAMAHA_dev3" (LBA 5 has the partition name at 0x40), LBA 7 and 71 (bitmaps?), LBA 135 (a
  superblock, big-endian), LBA 915 (the root directory: ".", "..", "sfserrlog", "sfserram").  **No FAT anywhere**: the A4000's
  hard-disk format is Yamaha's own file system ("SFS"; the files carry "FSFSDEV3SPLX" + SMPL / SBNK ..., as on the factory CD-ROMs).
* **SAVE [V].** Command Save on a FAT16 volume shows no EXEC: the A4000 only saves to its own format (a FAT hard disk or CD is read:
  load, import).  On the formatted disk, Save All (knob 1 EXEC, knob 5 YES) writes a volume "New Volume" with SMPL, SBNK, SBAC, SEQU,
  PROG folders and a file per sample / bank (34 sectors changed, 2 KB blocks from LBA 915 on).
* So a folder drive (FAT16) can be loaded and imported from, but not saved to; once formatted it holds an SFS volume, which the
  write-back (FAT only) cannot read.  Saving into a folder needs an SFS reader (and, to load the files again, an SFS writer).

## 27. The A4000's own disk format (SFS), read and written (2026-11-17)

From disks the firmware formatted (128, 256, 512, 1024 MB) and saved to, in `aseries_boot` **[V]**; the partition table of a disk with
more partitions is **[?]** (the format screen's NumberOfPartitions did not change with the script's knob).

* **Disk.** LBA 0 and 1: "YAMAHA_dev3"; 0xA0 the disk's sectors, 0xA8 the partition's first LBA (3), 0xAC its sectors.  LBA 2 holds
  "0931de20".  Partition: its LBA +0 and +2 the same header ("YAMAHA_dev3", the name at 0x40 padded to 16, then big-endian: 0x90 size
  in 1 KB blocks = sectors / 2, 0x9C the second bitmap's block = 2 + B, 0xA4 the inode table's block = 2 + 2B, 0x11C and 0x17C the
  partition's sectors, 0x14C the disk's), B = bitmap blocks = blocks / 8192 rounded up.  Everything else in those sectors is the same
  for every size (and partly stale RAM).  Block b is at partition LBA + 2b.
* **Bitmaps** (blocks 2 and 2 + B, the same): bit b, MSB first, set while block b is used; only blocks from the inode table's end on
  are marked.
* **Inode table**: 358 blocks of a 2-byte header (0x0001 once used) and 14 records of 72 bytes: u32 blocks, u32 size, four extents
  {u32 first block, u32 blocks, u32 bytes} (a slot can be empty with the next one used), 8 bytes 0xFF (more extents elsewhere?
  not seen), u8 mode (0x94 directory, 0x9E file), "dir" or 0, u8 links (a directory: 2 + its subdirectories), u16 flag.  Inode 0
  "sfserram" (a B-block directory right after the table, zero), 1 the root (2 blocks after it), 2 "sfserrlog" (empty).
* **Directories**: 32-byte entries {u16 32, u16 name length + 1, u32 inode, the name (NUL-terminated; the bytes after it are
  garbage)}.  "." and ".." first.  A volume is a root directory (name padded to 16) with SMPL, SBNK, SBAC, SEQU, PROG; in those one
  file per sample / bank / ... (names padded to 16; the files start "FSFSDEV3SPLX" + the kind, as on the factory CD-ROMs).  Space
  goes in 2-block (2 KB) units.
* **"sfserrlog"'s flag** (its record's last byte): FORMAT leaves 0, the first save sets 1.  A disk with directories on it and the
  flag 0 hangs the A4000 when it lists the disk (DISK-PgmLoad never opens).
* **Free space** shown = the bitmap's free blocks: a disk made here showed 262665 KB free on DISK-Disk, as computed.
* **Made here, checked in the firmware**: an empty disk (the same bytes as FORMAT's but the garbage after names); the exported
  volume of an A4000 save, rebuilt: DISK-SmpLoad lists its seven samples, LOAD reads one ("Same name!"); SAVE All (wipe) onto it,
  exported again: the same files as the A4000's save onto its own formatted disk; a directory of 70 samples (grown past 2 KB)
  lists to "wave 70".
* `src/sfs_volume.{hpp,cpp}`; the folder drive uses it (`folder_disk.cpp`): a folder with volume folders is made into an SFS disk,
  an SFS disk is written back as `<volume>/<SMPL ...>/<name>` (FINDINGS 25 / 26's FAT-partition guess was wrong: no FAT on these
  disks).  `tests/folder_disk_test.cpp` builds, exports and rebuilds one.

## 28. Loops that start after the sample's first word (2026-11-17)

Reported: some programs (a user's "M.Bs 1a", volume SEQU) loop the whole sample instead of their loop.  Its samples' headers
(SMPL file, big-endian at 0x94 / 0x98 / 0x9C): length 0x7458, loop start 0x6C68, loop length 0x3D7 (the loop ends at 0x703F).
With the program loaded from a disk made from the user's files, key-on of note 0x2B, the firmware writes channel 0 **[V: WTRACE]**:
start (0x12/0x13) = 0, loop (0x14/0x15) = 0x703F, address (0x16/0x17) = 0x1FFC3D8 (the sample's first word: the next sample sits
right below it), key-on, then two samples later start = 0x8000'6C68.  So for the A4000 the loop register is the loop's **end**
counted from the address, and start with bit 31 holds the loop **start**: the wrap goes back to it, by end - start.  The core took
start as "samples before the loop point" only at key-on (0 here) and wrapped back by the whole loop register, to the address: the
whole sample looped.  Now (A4000 only) with start bit 31 the wrap goes back by loop - (start & 0xFFFFFF), and a key-on with bit 31
set starts at the address.  Checked: the wraps of that note go back 0x3D7; the MU / RS7000 behaviour is unchanged (bit 31 is not
looked at without the A4000 wave port).

Also from that report: the user's files named the samples "SY Bs Ma 043 #Uf02a", which is how a zip of a folder on a Windows drive
under WSL names "*" (kept there as U+F02A); the disk made from them lacked the names the program asks for ("Cannot find associated
file").  The folder drive now reads U+F000-U+F07F and "#Uf0xx" in names back as the character (0x00-0x7F).

## 29. Faster loading: the idle loop skipped, disks run ahead (2026-11-18)

**Where a load's time goes [V].** Importing a 5.3 MB WAV from a FAT16 disk on SCSI id 5 took 18 s of machine time (about 290 KB/s).
A PC histogram weighted by machine cycles (`A4K_PROF_CYC=1` with `A4K_PROF`) puts 97-98 % of that time in the kernel's idle loop
(OS V1.50, 0x43176: `LDC R0,SR` then a poll of the dispatch-request byte at 0x0151A0F0 until an interrupt handler sets it); the firmware
reads 2 KB, then waits several ms for its next wake-up.  The pace is the firmware's own, so the machine time stays; the host time does not
have to.  Plain running is idle-bound too: 96.5 % of the instructions of an idle A4000 are that loop.

**Idle skip (`Options::idle_skip`, default on).** The PC hook stops the CPU's slice when it reaches the loop's branch (0x4317E) with the
byte 0 and the interrupt mask 0; `run_cycles` then advances the cycle count to the next event (a timer, a CPU event, the SPC, MIDI in,
the slave; the slice it was going to run anyway) without interpreting it (`skip_cycles`).  Any interrupt that was waiting has been
taken by then (the poll ran with interrupts on), and nothing else runs in that loop, so the machine is the same: an A4000 run with an
import gives the same LCD frames and the same audio, bit for bit, with and without it (`A4K_NO_IDLE_SKIP=1` turns it off to compare).
The slave (A5000) runs the same kernel: its loop is at 0x42F42 (literal 0x0151A0E8 at 0x42F60, in its own DRAM) and is skipped the same
way; with it the master / slave interleaving changes slightly (the boot's click lands a few samples later).  The firmware is checked for
the exact code first.  A 30 s idle A4000 now takes 1.3 s of host time (6.3 s before), an A5000 2.8 s (17 s).
`A4K_IDLE_LOG=1` prints what was skipped.

**The PC hook's calls.** `smu2000::g_pc_hook_filter` (a bit per 16-byte line below 0x400000) limits the per-instruction hook call to
the few addresses it acts on (the floppy sleeps, the console, the idle loops) unless something traces every instruction.

**Fast loading (build/aseries and the plug-in).** `Board::disk_bytes()` counts the bytes the FDC (DMA) and the SPC (data phases) move.
While it changes (and for 0.3 s of machine time after), the host runs the machine unpaced and drops its sound, and the SWP30s skip the
MEG (`set_a4000_meg_off`, `Board::set_fast`).  The plug-in does it on its keeper thread (the audio thread outputs silence meanwhile) and
also while the editor reads the sampler's memory or brings files in; its import key script waits for the disk to go quiet (`D:ms`)
instead of a time guessed from the file size.  Plug-in Setup "Load from disks as fast as possible", build/aseries `--no-fast-load` /
`fast_load = 0` in its settings file.  Measured in the plug-in under Wine: the 5.3 MB WAV in 7.7 s (36.6 s in real time).

**What counts as a load (m38).** m37 counted every byte, and every byte paused the sound for 0.3 s: the audio input's DMA (the SPF at
0x880000, which runs whenever the firmware has the input on), and a drive's small replies to status polls, could do that while notes
played.  Now only the FDC's and the SPC's block transfers count (the SPC's data phases of 512 bytes and more, not the SPF), and a load
starts at 16 KB within 0.3 s of each other; a few sectors now and then play on.  An interrupt line that changes outside the CPU's slice
(the slave's, a DMA end, the FDC / SPC) makes the next slice run before the idle skip goes on (`irq_raised`).

**The plug-in's keeper thread (m38).** In m37 the keeper took the engine lock every 6 ms to look whether a load had begun.  The audio
thread only tries that lock (it never waits in a host's audio callback) and outputs a silent block when it finds it taken, so held notes
had holes in them, more on Windows, where a thread holding a lock can lose the processor for a whole time slice.  The keeper now takes
the lock only while a load runs (or, as before, while the host plays nothing); the audio thread is what sees a load begin.
Measured under Wine: a note held 6 s through the panel's AUDITION key, recorded from the host's real-time audio thread, has no
silent blocks; build/aseries recorded from its page stream (8 s held, A4000 and A5000, with a hard disk and a folder drive attached) none
either, and no switch into fast loading.

## 30. The AIEB1 I/O expansion board (2026-11-18)

The AIEB1 (A3000 / A4000 / A5000 option) adds ASSIGNABLE OUT 1-6, DIGITAL OUT (coaxial) and OPTICAL OUT, and DIGITAL / OPTICAL IN.
Modelled as RS7007's AIEB2: a board on the SWP30B's serial outputs (`src/aieb1.hpp`, `--aieb1`, `--aieb1-wav F`, `--aieb1-monitor` in
build/aseries and build/aseries_boot).

**Routing [V, measured].** "sine wave" (one of the five built-in waves) with its Output 1 set over SysEx (P1 = 2, P2 = 79) and
AUDITION held, the master chip's 16 MELO outputs logged (`A4K_MELO_LOG=1`: peaks every 0.5 s, and the DAC pair):

| Output 1 | where the note comes out (A4000) |
|---|---|
| StereoOut (1) | the DAC pair only (not the digital output) |
| AsgnOut L&R (5) | the second DAC pair (MEG m32/m33): ASSIGNABLE OUT L/R on the main board (below) |
| AsgnOut 1&2 (6) | MELO 8 / 9 |
| AsgnOut 3&4 (7) | MELO 10 / 11 |
| AsgnOut 5&6 (8) | MELO 12 / 13 |
| DIG&OPT (9) | MELO 14 / 15 |

The pan (P2 = 34) picks the side: -64 gives AS1 20832 / AS2 6384, +63 AS1 4055 / AS2 21504.  AsgnOut 1&2 comes out 12 dB louder than
the other pairs (MELO 1032160 against 258040 for the same note) [V that it does; why: ?].  Level: MELO >> 6 is the main output's level
(258040 >> 6 = 4031 against 4266 for the note on StereoOut); the board's 16-bit outputs use that.  With the board, a note sent to an
assignable output leaves the main output (peak 275, the residue, against 4084).

**Presence [V].** Nothing in the firmware tests for the board: the routing above is the same without one, the strings `BOARD NOT EXIST`
/ `NO REPLY FROM BOARD` belong to the test mode's MIDI test jig (0x955F6, 0x864D8 sends over the SCI), and the test mode's "OUTPUT ON
(1KHz SINE) TO AS1&AS2 ... DIG&OPT" (0x9A7F2) routes a sine through 0x9BB52.  DIG&OPT is always offered as a sampling source; the
"No DIG&OPT signal" check reads the lock byte 0x015BD8A8, which follows bit 0 of the SPF's register 2 (0x880002) at 0x17122A, and the
source is switched by bits 10 / 11 of the SPF's register 4 (0x170EB8).  Not modelled: the digital inputs (recording from DIG&OPT gives
silence, as the A/D input does).

**A5000 [V, measured; incomplete].** Voices that the A5000 puts on the slave chip leave by its serial outputs: StereoOut on slave
MELO 10/11 (the master mixes them into the DAC pair), AsgnOut L&R on 12/13, AsgnOut 1&2 on 14/15 (the master passes them on to its
MELO 8/9), AsgnOut 5&6 on 8/9, DIG&OPT on the slave's own DAC pair, AsgnOut 3&4 nowhere.  The master passes on only AsgnOut 1&2, so
on the A5000 the board gets AS1/AS2 from those voices and nothing else so far; how the A5000 wires its slave chip to the board (and
what AsgnOut L&R is on it) is not known.

**Followed up (m44) [V, measured].** A program of "sine wave" (SysEx: Output 1 set, then linked into program 001; MIDI notes, which
take turns on the two chips on the A5000), the mixer routes dumped (A4K_MEGDUMP) and both chips' DAC pairs logged (A4K_MELO_LOG,
A4K_SLAVE_LEVEL now print the second pair):

* **The level.**  The master sends a voice on AsgnOut 1&2 into its MEG (route bit 10: inputs m24/m25), which returns it on m24/m25 ->
  MELO 8/9 four times as loud.  AsgnOut 3&4, 5&6 and DIG&OPT go straight from the mixer to MELO 10-15 (bits 5, 6, 7).  So AS1/AS2 are
  MELO >> 8 and the others MELO >> 6: every assignable output now has StereoOut's level (4032 against 4090 on the main pair).
* **AsgnOut L&R** (bit 15: MEG m2e/m2f) comes out of the chip's second DAC pair, m32/m33 (17374, the first pair's scale): the main
  board's ASSIGNABLE OUT L/R jacks.  It was there all along; nothing read it.  Now it is (Board::kAuxChannels 8, 9; without
  set_aux_out it is mixed into the main pair, so a sample sent there is heard).
* **The A5000's slave chip.**  Its MELO pairs carry its StereoOut (10/11), AsgnOut L&R (12/13) and AsgnOut 1&2 (14/15) to the
  master's MELI, which the master routes into its MEG with its own buses (MELI 10/11 -> m20/21, 12/13 -> m2e/2f, 14/15 -> m24/25; also
  2-7 -> m28-m2d).  Its AsgnOut 3&4, 5&6 and DIG&OPT go into its own MEG (bits 15, 10, 8) and come out on its second DAC pair (64508),
  its MELO 8/9 (1032160) and its first DAC pair (64508), all four times as loud as the master's direct outputs; the master takes none
  of them (MELI 8/9 unrouted).  Those are the board's: AS3/AS4 += slave DAC 2/3 >> 4, AS5/AS6 += slave MELO 8/9 >> 8, DIGITAL +=
  slave DAC 0/1 >> 4 (src/aieb1.cpp).  Before, every second note on those outputs was lost on the A5000.  [?: the real A5000's wiring
  behind this; the levels are measured, the sum is the emulation's.]
* **Timing.**  The second DAC pair and the MELO outputs go through the same effect-change mute as the main pair (swp30 `dac()`,
  `melo_out()`), so every output is muted alike (no delay since m45: section 32).  The board's outputs and AsgnOut L&R are AC-coupled
  like the main pair.

## 31. Crackles and pops on program changes, a third time (2026-11-18)

Recorded with the boot tool (the Guitar/Bass CD's first volume, Ba11 Finger: 6 programs; MIDI program changes with no note, under a held
note, and between notes; `after Mhex (sent at T s of sound)` gives each step's time) and traced with WTRACE at the samples found:

* **Thumps with no note playing [V].**  Every program change gave 3-6 dips of -42 dBFS, 17 ms long, each followed by the high-pass
  filter's overshoot: the effect-change mute (section 24) faded the whole output to 0 and back, and the chip's output rests at a
  constant offset (+312), so the mute was a DC step each way.  The mute now fades about the resting level (followed slowly while nothing
  is muted): the program changes are silent (largest sample 1 LSB, against 275).
* **Two samples missing under a held note [V].**  On an effect change the firmware clears the mixer routes of the MEG's outputs
  (inputs 0x48-0x51, slots 0x3B-0x3D) and writes the new ones one or two samples later; the note, which goes through the insertion
  effect, dropped out for those samples.  A cleared route word now takes effect 8 samples late unless a new route comes first.
* **A note cut off [V].**  Tens of ms before it mutes the outputs (sy52), the firmware zeroes the old effect's constants (ch 0x17,
  constants 2-5): the sound through them stopped at once.  A constant set to 0 now gets there over 64 samples.
* **Steps of -43 dBFS some 500 samples after an effect change, and a full-scale one [V].**  The firmware enables a delay-memory region,
  clears it (0x80F) and turns it off again about 1300 samples later; the new effect settling meanwhile put out a step.  The outputs are now
  also muted from the clear until the firmware turns the region off (at most 4096 samples).  The hold's own re-enabling of the regions
  must not end that window (only the firmware's write to 0x80E does).

Measured on the same script (8 program changes under and between notes, 65-120 s): the worst click-to-level ratio went from 0.99
(a 1706 step at 1624) to 0.72 (a sample's own attack); A5000 from 0.96 (2236) to 0.58.  The program changes with no note: 275 -> 1 LSB.

**Fast stretches in the hosts.**  While the machine runs ahead (loading, and in the plug-in each of the editor's jobs), the sound
stopped and started at once, and the plug-in's audio thread also lost blocks outright when the keeper held the engine; coming back, the
effects DSP (off meanwhile) restarted with a jump.  Now the sound fades out from its last sample (5 ms), the chip's outputs count as
muted while the effects are off (so it fades back in with the mute's ramp), the plug-in stays quiet 60 ms after the last such block (an
editor job is several stretches) and fades in from where the sound starts again; build/aseries does the same.  The plug-in under Wine,
AUDITION held while the editor reads the sampler's memory: largest second difference 3883 in m41, 78-168 now (a 369 Hz sine at -18
dBFS has 6-12).

## 32. MIDI-to-audio timing, and the mute without a delay (2026-11-18)

Measured with `L:N` in build/aseries_boot's script (N note-ons at random times to 0.1 ms; the bytes' arrival, the voice's start and the
first sample past 1 % of the note's peak) and `ASERIES_LATENCY=N` in the plug-in's test host (notes at random samples of their blocks),
a program of "sine wave" (SysEx: linked into program 001).

**The sampler.**  The bytes are in 0.7 ms after the note-on is sent (3 bytes at 31,250 baud), the voice starts at 1.0 ms (the A5000's
slave chip: 1.3 ms; the two take turns), the sound at the same time.  m42-m44 added an 8.7 ms delay on top (9.7 ms in all): the outputs
ran 384 samples late so that the effect-change mute (section 24) could fade out *before* the firmware's hold.  The real sampler has no
such delay, so it is gone.  Now 0.99 ms (A4000, spread 0.04 ms), 0.98 / 1.27 ms (A5000, by chip).

**The mute without it [V].**  The firmware's holds (sy52 = 0x7f) are short: 35 samples is typical, 3-4 for each program change, each
followed by a delay-memory clear.  The mute now starts at the hold and fades out over 128 samples (2.9 ms), and the firmware's effect
writes (the MEG's constants, offsets, program, map, LFO commit, the delay memory, and the mixer slots of the MEG outputs and MELI)
wait until it is silent, then go in, in order: what fades out is the old effect, whole; the new one starts in silence and fades in over
384 samples once the hold, the clear and the waiting writes are all done.  A read of a register with writes waiting sees them (0x80E,
which the firmware reads back, from the queue; anything else lets the writes in at once - none seen).  The delay memory goes off when
the fade-out is done (section 24's echo).  The Guitar/Bass CD's program-change script (section 31, 65-120 s): the same as m44 with its
delay - worst ratio 0.81 / 0.81 (a 162 step at level 179), largest second difference 343 / 343 (A5000 335 / 335).

**The plug-in.**  It fed a block's MIDI to the machine at the block's start and ran the machine in 1 ms slices: a note sounded a fixed
time after its *block's* start (11.15 ms at 480 samples with the delay; 2.4 ms after), so up to a block late or early (at 1024 samples
the median note was early).  Now each event goes in when the machine has rendered up to the event's sample, and the machine renders what
the block needs and no more: 1.05 ms from the event at 64, 480, 512 and 1024 samples (spread p95-p5 0.02-0.12 ms, max-min about 0.5
ms: one note of 60).  Real time (A5000, 256): 1.02-1.31 ms.

**build/aseries** (not measured here, no audio device): MIDI is taken once per 6 ms slice, and the sound waits in the output queue for
about the `--audio-latency` setting (default 80 ms: half in the ring, half in the device), so a note sounds about that plus 1 ms after it
arrives, give or take 3 ms.

## 33. Floppy swaps from the host; the folder drive's size (2026-11-18)

**A floppy swapped for another stayed on the DISK pages [V].**  Reported: with a floppy in, picking another in the file browser left
DISK showing the first.  Traced with `FD:image` / `EJECT` (new boot-tool script steps) and A4K_FDC / A4K_TRACEPC:

* While a floppy is mounted, the firmware polls the drive every 1.5 s (0x14D36A -> 0x1501A4 -> the driver's status check at
  0x18C756: ST3, seek 1, recalibrate, ST3 again).  The check gives 0xA905 (no disk) when the change latch stays set after the steps,
  0xA900 (changed) when it was set and the steps cleared it.  On 0xA905 the poll unmounts the floppy and drops its volume list; on 0xA900
  it re-reads the disk's ID (0x18CAC4), calls 0x14EBAA ("FDDRV:") and keeps the volume list - no sector is read.  The poll runs only
  while a floppy is mounted (0x14EAE8); an empty drive is not looked at until a DISK page asks for the floppy.
* The hosts swapped floppies at once (eject and insert in the same instant): the poll saw "changed", so the old floppy's volumes stayed
  on PgmLoad (and stayed there after leaving DISK and coming back).  On the sampler a swap leaves the drive empty for a moment.
* Now `Board::insert_disk` does that: with a floppy in (or one taken out less than 1.6 s before), the old one comes out and the new one
  goes in once the poll has found the drive empty (three empty ST3 reads) or after 1.6 s of machine time.  And because nothing looks
  at the drive then, a floppy put in while the sampler is in DISK mode (the DISK key's LED) is followed by a press of DISK (150 ms), as
  one would press it: the page reads the new floppy.  PhatBeats -> CrystalSynth -> VL-1 in DISK-PgmLoad: each one listed; a swap in PLAY
  mode: the new one on entering DISK.  (Pressing DISK on a DISK page moves its cursor one field, as on the sampler.)

**The folder drive's size.**  A folder drive was its files and 256 MB to spare (128 MB at least); now a size can be chosen: Auto (as
before), 128 MB, 256 MB, 512 MB, 1 GB, 2 GB (2047 MB, FAT16's limit), grown past the choice when the files need it (their size and
16 MB).  The plug-in's Settings (Folders: Size, with Apply folders and restart), build/aseries `--scsi-size MB`, `scsi_mb` in its
settings file and the page's Setup (SCSI drive size: the drive is made again at once).  The drive is held in memory, so it takes that
much RAM.  FAT16 volumes of each size check out (4-64 sectors a cluster).  **The A4000's Format [V]:** on a blank 2047 MB disk it made
one partition of 1 GB (Logical or Physical, NumberOfPartitions 1: 1023 MB free), which the write-back reads; how to make more
partitions from the panel was not found in a scripted run.

## 34. The plug-in's disks: INTERNAL, one file browser, nothing temporary (2026-11-19)

Reported: the FLOPPY view listed no zips; saves to "the SCSI drive" were gone after reloading the plug-in.  What there was (m46):

* The browser had three views, each with its own folder and its own idea of a file: FLOPPY (floppy-image names only, so no zip), DRIVE /
  CD (one image, hard disk on SCSI 0 or CD on 4, one at a time) and FOLDER (zips and loose files: a made floppy, or a FAT16 volume on
  SCSI 5 held in memory).
* Where a save went: a hard-disk image kept the A4000's writes only with "write back" ticked; the FOLDER view's SCSI 5 volume and the
  editor's transfer disk were memory only; the folder drive kept files only, so a disk the A4000 had just formatted (no volume on it
  yet) wrote nothing back and came back as a FAT disk, unformatted [V: an empty formatted disk's write-back writes no file].
* A floppy swap wrote the old floppy's changes into the new floppy's file: `insert_floppy` set the new file before the queued
  write-back of the old one ran (it read the file from the shared state).

Now (m47):

* **INTERNAL**: SCSI 1, always there, a file in the settings folder made in the A4000's format (`SfsVolume::format`, one partition
  "INTERNAL", 256 MB or the New disk size, at most 1 GB) the first time the sampler starts.  [V] The A4000 lists it (EMULATED HARD DIS,
  id 1), mounts it (INTERNAL, 261684 KB free), and Command Save All writes "New Volume" with its samples, banks and program 001, which
  the SFS reader reads back.  The n-th instance open at once has `INTERNAL n` (an inter-process lock per number and a set per
  process); a project keeps its number (`internal` in its state) and takes it again when it is free.  Back up: a copy into the library
  folder (taken again if the A4000 wrote meanwhile); New INTERNAL: backed up, then made again.
* Every hard disk keeps the A4000's writes in its file at once (written and flushed per command); "write back" is for floppy images.
* **FILES / DRIVES** (one library folder; before m47 the browse, image or floppy folder becomes it): a zip or other file becomes a
  floppy whose changes go to `NAME.img` beside it, or a hard-disk image `NAME.hds` beside it on SCSI 0 when its files do not fit a
  floppy (1 sector a cluster, 224 root entries, 2847 data sectors: from the zip's directory, before anything is read); once made, the
  zip loads from that file.  The footer says which before SELECT.  [V under Wine] BigSet.zip (3 MB) -> HARD DISK, BigSet.hds made and on
  SCSI 0; CrystalSynth.zip -> FLOPPY (saves: CrystalSynth.img); Demo CD.iso -> CD-ROM, SCSI 4 beside the hard disk; Back up INTERNAL ->
  `INTERNAL 2026-11-19 0905.hds` in the library.
* The editor's transfer disk is on the bus for its import only (unmounted by a key script after, then taken off).
* The folder drive keeps the A4000's format: an SFS write-back puts `A4000 DISK.txt` in the folder, and a folder with it is built as
  an SFS disk again (`tests/folder_disk_test.cpp`).
* The floppy's file goes with the floppy to the thread running the machine (`Engine::floppy_target`), so a swap writes the old
  floppy's changes into the old file.


## 35. The server's disks as the plug-in's; the Settings window's own size (2026-11-19)

`build/aseries` and the page now do what section 34 describes for the plug-in:

* The zip handling (the zip directory, inflate, the FAT12 floppy / FAT16 volume, the floppy-or-hard-disk plan) moved from
  `plugin/source/Media.cpp` into `src/made_disk.{hpp,cpp}`, shared by both; `tests/made_disk_test.cpp` checks a zip with YAMAHA.SYM
  (its label, a deflated and a stored entry, a file outside the volume left out) and the plan for a file too big for a floppy.  [V] The
  inflate gives the same bytes as Python's zlib for the 61 entries of the test zips.
* INTERNAL on SCSI 1, next to the settings file (`INTERNAL.hds`, `INTERNAL n.hds` while another emulator holds the first: a `flock`
  on `NAME.lock`, an exclusive `CreateFileW` on Windows).  `--scsi 1 IMG` replaces it for the run.
* One library folder (Setup; the old image and floppy folders become it).  New commands: `lib-list REL` -> `lib {root, rel, items}`
  (each file with its tag FD / ZIP / CD / HD / WAV / AIF / FILE, size, whether it is in, and what SELECT makes of it), `lib-open REL`
  -> `lib-note TEXT` and `lib-changed` + `drives` to every page, `drives`, `drive-act eject|out0|out4|backup|new-internal|wb|info`.
  [V, a WebSocket client and the page in Chromium] CrystalSynth.zip -> FLOPPY (saves: CrystalSynth.img); BigSet.zip -> BigSet.hds
  made and on SCSI 0; Demo CD.iso on SCSI 4 beside it; Back up -> `INTERNAL 2026-11-19 1207.hds` in the library; New INTERNAL ->
  backed up, then a new empty 256 MB INTERNAL; a second server at once got `INTERNAL 2.hds`.
* Every hard-disk image keeps the A4000's writes at once (`--scsi-writeback` is no longer needed); write-back is for floppy images
  from the library; a floppy made from a zip always keeps its saves in `NAME.img`.
* The page (aseries_ui-m48) shows FILES / DRIVES when connected (`ASeries.lib`, events "lib"), its own three views otherwise.
* The editor's transfer disk: the highest free id of 6, 5, 3, 2 (the plug-in too).  The Import page takes the last mounted drive,
  so with 5 first a folder drive on 6 (or the CD on 4 with the disk on 3) was imported from instead.  After the import the disk is
  unmounted (a key script) and taken off the bus.  Left: a folder drive on 6 still comes after a transfer disk on 5.

The plug-in's Settings window has its own Size (75-300 %, like the editor's), kept in the project (`set_size`); dragging its corner
sets the size from the new width, and its height is no longer held to the panel's.

## 36. The plug-in's panel borderless; the editor more compact (2026-11-19)

* The panel artwork's viewBox was the page's (105.58 158.5 560.15 119.52): a 2.4-2.8 unit transparent margin, filled with the
  window's grey, and a dark 0.5-unit outline (`path36`) around a plate with rounded (rx 1.5) corners.  It is now the plate itself,
  `108.42 161.36 554.93 114.27`, the outline is not drawn and the plate's corners are square, in `panel*.svg` and the pot SVGs
  (whose viewBox must match, `PanelView` places them by it) and in `tools/capture_plugin_art.js` for the next capture.  [V under Wine]
  1400 x 288, no pixel of the window outside the plate; every edge pixel of both artworks renders opaque.
* The editor: margins 6 (left, right, top; were 32 and 28), the column gap 18 (28) and the gaps between its parts about halved.

## 37. The plug-ins and their workflow, as RS7007's (2026-11-19)

* Formats per platform as RS7007: Windows VST3 + CLAP (clang + MinGW-w64, cross-built), Linux VST3 + CLAP (clang, lld, LLVM ar;
  libstdc++ / libgcc linked in), macOS AU + VST3 + CLAP (Xcode, universal arm64 + x86_64, macOS 11+).  CLAP is free-audio's
  clap-juce-extensions at RS7007's commit (CLAP 1.2.7), id `io.github.sneak-thief.a-series`; AU type `aumu`, codes `A5k5 A5k5`.
* `.github/workflows/plugins.yml`: the three platforms on demand (Actions tab) or on a `v*` tag (the version from the tag, the zips
  attached to its release, a draft made if needed); `scripts/package_plugins.sh` packs each with `plugin/dist/` (README per
  platform + a common part, SOURCE, licences) and the CLAP licences from the fetched wrapper.  No firmware anywhere.
* The settings folder: the EEPROMs and INTERNAL were in JUCE's `userApplicationDataDirectory`/A-Series and the settings file where
  `PropertiesFile` puts it - the same folder on Windows only (Linux `~/.config/A-Series` vs `~/A-Series`, macOS `~/Library/A-Series`
  vs `~/Library/Application Support/A-Series`).  Both are now the settings file's folder.
* macOS: the arm64 JIT helper (`a64asm.cpp`, guarded by `__aarch64__`) is compiled whenever arm64 is among the architectures.
* [V, Linux build here] `aseries_clap_host` (from RS7007's, 6 outputs): entry, factory, descriptor (instrument, sampler, stereo),
  note ports with MIDI, six stereo outputs with the main first, the X11 editor 1400 x 288 embedded, activate / process, the state
  saved and loaded into a second instance.  The Linux VST3 boots the A4000 (its LCD on PLAY, program 001 with its samples).  The
  Windows CLAP exports `clap_entry` and imports system DLLs only.  `package_plugins.sh` makes the Linux and Windows zips with
  every licence; the Linux binaries need glibc 2.38.  Not verified here: the macOS job (no Mac).
* [V] The test hosts' default notes stay silent on Linux and Windows alike (and in `aseries_boot` with the same firmware and
  EEPROM: the bytes arrive, no voice starts), so that is the test machine's state, not a platform difference.
