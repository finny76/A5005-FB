Changes to the files taken from S-MU2000 (https://github.com/tarboh/S-MU2000, BSD-3-Clause, see LICENSE and NOTICE.txt there):

* `src/compat/mamecompat.h`: `debugger_instruction_hook` also calls `smu2000::g_pc_hook(pc)` when it is set (declared next to `g_pc_hash`).
* `src/compat/compat.cpp`: defines `g_pc_hook`.
* `src/mame/cpu/sh.h`: `u32 gpr(int i) const`, a register read for the harness.

* `sh7042.h`: `raise_internal_interrupt(int vector)` (public), so the board can raise the DMAC end-of-transfer interrupt after it moves floppy data (S-MU2000's DMAC keeps registers only).
* `sh.h`: `set_pc()` / `set_gpr()`, used by the PC hook to return early from the firmware's console putc (0x1705F0) so its debug console works without a serial model.

The SWP30B (`src/mame/sound/swp30.cpp`, `swp30.h`, `swp30_jit.cpp`, `src/dsp/fx_native.h`) is RS7007's copy of S-MU2000's core, with
RS7007's RS7000 (SWP30B) calibrations, not upstream's.  On top of it:

* `src/compat/mamecompat.h`: RS7007's overlay `keep` mask (`set_overlay(base, from, units, keep)`; unused by the A4000 board so far).
* `swp30.h` / `swp30.cpp`, marked "A4000 patch": `set_a4000_wave_port(true)` switches the wave-memory port to the A4000 firmware's protocol
  (0x21C = 0x4000 write / 0x8000 read of consecutive words, 0x21E = 0x8000 when read data is ready and 0 when the write queue is empty) and
  makes 0x30F a running sample counter (cleared by writing 0x8000 to 0x30E, counting while 0x30E bits 0-4 are set) that the firmware's
  delay routine waits on.  Off by default, so the MU2000 / RS7000 behaviour is unchanged.
* `swp30.h` / `swp30.cpp`, "A4000 patch", also only with the A4000 wave port: while sy52 (0xA4E) = 0x7f (the firmware rewrites an
  effect) the outputs are muted, with a raised-cosine fade of 384 samples each way made possible by running the outputs 384 samples
  (8.7 ms) late, and every delay-memory region is off (as if 0x80E had all its bits set); a MEG instruction whose code changes starts
  with its destination registers (m, r, t) cleared; a voice's envelope attenuation rises by at most 0x20 a sample (the fastest
  release, -40 dB in 5 ms instead of 1 ms); a mixer level turned down fades down by 2 steps a sample (docs/FINDINGS.md 20, 24);
  start bit 31 makes the low 24 bits the loop start: a voice wraps back by loop - start (the loop register being the loop's end) and
  a key-on with it set starts at the address (docs/FINDINGS.md 28).
* `src/mame/cpu/sh_sci.cpp` / `sh_sci.h`, "A4000 patch": `set_speed(factor)` divides the bit clock (the editor's fast MIDI; 1 = as
  programmed, the default).
* `swp30.h` / `swp30.cpp`, "A4000 patch": `set_a4000_meg_off(on)` skips the MEG (the effects DSP) for each sample while the host runs the
  machine ahead and drops its sound (fast disk loading); the outputs count as muted meanwhile, so the sound fades back in.
* `swp30.h` / `swp30.cpp`, "A4000 patch" (program changes, docs/FINDINGS.md 31): the mute fades about the output's resting level, not 0;
  a cleared mixer route word takes effect 8 samples late unless a new route comes first; a MEG constant set to 0 gets there over 64
  samples; the outputs are also muted while the firmware clears a delay-memory region (until it turns the region off, at most 4096
  samples).
* `swp30.h` / `swp30.cpp`, "A4000 patch" (outputs, docs/FINDINGS.md 30, 32): the mute fades out over 128 samples from the moment it
  starts and in over 384 once it ends, with no delay (m42-m44 ran the outputs 384 samples late); the effect writes (`a4000_effect_reg`)
  wait in a queue until it is silent (`a4000_flush`).  The second DAC pair and the 16 MELO outputs are muted with the first; `dac(i)`
  and `melo_out(i)` read them (`melo()` is unmuted, for the A5000's MELI).  `A4K_MUTE_LOG=1` prints the mute's edges.
* `src/mame/cpu/sh.h`: `u32 sr() const` (the interrupt mask, for skipping the kernel's idle loop).
* `src/compat/mamecompat.h` / `compat.cpp`: `g_pc_hook_filter`, a bitmap of the 16-byte lines whose instructions call `g_pc_hook`
  (nullptr: every instruction, as before).
* `src/mame/cpu/sh.h` / `sh2.cpp`: per-CPU `set_pc_hook(fn, ctx, filter)` / `set_pc_hook_filter(filter)` so multiple `a4000::Board`
  instances (and master/slave CPUs) invoke their own hooks without sharing process-global pointers.
* `src/state.h`: `state_io::fail(const char *)` and `position()` made public; explicit `v(bool &)` prevents invalid-bool UB; bounded tag copy.
* `src/compat/mamecompat.h`: `running_machine::state_sync()` calls `s.fail(...)` on timer-count mismatch.
* `swp30.cpp`, "A4000 patch": zero-initializes POD block/MEG storage padding; flushes subnormals in `m_a4000_dc`; guards `read_8c`
  against DPCM position wraparound; `swp30_device::state()` validates `m_reverb_ram` size, POD bool/range/index invariants
  (`streaming`, `envelope`, `lfo`, `meg_state`, `m_meg_ix2_act`), resets cached MEG idle/JIT generations, clears transient
  `m_a4000_meg_off` on load, and (for `version >= 18`) serializes `m_meg_flag_hist` plus validated staged A4000 mute, DC,
  ramp, route-delay and effect-queue fields.
* `src/mame/cpu/sh.cpp`, `sh2.cpp`, `sh_adc.cpp`, `sh_cmt.cpp`, `sh_mtu.cpp`, `sh_sci.cpp`: zero-initializes `m_sh2_state_storage`
  padding, flushes the SH-2 JIT on load, computes CMT counter catch-up in O(1), serializes `sh_sci_device::m_speed` for
  `version >= 18`, and validates CPU/IRQ/ADC/MTU/SCI state and active event-timestamp lag invariants on load.
