// The editor under the A-Series panel: a program's samples and sample banks on a keyboard map (keys across, velocity up), every sample
// parameter, samples dragged from the library or WAV / AIFF files dragged from the computer into a program.
//
// It talks to the firmware the way Yamaha's own A5000 editor does, with the A4000/A5000 SysEx (docs/FINDINGS.md 21):
//   bulk dump requests (object list "OL", program "PG", sample bank "SB", sample "SP") to read,
//   parameter changes (object select + object edit) to edit, object link changes to put samples into programs or take them out,
//   WAV / AIFF files come in through an emulated SCSI disk and the firmware's own import (DISK, Import), driven by a key script
//   (docs/FINDINGS.md 22): a 16-bit WAV per file, 8.3 names, so a sample is named after the first 8 letters of its file.
// build/aseries runs MIDI port A 8 times faster while the editor talks to it ("ed-mode 1"), turns Bulk Protect off meanwhile and confirms
// the firmware's "MIDI Bulk was received." box.  Messages: page -> emulator ed-mode 0|1, ed-midi HEX.., ed-free-id, ed-keys STEPS,
// a disk upload (scsi ...); emulator -> page eo HEX.. (MIDI OUT), eq N (MIDI IN bytes still queued), eok, ed-state, ed-free-id ID,
// scsi-in ID NAME, ed-keys-done [fail WHAT].
(function () {
  "use strict";
  const L = window.ASeriesEditorLink;
  if (!L) return;

  // ================= the protocol =================
  const enc = (s, n) => { const b = new Uint8Array(n).fill(32); for (let i = 0; i < Math.min(n, s.length); i++) b[i] = s.charCodeAt(i) & 0x7f; return b; };
  const dec = (b) => { let s = ""; for (const v of b) s += v ? String.fromCharCode(v) : " "; return s; };
  const trimName = (s) => s.replace(/[\s\0]+$/, "");
  const hex = (bytes) => Array.from(bytes, (v) => (v < 16 ? "0" : "") + v.toString(16)).join(" ");
  const s8 = (v) => (v > 127 ? v - 256 : v);
  let model = "0474";                                   // "0475" on the A5000 (from the identity reply)

  let inBuf = [];
  const waiters = [];
  function onMidi(bytes) {
    for (const v of bytes) {
      if (v === 0xF0) inBuf = [v];
      else if (inBuf.length) { inBuf.push(v); if (v === 0xF7) { const m = inBuf; inBuf = []; dispatch(Uint8Array.from(m)); } }
    }
  }
  function dispatch(m) {
    for (let i = 0; i < waiters.length; i++) if (waiters[i].match(m)) { const w = waiters.splice(i, 1)[0]; clearTimeout(w.timer); w.resolve(m); return; }
  }
  const waitFor = (match, ms) => new Promise((resolve, reject) => {
    const w = { match, resolve, timer: setTimeout(() => { const k = waiters.indexOf(w); if (k >= 0) waiters.splice(k, 1); reject(new Error("no reply")); }, ms) };
    waiters.push(w);
  });

  // a bulk dump: F0 43 0n 7A {count(2) body count-bytes checksum}* F7; the first body starts "LM  0474xx" + name(16), the rest nibbles
  function parseBulk(m) {
    let i = 4, kind = null, name = null; const nib = [];
    while (i < m.length - 1) {
      const cnt = (m[i] << 7) | m[i + 1], body = m.subarray(i + 2, i + 2 + cnt);
      if (kind === null) { kind = dec(body.subarray(8, 10)); name = dec(body.subarray(10, 26)); for (let k = 26; k < body.length; k++) nib.push(body[k]); }
      else for (const v of body) nib.push(v);
      i += 3 + cnt;
    }
    const d = new Uint8Array(nib.length >> 1);
    for (let k = 0; k < d.length; k++) d[k] = (nib[2 * k] << 4) | nib[2 * k + 1];
    return { kind, name, data: d };
  }
  const isBulk = (kind, name) => (m) => m[1] === 0x43 && m[3] === 0x7A && dec(m.subarray(14, 16)) === kind && trimName(dec(m.subarray(16, 32))) === trimName(name);
  const objSelect = (name, type) => [0xF0, 0x43, 0x10, 0x58, 0x00, ...enc(name, 16), type, 0xF7];
  function objEdit(p, value, size) {
    const P = p.concat([0, 0, 0, 0, 0, 0]).slice(0, 6), data = [];
    for (let k = size - 1; k >= 0; k--) { const b = (value >>> (8 * k)) & 255; data.push(b >> 4, b & 15); }
    return [0xF0, 0x43, 0x10, 0x58, 0x01, ...P, ...data, 0xF7];
  }
  const objLink = (upper, ut, lower, lt, on) => [0xF0, 0x43, 0x10, 0x58, 0x04, ...enc(upper, 16), ut, ...enc(lower, 16), lt, on ? 1 : 0, 0xF7];

  // transfers, one after the other; MIDI port A goes fast while any is under way and back to 31,250 baud 2 s after the last
  let chain = Promise.resolve(), busy = 0, offTimer = 0, edOn = false, queued = 0;
  const midi = (bytes) => { for (let k = 0; k < bytes.length; k += 24000) L.send("ed-midi " + hex(bytes.slice(k, k + 24000))); };
  function job(fn) {
    busy++; clearTimeout(offTimer);
    const run = chain.then(async () => { if (!edOn) { L.send("ed-mode 1"); edOn = true; await sleep(60); } return fn(); });
    chain = run.catch(() => {}).then(() => { if (--busy === 0) offTimer = setTimeout(() => { L.send("ed-mode 0"); edOn = false; }, 2000); });
    return run;
  }
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  let queueWake = null;
  const queueEmpty = (ms) => new Promise((resolve) => { const t = setTimeout(() => { queueWake = null; resolve(); }, ms); queueWake = () => { clearTimeout(t); queueWake = null; resolve(); }; });
  L.on = (cmd, arg) => {
    if (window.A4KED_DEBUG) console.log("ed<", cmd, cmd === "eo" ? arg.length / 3 + " bytes " + arg.slice(0, 60) : arg);
    if (cmd === "eo") onMidi(arg.split(" ").map((h) => parseInt(h, 16)));
    else if (cmd === "eq") { queued = +arg; if (queued === 0 && queueWake) queueWake(); }
    else if (cmd === "ed-state") edOn = arg[0] === "1";
    else if (pending[cmd]) pending[cmd](arg);
    else if (cmd === "open") { edOn = false; if (ui) ui.status("Connected. Read the sampler's memory to start.", false); }
  };

  async function requestBulk(kind, name, tries = 2) {
    for (let t = 0; t < tries; t++) {
      const w = waitFor(isBulk(kind, name), kind === "OL" ? 6000 : 2500);
      midi([0xF0, 0x43, 0x20, 0x7A, ...enc("LM  " + model + kind, 10), ...enc(name, 16), 0xF7]);
      try { return parseBulk(await w).data; } catch (e) { if (t === tries - 1) throw new Error("the sampler did not send " + kind + " " + trimName(name)); }
    }
  }
  async function identify() {
    const w = waitFor((m) => m[1] === 0x7E && m[3] === 0x06 && m[4] === 0x02, 1500);
    midi([0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7]);
    try { const m = await w; model = ((m[8] | (m[9] << 7)) === 0x1DB) ? "0475" : "0474"; } catch (e) { model = L.model && L.model() === "A5000" ? "0475" : "0474"; }
  }

  // ================= the parameters =================
  // [P2, label, offset in the 224-byte sample parameter block, type, min, max, group, sub-indices (P3 values / offsets) | bit]
  const T = { UC: 1, SC: 1, US: 2, UL: 4 };
  const P = (p2, label, off, type, min, max, group, extra) => Object.assign({ p2, label, off, type, min, max, group }, extra || {});
  const SAMPLE = [
    P(10, "Key high", 58, "UC", 0, 127, "Mapping", { note: 1 }), P(11, "Key low", 59, "SC", 0, 127, "Mapping", { note: 1 }),
    P(37, "Velocity high", 114, "UC", 0, 127, "Mapping"), P(38, "Velocity low", 115, "UC", 0, 127, "Mapping"),
    P(6, "Original key", 46, "UC", 0, 127, "Mapping", { note: 1, both: 47 }), P(3, "MIDI receive channel", 42, "UC", 0, 32, "Mapping"),
    P(44, "Key cross-fade", 41, "UC", 0, 1, "Mapping", { bit: 2 }), P(46, "Velocity x-fade low", 213, "UC", 0, 127, "Mapping"),
    P(47, "Velocity x-fade high", 212, "UC", 0, 127, "Mapping"), P(48, "Alternate group", 121, "UC", 0, 16, "Mapping"),
    P(43, "Mono", 41, "UC", 0, 1, "Mapping", { bit: 1 }),
    P(9, "Coarse tune", 45, "SC", -127, 127, "Pitch"), P(8, "Fine tune", 52, "SC", -63, 63, "Pitch", { both: 53 }),
    P(7, "Sampling rate", 48, "US", 1, 65535, "Pitch", { both: 50 }), P(28, "Fixed pitch", 41, "UC", 0, 1, "Pitch", { bit: 4 }),
    P(29, "Detune", 106, "SC", -7, 7, "Pitch"), P(30, "Dephase", 107, "SC", -63, 63, "Pitch"), P(31, "Expand width", 108, "SC", -63, 63, "Pitch"),
    P(32, "Random pitch", 109, "UC", 0, 63, "Pitch"), P(4, "Pitch bend type", 43, "UC", 0, 13, "Pitch"), P(5, "Pitch bend range", 44, "UC", 0, 24, "Pitch"),
    P(42, "Portamento type", 218, "UC", 0, 5, "Pitch"), P(87, "Portamento rate", 219, "UC", 1, 127, "Pitch"), P(88, "Portamento time", 220, "UC", 1, 127, "Pitch"),
    P(59, "PEG attack rate", 137, "UC", 0, 127, "Pitch", { sub: 0 }), P(59, "PEG decay rate", 138, "UC", 0, 127, "Pitch", { sub: 1 }),
    P(59, "PEG release rate", 139, "UC", 0, 127, "Pitch", { sub: 2 }), P(60, "PEG initial level", 140, "SC", -127, 127, "Pitch", { sub: 0 }),
    P(60, "PEG attack level", 141, "SC", -127, 127, "Pitch", { sub: 1 }), P(60, "PEG sustain level", 142, "SC", -127, 127, "Pitch", { sub: 2 }),
    P(60, "PEG release level", 143, "SC", -127, 127, "Pitch", { sub: 3 }), P(64, "PEG range", 147, "SC", -63, 63, "Pitch"),
    P(61, "PEG rate key scaling", 144, "SC", -7, 7, "Pitch"), P(62, "PEG rate velocity", 145, "SC", -63, 63, "Pitch"), P(63, "PEG level velocity", 146, "SC", -63, 63, "Pitch"),
    P(21, "Filter type", 97, "UC", 0, 16, "Filter"), P(22, "Cutoff", 98, "UC", 0, 127, "Filter"), P(23, "Resonance / width", 99, "UC", 0, 31, "Filter"),
    P(84, "Filter gain", 169, "SC", -31, 31, "Filter"), P(52, "Cutoff distance", 125, "SC", -63, 63, "Filter"),
    P(26, "Cutoff velocity", 104, "SC", -63, 68, "Filter"), P(27, "Resonance velocity", 105, "SC", -63, 68, "Filter"),
    P(24, "Key scaling point 1", 100, "UC", 0, 127, "Filter", { sub: 0, note: 1 }), P(24, "Key scaling point 2", 101, "UC", 0, 127, "Filter", { sub: 1, note: 1 }),
    P(25, "Key scaling level 1", 102, "SC", -127, 127, "Filter", { sub: 0 }), P(25, "Key scaling level 2", 103, "SC", -127, 127, "Filter", { sub: 1 }),
    P(53, "FEG attack rate", 126, "UC", 0, 127, "Filter", { sub: 0 }), P(53, "FEG decay rate", 127, "UC", 0, 127, "Filter", { sub: 1 }),
    P(53, "FEG release rate", 128, "UC", 0, 127, "Filter", { sub: 2 }), P(54, "FEG initial level", 129, "SC", -127, 127, "Filter", { sub: 0 }),
    P(54, "FEG attack level", 130, "SC", -127, 127, "Filter", { sub: 1 }), P(54, "FEG sustain level", 131, "SC", -127, 127, "Filter", { sub: 2 }),
    P(54, "FEG release level", 132, "SC", -127, 127, "Filter", { sub: 3 }), P(55, "FEG rate key scaling", 133, "SC", -7, 7, "Filter"),
    P(56, "FEG rate velocity", 134, "SC", -63, 63, "Filter"), P(57, "FEG attack level velocity", 135, "SC", -63, 63, "Filter"), P(58, "FEG level velocity", 136, "SC", -63, 63, "Filter"),
    P(85, "EQ type", 41, "UC", 0, 2, "Filter", { bits: 6 }), P(49, "EQ frequency", 122, "UC", 4, 58, "Filter"), P(50, "EQ gain", 123, "SC", 52, 76, "Filter"), P(51, "EQ width", 124, "UC", 10, 120, "Filter"),
    P(33, "Level", 110, "UC", 0, 127, "Amplitude"), P(34, "Pan", 111, "SC", -64, 63, "Amplitude"), P(41, "Velocity sensitivity", 120, "SC", -127, 127, "Amplitude"),
    P(35, "Velocity low limit", 112, "UC", 0, 127, "Amplitude"), P(36, "Velocity offset", 113, "SC", -127, 127, "Amplitude"),
    P(65, "AEG attack rate", 148, "UC", 0, 127, "Amplitude", { sub: 0 }), P(65, "AEG decay rate", 149, "UC", 0, 127, "Amplitude", { sub: 1 }),
    P(66, "AEG sustain level", 153, "UC", 0, 127, "Amplitude", { sub: 2 }), P(65, "AEG release rate", 150, "UC", 0, 127, "Amplitude", { sub: 2 }),
    P(69, "AEG attack mode", 155, "UC", 0, 2, "Amplitude"), P(67, "AEG rate key scaling", 156, "SC", -7, 7, "Amplitude"), P(68, "AEG rate velocity", 157, "SC", -63, 63, "Amplitude"),
    P(39, "Level scaling point 1", 116, "UC", 0, 127, "Amplitude", { sub: 0, note: 1 }), P(39, "Level scaling point 2", 117, "UC", 0, 127, "Amplitude", { sub: 1, note: 1 }),
    P(40, "Level scaling level 1", 118, "UC", 0, 127, "Amplitude", { sub: 0 }), P(40, "Level scaling level 2", 119, "UC", 0, 127, "Amplitude", { sub: 1 }),
    P(70, "LFO wave", 158, "UC", 0, 3, "LFO"), P(71, "LFO speed", 159, "UC", 0, 127, "LFO"), P(72, "LFO delay", 160, "UC", 0, 127, "LFO"),
    P(73, "LFO key sync", 161, "UC", 0, 1, "LFO", { bit: 0 }), P(77, "Pitch depth", 163, "UC", 0, 127, "LFO"), P(76, "Cutoff depth", 162, "UC", 0, 127, "LFO"),
    P(78, "Amplitude depth", 164, "UC", 0, 127, "LFO"), P(74, "Pitch phase invert", 161, "UC", 0, 1, "LFO", { bit: 2 }), P(75, "Cutoff phase invert", 161, "UC", 0, 1, "LFO", { bit: 1 }),
    P(12, "Loop mode", 61, "UC", 0, 5, "Wave"), P(13, "Start", 64, "UL", 0, 16777215, "Wave"), P(15, "End", 180, "UL", 0, 16777215, "Wave"),
    P(16, "Loop start", 80, "UL", 0, 16777215, "Wave"), P(18, "Loop end", 184, "UL", 0, 16777215, "Wave"), P(20, "Loop tempo", 62, "US", 8000, 15999, "Wave"),
    P(19, "Start velocity", 96, "SC", -63, 63, "Wave"),
    P(79, "Output 1", 214, "UC", 0, 12, "Output"), P(80, "Output 1 level", 215, "UC", 0, 127, "Output"), P(81, "Output 2", 216, "UC", 0, 12, "Output"), P(82, "Output 2 level", 217, "UC", 0, 127, "Output"),
  ];
  for (let c = 0; c < 6; c++) {
    SAMPLE.push(P(83, "Control " + (c + 1) + " device", 188 + 4 * c, "UC", 0, 126, "Controls", { sub: c, sub2: 0 }),
      P(83, "Control " + (c + 1) + " function", 189 + 4 * c, "UC", 0, 36, "Controls", { sub: c, sub2: 1 }),
      P(83, "Control " + (c + 1) + " type", 190 + 4 * c, "UC", 0, 3, "Controls", { sub: c, sub2: 2 }),
      P(83, "Control " + (c + 1) + " range", 191 + 4 * c, "SC", -63, 63, "Controls", { sub: c, sub2: 3 }));
  }
  // a program's settings for one assigned sample (bank): offsets in the 56-byte easy edit block, P4 numbers
  const EASY = [
    [3, "Level offset", 22, -127, 127], [4, "Pan offset", 24, -127, 127], [6, "Coarse tune offset", 28, -127, 127], [5, "Fine tune offset", 26, -127, 127],
    [8, "Key limit low", 31, 0, 127, 1], [7, "Key limit high", 30, 0, 127, 1], [9, "Key shift", 32, -127, 127], [11, "Velocity limit low", 34, 0, 127], [10, "Velocity limit high", 33, 0, 127],
    [32, "Velocity sensitivity", 23, -127, 127], [17, "AEG attack offset", 37, -127, 127], [27, "AEG decay offset", 38, -127, 127], [18, "AEG release offset", 39, -127, 127],
    [19, "Cutoff offset", 41, -127, 127], [20, "Resonance offset", 43, -31, 31], [2, "MIDI channel", 21, -1, 32], [16, "Alternate group", 36, -1, 16],
  ].map(([p4, label, off, min, max, note]) => ({ p4, label, off, min, max, note }));

  // effect types (internal number = SysEx value), their names and parameters in the sampler's own order [name, min, max], and
  // the order the sampler lists them in (FINDINGS 23); value tables for showing values
  const FX = {"order":[0,1,2,3,4,7,13,14,34,35,8,9,10,11,12,60,83,84,85,18,19,20,21,61,62,59,16,87,17,15,25,26,63,64,81,82,27,67,22,23,24,72,73,74,65,66,28,86,29,31,36,68,30,32,33,39,5,6,37,38,71,75,76,77,78,79,80,40,46,42,43,44,45,69,70,41,55,56,57,58,47,48,49,50,51,52,53,54,88,89,90,91,92,93,94,95,96],"types":[["Through",[]],["Scratch",[["Input Level",0,127],["Initial Delay",1,4600],["Scratch Speed",1,127],["Scratch Depth",0,127],["Auto Pan Speed",0,127],["Auto Pan Depth",0,127],["EQ Frequency",14,54],["EQ Gain",52,76],["EQ Width",10,120],["HPF Freq",0,52],["Dry/Wet Balance",1,127]]],["AutoSyn",[["Mod Speed",0,127],["Mod Wave Type",0,3],["Mod Depth",0,127],["Mod Depth Ofst R",0,127],["LPF Frequency",34,60],["HPF Frequency",0,52],["Dry Mix Level",0,127],["Delay Time",1,3700],["Delay Time Ofst R",0,884],["Feedback Level",1,127],["FB Level Ofst R",1,127],["Delay Level",0,127],["AM Speed",0,127],["AM Wave",0,3],["AM Depth",0,127],["AM Inverse R",0,1]]],["TechMod",[["Mod Speed",0,127],["Mod Depth",0,127],["Pre Mod HPF Freq",0,52],["Mod Gain",52,76],["Mod LPF Frequency",34,60],["Mod LPF Resonance",10,120],["Mod Mix Balance",1,127],["Delay Time",1,7400],["Delay Time Ofst R",0,884],["Feedback Level",0,127],["FB Level Ofst R",0,127],["Feedback High Damp",1,10],["FB Hi Damp Ofst R",1,19],["Dry/Wet Balance",1,127]]],["NoisDly",[["Dry/Wet Balance",1,127],["Mod Speed",0,127],["Mod Wave Type",0,3],["Mod Depth",0,127],["Delay Time",1,6500],["Feedback Level",1,127],["Mod Mix Balance",1,127],["EQ High Gain",52,76],["HPF Frequency",0,52]]],["FlngPan",[["Dry/Wet Balance",1,127],["Flang&Pan Speed",0,127],["Flanger Depth",0,127],["Flanger Delay",1,1800],["Flanger Feedback",1,127],["FlangPan Delay",1,1800],["FlangPan Feedback",1,127],["HPF Frequency",0,52],["LPF Frequency",34,60],["Delay Time",1,2700],["Delay Feedback",1,127],["Delay Level",0,127],["AM Speed",0,127],["AM Wave",0,3],["AM Depth",0,127],["AM Inverse R",0,1]]],["FlowPan",[["Dry/Wet Balance",1,127],["Delay Time",1,6500],["Delay Time Ofst R",0,884],["Feedback Level",1,127],["FB Level Ofst R",1,127],["Feedback High Damp",1,10],["FB Hi Damp Ofst R",1,19],["Delay Mod Speed",0,127],["Delay Mod Depth",0,127],["Delay Dry/Wet",1,127],["PreDelayPan Speed",0,127],["PreDelayPan Wave",0,1],["PreDelayPan Depth",0,127],["Auto Pan Speed",0,127],["Auto Pan Wave",0,1],["Auto Pan Depth",0,127]]],["NoisAmb",[["Dry/Wet Balance",1,127],["Mod Speed",0,127],["Mod Depth",0,127],["Noise Level",0,127],["LPF Frequency",34,60],["Dry Mix Level",0,127],["Delay Time",1,3700],["Delay Time Ofst R",0,884],["Feedback Level",1,127],["Delay Level",0,127],["AM Speed",0,127],["AM Wave",0,3],["AM Depth",0,127],["AM Inverse R",0,1]]],["LoReso",[["Mod Depth",0,127],["Mod Delay Offset",1,127],["Mod Feedback",0,127],["Resolution",0,7],["Mod Mix Balance",0,127],["Phase Inverse R",0,2],["Dry/Wet Balance",1,127]]],["Noisy",[["Drive",0,127],["Mod Depth",1,10],["Mod Speed",0,127],["Mod Feedback",1,127],["AM Speed",0,127],["AM Depth",0,127],["Mod Mix Balance",1,127],["LPF Frequency",34,60],["LPF Resonance",10,120],["EQ Frequency",14,54],["EQ Gain",52,76],["EQ Width",10,120],["Dry/Wet Balance",1,127]]],["AtkLoFi",[["Sensitive",0,127],["Resolution",0,5],["Peak Frequency",14,54],["LPF Frequency",35,60],["Flanger Speed",0,127],["Flanger LFO Wave",0,3],["Flanger Depth",0,127],["Fln Depth Ofst R",0,127],["Flanger Delay",1,6500],["Fln Delay Ofst R",0,884],["Flanger Feedback",1,127],["Flanger FB Ofst R",1,127],["Flanger FB HiDamp",1,10],["FB HiDamp Ofst R",1,19],["Fln Mix Balance",1,127],["Dry/Wet Balance",1,127]]],["Radio",[["Noise Level",0,127],["Tone",0,127],["Mod LPF Frequency",34,60],["Mod LPF Resonance",10,120],["HPF Frequency",0,52],["LPF Frequency",34,60],["Dry/Wet Balance",1,127]]],["TurnTbl",[["Click Density",0,5],["Click Level",0,127],["Noise Tone",0,6],["Noise Mod Speed",0,127],["Noise Mod Depth",0,127],["Dry Send to Noise",0,127],["Noise LPF Freq",34,60],["Noise LPF Q",10,120],["Noise Level",0,127],["Dry LPF Frequency",34,60],["Dry Level",0,127]]],["Jump",[["Depth",0,127],["Speed",0,127],["Direction",0,1],["Type",0,2],["Jump Wave Type",0,3],["Resolution",0,8],["LPF Frequency",34,60],["HPF Frequency",0,52],["Dry/Wet Balance",1,127]]],["BeatChg",[["BeatChange(Ctrl)",1,127],["Beat Range",0,12],["PitchChange(Ctrl)",1,127],["Pitch Range",0,12],["Accuracy Type",0,8],["EQ Frequency",14,54],["EQ Gain",52,76],["EQ Width",10,120],["Dry/Wet Balance",1,127]]],["VceCncl",[["Low Adjust",0,26],["High Adjust",0,26]]],["3BandEQ",[["EQ Low Frequency",8,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Input Mode",0,1]]],["Enhance",[["HPF Cutoff Freq",28,58],["Drive",0,127],["Mix Level",0,127]]],["AWah+DS",[["LFO Frequency",0,127],["LFO Depth",0,127],["Cutoff Freq Offset",0,127],["Resonance",10,120],["Drive",0,127],["PostDrive EQ Low",52,76],["PostDrive EQ Mid",52,76],["PostDrive LPF Freq",34,60],["Drive Output Level",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["AWah+OD",[["LFO Frequency",0,127],["LFO Depth",0,127],["Cutoff Freq Offset",0,127],["Resonance",10,120],["Drive",0,127],["PostDrive EQ Low",52,76],["PostDrive EQ Mid",52,76],["PostDrive LPF Freq",34,60],["Drive Output Level",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["TWah+DS",[["Sensitive",0,127],["Cutoff Freq Offset",0,127],["Resonance",10,120],["Drive",0,127],["PostDrive EQ Low",52,76],["PostDrive EQ Mid",52,76],["PostDrive LPF Freq",34,60],["Drive Output Level",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["TWah+OD",[["Sensitive",0,127],["Cutoff Freq Offset",0,127],["Resonance",10,120],["Drive",0,127],["PostDrive EQ Low",52,76],["PostDrive EQ Mid",52,76],["PostDrive LPF Freq",34,60],["Drive Output Level",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["Dist",[["Drive",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Edge",0,127],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["Dry/Wet Balance",1,127]]],["OverDrv",[["Drive",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Edge",0,127],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["Dry/Wet Balance",1,127]]],["AmpSim",[["Dry/Wet Balance",1,127],["Drive",0,127],["AMP Type",0,3],["LPF Cutoff Freq",24,60],["Edge",0,127],["Output Level",0,127]]],["Comp",[["Threshold",79,121],["Attack",0,19],["Release",0,15],["Ratio",0,7],["Output Level",0,127]]],["Comp+DS",[["Drive",0,127],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Edge",0,127],["Attack",0,19],["Release",0,15],["Threshold",79,121],["Ratio",0,7],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["Dry/Wet Balance",1,127]]],["NoiseGt",[["Threshold",55,97],["Attack",0,19],["Release",0,15],["Output Level",0,127]]],["Chorus",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Feedback Level",1,127],["Delay Offset",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Input Mode",0,1]]],["Celeste",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Feedback Level",1,127],["Delay Offset",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Input Mode",0,1]]],["Flanger",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Feedback Level",1,127],["Delay Offset",0,127],["LFOPhaseDifference",4,124],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Sympho",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Delay Offset",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Phaser1",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Phase Shift Offset",0,127],["Feedback Level",1,127],["Stage",4,12],["Diffusion",0,1],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Phaser2",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Phase Shift Offset",0,127],["Feedback Level",1,127],["Stage",3,6],["LFOPhaseDifference",4,124],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Pitch1",[["Dry/Wet Balance",1,127],["Pitch",40,88],["Initial Delay",0,127],["Fine1",14,114],["Fine2",14,114],["Feedback Level",1,127],["Pan1",1,127],["Output Level1",0,127],["Pan2",1,127],["Output Level2",0,127]]],["Pitch2",[["Dry/Wet Balance",1,127],["Pitch",40,88],["Initial Delay",0,127],["Fine1",14,114],["Fine2",14,114],["Feedback Level",1,127],["Pan1",1,127],["Output Level1",0,127],["Pan2",1,127],["Output Level2",0,127]]],["Detune",[["Dry/Wet Balance",1,127],["Detune",14,114],["Initial Delay Lch",0,127],["Initial Delay Rch",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Rotary",[["LFO Frequency",0,127],["LFO Depth",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["Rot2Way",[["Rotor Speed",0,127],["Drive Low",0,127],["Drive High",0,127],["Low/High Balance",1,127],["Crossover Freq",14,54],["Mic L-R Angle",0,60],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Tremolo",[["LFO Frequency",0,127],["AM Depth",0,127],["PM Depth",0,127],["LFOPhaseDifference",4,124],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Input Mode",0,1]]],["AutoPan",[["LFO Frequency",0,127],["L/R Depth",0,127],["F/R Depth",0,127],["Pan Direction",0,5],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Ambienc",[["Dry/Wet Balance",1,127],["Delay Time",0,127],["Wet Output Phase",0,1],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["3Delay",[["Dry/Wet Balance",1,127],["Delay Time L",1,14800],["Delay Time R",1,14800],["Delay Time C",1,14800],["Feedback Time",1,14800],["Feedback Level",1,127],["Delay Level C",0,127],["Feedback High Damp",1,10],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["2Delay",[["Dry/Wet Balance",1,127],["Delay Time L",1,14800],["Delay Time R",1,14800],["Feedback Time 1",1,14800],["Feedback Time 2",1,14800],["Feedback Level",1,127],["Feedback High Damp",1,10],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Echo",[["Dry/Wet Balance",1,127],["Delay Time L1",1,7400],["Feedback Level L",1,127],["Delay Time R1",1,7400],["Feedback Level R",1,127],["Feedback High Damp",1,10],["Delay Time L2",1,7400],["Delay Time R2",1,7400],["Delay Level 2",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["X-Delay",[["Dry/Wet Balance",1,127],["Delay Time L>R",1,7400],["Delay Time R>L",1,7400],["Feedback Level",1,127],["Input Select",0,2],["Feedback High Damp",1,10],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["Dly+Pan",[["Dry/Wet Balance",1,127],["Delay Time",1,7400],["Feedback Level",1,127],["Feedback High Damp",1,10],["Auto Pan Speed",0,127],["Auto Pan Depth",0,127],["EQ Frequency",13,54],["EQ Gain",52,76],["EQ Width",10,120]]],["Hall",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Room",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Stage",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Plate",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["WhiteRm",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Width",0,37],["Height",0,73],["Depth",0,104],["Wall Vary",0,30],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Tunnel",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Width",0,37],["Height",0,73],["Depth",0,104],["Wall Vary",0,30],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Basemnt",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Width",0,37],["Height",0,73],["Depth",0,104],["Wall Vary",0,30],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Canyon",[["Dry/Wet Balance",1,127],["Reverb Time",0,69],["Diffusion",0,10],["Initial Delay",0,63],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Width",0,37],["Height",0,73],["Depth",0,104],["Wall Vary",0,30],["Reverb Delay",0,63],["Density",0,4],["ER/Rev Balance",1,127],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["Karaoke",[["Dry/Wet Balance",1,127],["Delay Time",0,127],["Feedback Level",1,127],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60]]],["ERef",[["Dry/Wet Balance",1,127],["Type",0,5],["Room Size",0,127],["Diffusion",0,10],["Initial Delay",0,127],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Liveness",0,10],["Density",0,3],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["GateRev",[["Dry/Wet Balance",1,127],["Type",0,1],["Room Size",0,127],["Diffusion",0,10],["Initial Delay",0,127],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Liveness",0,10],["Density",0,3],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["RvsGate",[["Dry/Wet Balance",1,127],["Type",0,1],["Room Size",0,127],["Diffusion",0,10],["Initial Delay",0,127],["HPF Cutoff Freq",0,52],["LPF Cutoff Freq",34,60],["Liveness",0,10],["Density",0,3],["Feedback High Damp",1,10],["Feedback Level",1,127]]],["TalkMod",[["Vowel",0,4],["Move Speed",1,62],["Drive",0,127],["Output Level",0,127]]],["LoFi",[["Sampling FreqCtrl",0,127],["Word Length",1,127],["Output Gain",0,42],["Filter Type",0,5],["PreLPF CutoffFreq",10,60],["PreLPF Resonance",10,120],["Emphasis",0,1],["Bit Assign",0,6],["Input Mode",0,1],["Dry/Wet Balance",1,127]]],["W+DS+DL",[["Wah Sensitive",0,127],["Wah CutoffFreqOfst",0,127],["Wah Resonance",10,120],["Wah Release",0,15],["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time",1,14800],["Dly Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["W+OD+DL",[["Wah Sensitive",0,127],["Wah CutoffFreqOfst",0,127],["Wah Resonance",10,120],["Wah Release",0,15],["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time",1,14800],["Dly Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["C+DS+DL",[["Comp Threshold",79,121],["Comp Ratio",0,7],["Comp Attack",0,19],["Comp Release",0,15],["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time",1,14800],["Delay Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["C+OV+DL",[["Comp Threshold",79,121],["Comp Ratio",0,7],["Comp Attack",0,19],["Comp Release",0,15],["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time",1,14800],["Delay Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["Dist+DL",[["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time L",1,14800],["Delay Time R",1,14800],["Dly Feedback Time",1,14800],["Dly Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["OvDr+DL",[["Dist Drive",0,127],["Dist Output Level",0,127],["Dist EQ Low Gain",52,76],["Dist EQ Mid Gain",52,76],["Delay Mix",0,127],["Delay Time L",1,14800],["Delay Time R",1,14800],["Dly Feedback Time",1,14800],["Dly Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["V-Dist",[["Over Drive",0,100],["Device",0,4],["Speaker Type",0,5],["Presence",0,20],["Output Level",0,127],["Delay Mix",0,127],["Delay Time L",1,14800],["Delay Time R",1,14800],["Feedback Time",1,14800],["Feedback Level",1,127],["Dry/Wet Balance",1,127]]],["V-Flang",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Wave",0,2],["LFO Depth",0,127],["Feedback Level",1,127],["Feedback High Damp",1,10],["Delay Offset",0,139],["Modulation Phase",0,16],["Analog Feel",0,10],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["CtlDly",[["Delay Time",1,14800],["Feedback Level",1,127],["Feedback High Damp",1,10],["Dly TransitionRate",1,48],["Control Type",0,1],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["CtlDlyS",[["Delay Time",1,7400],["Feedback Level",1,127],["Feedback High Damp",1,10],["Dly TransitionRate",1,48],["Control Type",0,1],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["2Rotor",[["Speed Control",0,1],["Rotor Speed Slow",0,63],["Hornr Speed Slow",0,63],["Rotor Speed Fast",64,127],["Hornr Speed Fast",64,127],["Slow-Fast Time of R",0,127],["Slow-Fast Time of H",0,127],["Drive Low",0,127],["Drive High",0,127],["Low/High Balance",1,127],["Mic L-R Angle",0,60],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["DistS",[["Drive",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Edge",0,127],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["Dry/Wet Balance",1,127]]],["OvrDrvS",[["Drive",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Edge",0,127],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["Dry/Wet Balance",1,127]]],["AmpSimS",[["Dry/Wet Balance",1,127],["Drive",0,127],["AMP Type",0,3],["LPF Cutoff Freq",24,60],["Edge",0,127],["Output Level",0,127]]],["DS+Rot",[["Drive",0,127],["LPF Cutoff Freq",34,60],["Output Level",0,127],["LFO Frequency",0,127],["LFO Depth",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["OD+Rot",[["Drive",0,127],["LPF Cutoff Freq",34,60],["Output Level",0,127],["LFO Frequency",0,127],["LFO Depth",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["Amp+Rot",[["Drive",0,127],["AMP Type",0,3],["LPF Cutoff Freq",34,60],["Output Level",0,127],["LFO Frequency",0,127],["LFO Depth",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["DS+2Way",[["Drive",0,127],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Rotor Speed",0,127],["Drive Low",0,127],["Drive High",0,127],["Low/High Balance",1,127],["Crossover Freq",14,54],["Mic L-R Angle",0,60],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["OD+2Way",[["Drive",0,127],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Rotor Speed",0,127],["Drive Low",0,127],["Drive High",0,127],["Low/High Balance",1,127],["Crossover Freq",14,54],["Mic L-R Angle",0,60],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["Amp+2Wy",[["Drive",0,127],["AMP Type",0,3],["LPF Cutoff Freq",34,60],["Output Level",0,127],["Rotor Speed",0,127],["Drive Low",0,127],["Drive High",0,127],["Low/High Balance",1,127],["Crossover Freq",14,54],["Mic L-R Angle",0,60],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127]]],["Clip1",[["Drive",0,100],["Drive Output Level",0,100],["Clip Band",0,1],["Cutoff Freq",4,59],["Clip Type",0,3]]],["Clip2",[["Drive",0,100],["Drive Output Level",0,100],["Clip Band",0,3],["Cutoff Freq",4,59],["Mid Band Width",1,32],["Clip Type",0,3],["Dry/Wet Balance",1,127]]],["LPFiltr",[["Cutoff Freq",4,59],["Q",0,113],["Filter Type",0,1],["Q Type",0,1],["Output Gain",52,76]]],["HPFiltr",[["Cutoff Freq",4,59],["Q",0,113],["Filter Type",0,1],["Q Type",0,1],["Output Gain",52,76]]],["BPFiltr",[["Cutoff Freq",4,59],["Band Width",1,32],["Q",0,113],["Output Gain",52,76]]],["Chorus2",[["Dry/Wet Balance",1,127],["LFO Frequency",0,127],["LFO Depth",0,127],["Feedback Level",1,127],["Delay Offset",0,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Input Mode",0,1]]],["Isolatr",[["On/Off SW",0,1],["Low level",0,127],["Mid Level",0,127],["High Level",0,127],["Low Mute",0,1],["Mid Mute",0,1],["High Mute",0,1]]],["T-Dly",[["Dry/Wet Balance",1,127],["Delay Time",2,17],["Feedback Level",1,127],["Feedback High Damp",1,10],["L/R Diffusion",1,127],["Lag",1,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,64]]],["T-DlyS",[["Dry/Wet Balance",1,127],["Delay Time",2,14],["Feedback Level",1,127],["Feedback High Damp",1,10],["L/R Diffusion",1,127],["Lag",1,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["T-XDly",[["Dry/Wet Balance",1,127],["Delay Time L>R",2,14],["Delay Time R>L",2,14],["Feedback Level",1,127],["Feedback High Damp",1,10],["Input Select",0,2],["Lag",1,127],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76]]],["T-Flang",[["Dry/Wet Balance",1,127],["LFO Frequency",2,29],["LFO Depth",0,127],["Feedback Level",1,127],["Delay Offset",0,127],["LFOPhaseDifference",4,124],["LFO Init Phase",0,3],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ Mid Frequency",14,54],["EQ Mid Gain",52,76],["EQ Mid Width",10,120],["EQ High Frequency",28,58],["EQ High Gain",52,76],["LFO Reset(Ctrl)",0,0]]],["T-Phase",[["Dry/Wet Balance",1,127],["LFO Frequency",2,29],["LFO Depth",0,127],["Phase Shift Offset",0,127],["Feedback Level",1,127],["Stage",3,6],["LFOPhaseDifference",4,124],["LFO Init Phase",0,3],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["LFO Reset(Ctrl)",0,0]]],["T-AWah",[["LFO Depth",0,127],["LFO Frequency",2,29],["Cutoff Freq Offset",0,127],["Resonance",10,120],["LFO Init Phase",0,3],["EQ Low Frequency",4,40],["EQ Low Gain",52,76],["EQ High Frequency",28,58],["EQ High Gain",52,76],["Dry/Wet Balance",1,127],["LFO Reset(Ctrl)",0,0]]],["T-Scrch",[["Input Level",0,127],["Initial Delay",1,4600],["Scratch Speed",2,29],["Scratch Depth",0,127],["Scrch Init Phase",0,3],["Auto Pan Speed",2,29],["Auto Pan Depth",0,127],["Pan Init Phase",0,3],["EQ Frequency",14,54],["EQ Gain",52,76],["EQ Width",10,120],["HPF Freq",0,52],["Dry/Wet Balance",1,127],["Scrch Reset (Ctrl)",0,0],["Pan Reset (ctrl)",0,0]]],["T-ASyn",[["Mod Speed",0,127],["Mod Wave Type",0,3],["Mod Depth",0,127],["Mod Depth Ofst R",1,127],["LPF Frequency",34,60],["HPF Frequency",0,52],["Delay Time",1,3700],["Delay Time Ofst R",0,884],["Feedback Level",1,127],["Delay Level",0,127],["AM Speed",2,29],["AM Wave",0,3],["AM Depth",0,127],["AM Inverse R",0,1],["AM Init Phase",0,3],["AM Reset (Ctrl)",0,0]]],["T-FgPan",[["Dry/Wet Balance",1,127],["Flang&Pan Speed",2,29],["Flanger Depth",0,127],["Flanger Delay",1,1800],["Flanger Feedback",1,127],["FlangPan Delay",1,1800],["FlangPan Feedback",1,127],["LFO Init Phase",0,3],["LPF Frequency",34,60],["Delay Time",2,11],["Delay Feedback",1,127],["Delay Level",0,127],["AM Speed",2,29],["AM Depth",0,127],["AM Init Phase",0,3],["LFO Reset(Ctrl)",0,0]]]]};
  const VT = {"HZ":["0.000Hz","0.042","0.084","0.126","0.168","0.210","0.252","0.294","0.336","0.379","0.421","0.463","0.505","0.547","0.589","0.631","0.673","0.715","0.757","0.799","0.841","0.883","0.925","0.967","1.009","1.051","1.093","1.136","1.178","1.220","1.262","1.304","1.346","1.388","1.430","1.472","1.514","1.556","1.598","1.640","1.682","1.724","1.766","1.808","1.851","1.893","1.935","1.977","2.019","2.061","2.103","2.145","2.187","2.229","2.271","2.313","2.355","2.397","2.439","2.481","2.523","2.565","2.608","2.650","2.692","2.776","2.860","2.944","3.028","3.112","3.196","3.280","3.365","3.449","3.533","3.617","3.701","3.869","4.037","4.206","4.374","4.542","4.710","4.879","5.047","5.215","5.383","5.552","5.720","6.056","6.393","6.729","7.066","7.402","7.738","8.075","8.411","8.748","9.084","9.421","9.757","10.09","10.77","11.44","12.11","12.79","13.46","14.13","14.80","15.48","16.15","16.82","17.50","18.17","19.51","20.86","22.21","23.55","24.90","26.24","27.59","28.94","30.28","31.63","32.97","34.32","37.01","39.70"],"EQF":["20Hz","22Hz","25Hz","28Hz","32Hz","36Hz","40Hz","45Hz","50Hz","56Hz","63Hz","70Hz","80Hz","90Hz","100Hz","110Hz","125Hz","140Hz","160Hz","180Hz","200Hz","225Hz","250Hz","280Hz","315Hz","355Hz","400Hz","450Hz","500Hz","560Hz","630Hz","700Hz","800Hz","900Hz","1.0kHz","1.1kHz","1.2kHz","1.4kHz","1.6kHz","1.8kHz","2.0kHz","2.2kHz","2.5kHz","2.8kHz","3.2kHz","3.6kHz","4.0kHz","4.5kHz","5.0kHz","5.6kHz","6.3kHz","7.0kHz","8.0kHz","9.0kHz","10.0kHz","11.0kHz","12.0kHz","14.0kHz","16.0kHz","18.0kHz","20.0kHz"],"FF":["thru","22","25","28","32","36","40","45","50","56","63","70","80","90","100","110","125","140","160","180","200","225","250","280","315","355","400","450","500","560","630","700","800","900","1.0k","1.1k","1.2k","1.4k","1.6k","1.8k","2.0k","2.2k","2.5k","2.8k","3.2k","3.6k","4.0k","4.5k","5.0k","5.6k","6.3k","7.0k","8.0k","9.0k","10.0k","11.0k","12.0k","14.0k","16.0k","18.0k","thru"],"RT":["0.3","0.4","0.5","0.6","0.7","0.8","0.9","1.0","1.1","1.2","1.3","1.4","1.5","1.6","1.7","1.8","1.9","2.0","2.1","2.2","2.3","2.4","2.5","2.6","2.7","2.8","2.9","3.0","3.1","3.2","3.3","3.4","3.5","3.6","3.7","3.8","3.9","4.0","4.1","4.2","4.3","4.4","4.5","4.6","4.7","4.8","4.9","5.0","5.5","6.0","6.5","7.0","7.5","8.0","8.5","9.0","9.5","10.0","11.0","12.0","13.0","14.0","15.0","16.0","17.0","18.0","19.0","20.0","25.0","30.0"],"DIM":["0.5","0.8","1.0","1.3","1.5","1.8","2.0","2.3","2.6","2.8","3.1","3.3","3.6","3.9","4.1","4.4","4.6","4.9","5.2","5.4","5.7","5.9","6.2","6.5","6.7","7.0","7.2","7.5","7.8","8.0","8.3","8.6","8.8","9.1","9.4","9.6","9.9","10.2","10.4","10.7","11.0","11.2","11.5","11.8","12.1","12.3","12.6","12.9","13.1","13.4","13.7","14.0","14.2","14.5","14.8","15.1","15.4","15.6","15.9","16.2","16.5","16.8","17.1","17.3","17.6","17.9","18.2","18.5","18.8","19.1","19.4","19.7","20.0","20.2","20.5","20.8","21.1","21.4","21.7","22.0","22.4","22.7","23.0","23.3","23.6","23.9","24.2","24.5","24.9","25.2","25.5","25.8","26.1","26.5","26.8","27.1","27.5","27.8","28.1","28.5","28.8","29.2","29.5","29.9","30.2"],"MS":["0.09","0.11","0.14","0.16","0.18","0.20","0.23","0.25","0.27","0.30","0.32","0.34","0.36","0.38","0.40","0.42","0.44","0.46","0.49","0.51","0.54","0.56","0.59","0.62","0.66","0.69","0.72","0.76","0.80","0.84","0.88","0.93","0.97","1.02","1.07","1.13","1.19","1.24","1.31","1.38","1.44","1.52","1.59","1.68","1.76","1.85","1.94","2.04","2.14","2.25","2.37","2.49","2.61","2.74","2.88","3.03","3.18","3.35","3.52","3.69","3.88","4.07","4.28","4.50","4.73","4.96","5.22","5.48","5.76","6.05","6.36","6.68","7.02","7.37","7.74","8.14","8.55","8.98","9.42","9.86","10.30","10.73","11.17","11.61","12.05","12.49","12.93","13.37","13.81","14.25","14.69","15.13","15.57","16.01","16.45","16.89","17.32","17.76","18.20","18.64","19.08","19.52","19.96","20.40","20.84","21.28","21.72","22.16","22.60","23.04","23.48","23.91","24.35","24.79","25.23","25.67","26.11","26.55","26.99","27.43","27.87","28.31","28.74","29.18","29.62","30.06","30.50","30.94","31.38","31.82","32.26","32.70","33.14","33.58","34.02","34.46","34.90","35.33","35.77","36.21"],"SF":["44.1k","22.1k","14.7k","11.0k"," 8.8k"," 7.4k"," 6.3k"," 5.5k"," 4.9k"," 4.4k"," 4.0k"," 3.7k"," 3.4k"," 3.2k"," 2.9k"," 2.8k"," 2.6k"," 2.5k"," 2.3k"," 2.2k"," 2.1k"," 2.0k","1.92k","1.84k","1.76k","1.70k","1.63k","1.58k","1.52k","1.47k","1.42k","1.38k","1.34k","1.30k","1.26k","1.23k","1.19k","1.16k","1.13k","1.10k","1.08k","1.05k","1.03k","1.00k","  980","  959","  938","  919","  900","  882","  865","  848","  832","  817","  802","  788","  774","  760","  747","  735","  723","  711","  700","  689","  678","  668","  658","  649","  639","  630","  621","  613","  604","  596","  588","  580","  573","  565","  558","  551","  544","  538","  531","  525","  519","  513","  507","  501","  496","  490","  485","  479","  474","  469","  464","  459","  455","  450","  445","  441","  437","  432","  428","  424","  420","  416","  412","  408","  405","  401","  397","  394","  390","  387","  383","  380","  377","  374","  371","  368","  364","  361","  359","  356","  353","  350","  347","  345"],"C20":["1","2","3","4","5","6","7","8","9","10","12","14","16","18","20","23","26","30","35","40"],"C16":["10","15","25","35","45","55","65","75","85","100","115","140","170","230","340","680"],"RAT":["1.0","1.5","2.0","3.0","5.0","7.0","10.0","20.0"]};

  // ================= names for values (the sampler's own words, docs/FINDINGS.md 23) =================
  const OUT1 = ["off", "StereoOut", "Effect 1", "Effect 2", "Effect 3", "AsgnOut L&R", "AsgnOut 1&2", "AsgnOut 3&4", "AsgnOut 5&6", "DIG&OPT", "Effect 4", "Effect 5", "Effect 6"];
  const OUT2 = ["off", "AsgnOut L&R", "AsgnOut 1&2", "AsgnOut 3&4", "AsgnOut 5&6", "DIG&OPT", "StereoOut", "Effect 1", "Effect 2", "Effect 3", "Effect 4", "Effect 5", "Effect 6"];
  const FXOUT = ["StereoOut", "AsgnOut L&R", "AsgnOut 1&2", "AsgnOut 3&4", "AsgnOut 5&6", "DIG&OPT"];
  const FILTER = ["Bypass", "LowPass1", "LowPass2", "LowPass3", "HiPass1", "HiPass2", "BandPass", "BandElim", "Peak1", "Peak2", "2Peaks", "2Dips",
    "DualLPFs", "LPF+Peak", "DualHPFs", "HPF+Peak", "LPF+HPF"];
  const BEND = ["Normal", "Slow", "Slow&Rev", "Stop", "Stop&Rev", "Up2Dwn3", "Up2Dwn4", "Up2Dwn5", "Up2Dwn12", "Up3Dwn2", "Up3Dwn4", "Up3Dwn5", "Up3Dwn12", "Up&Dwn12"];
  const LOOP = ["--> to the end", "-→0 loop", "→0→ loop, then to the end", "←-- reverse", "One→ one shot", "One← reverse one shot"];
  const SFUNC = ["off", "PitchModDepth", "AmpModDepth", "CutoffModDepth", "Cutoff Bias", "Fltr Q/Width", "Pan Bias", "Pitch Bias", "Level", "LFO Speed", "LFO Delay",
    "AEG Atk Rate", "AEG Rel Rate", "PEG Atk Rate", "PEG Rel Rate", "FEG Atk Rate", "FEG Rel Rate", "Pitch Bend", "StartAddress", "FEG AllLevel", "CutoffDistnc",
    "Filter Gain", "PortamentR/T", "AEG Dcy Rate", "AEG SusLevel", "FEG Dcy Rate", "FEG Init Lvl", "FEG SusLevel", "PEG Dcy Rate", "PEG Init Lvl", "PEG SusLevel",
    "Ctrl1 Range", "Ctrl2 Range", "Ctrl3 Range", "Ctrl4 Range", "Ctrl5 Range", "Ctrl6 Range"];
  const CTYPE = ["+offset", "-/+offset", "+offset (-exp)", "+offset (+exp)"];
  const CC = { 0: "off", 1: "ModWheel", 2: "BreathCtl", 4: "FootCtl", 6: "DataEntry", 7: "Volume", 10: "Pan", 11: "Expression", 64: "Sustain", 66: "Sostenuto",
    67: "SoftPedal", 69: "Hold2" };
  const ccName = (v) => String(v).padStart(3, "0") + (CC[v] ? " " + CC[v] : "");
  const chName = (v) => (v === -2 ? "off" : v === -1 ? "AUDITION" : v < 16 ? "A" + String(v + 1).padStart(2, "0") : v === 16 ? "Basic" : "B" + String(v - 16).padStart(2, "0"));
  const signed = (v) => (v > 0 ? "+" + v : String(v));
  const panName = (v) => (v === 0 ? "C" : v < 0 ? "L" + -v : "R" + v);
  const db = (v) => signed(v) + " dB";
  const SFMT = {                                          // sample parameters (by P2) that read better as names or units
    3: { fmt: chName }, 4: { labels: BEND }, 12: { labels: LOOP }, 21: { labels: FILTER }, 34: { fmt: panName },
    42: { labels: ["off", "=Pgm", "rate (fingered)", "rate (full time)", "time (fingered)", "time (full time)"] }, 48: { fmt: (v) => (v ? String(v) : "off") },
    49: { fmt: (v) => VT.EQF[v] || v }, 50: { fmt: (v) => db(v - 64) }, 51: { fmt: (v) => (v / 10).toFixed(1) }, 69: { labels: ["rate", "hold", "rate2"] },
    70: { labels: ["Saw", "Triangle", "Square", "S/H"] }, 79: { labels: OUT1 }, 81: { labels: OUT2 }, 85: { labels: ["Peak/dip", "Low shelf", "High shelf"] },
    9: { fmt: signed }, 8: { fmt: signed }, 45: { fmt: signed },
  };
  const CFMT = [{ fmt: ccName }, { labels: SFUNC }, { labels: CTYPE }, { fmt: signed }];   // sample controls: device, function, type, range
  const EFMT = { 2: { fmt: (v) => (v === -1 ? "=Smp" : chName(v)) }, 16: { fmt: (v) => (v === -1 ? "=Smp" : v ? String(v) : "off") }, 4: { fmt: signed } };

  // ---- effects: the value of a parameter as the sampler shows it, from its name and range ----
  function fxFmt(name, min, max) {
    const tab = (t, unit) => (v) => (t[v] === undefined ? String(v) : t[v] + (unit && !/[a-z]$/i.test(t[v]) ? unit : ""));
    const bal = (a, b) => (v) => (v === 64 ? a + "=" + b : v < 64 ? a + (64 - v) + ">" + b : a + "<" + b + (v - 64));
    const list = (l) => ({ labels: l });
    if (/Dry\/Wet|Mix Balance|Fln Mix/.test(name) && min === 1) return { fmt: bal("D", "W") };
    if (/ER\/Rev/.test(name)) return { fmt: bal("E", "R") };
    if (/Low\/High Balance/.test(name)) return { fmt: bal("L", "H") };
    if (/^Pan[12]?$/.test(name) && min === 1) return { fmt: (v) => panName(v - 64) };
    if (/Feedback|FB Level|Fln FB|Mod Feedback/.test(name) && !/Time|Damp|HiDamp/.test(name) && min === 1 && max === 127) return { fmt: (v) => signed(v - 64) };
    if (/Init Phase/.test(name) && max === 3) return list(["0°", "90°", "180°", "270°"]);
    if (/LFOPhaseDifference/.test(name)) return { fmt: (v) => signed((v - 64) * 3) + "°" };
    if (/Modulation Phase/.test(name)) return { fmt: (v) => signed(Math.round((v - 8) * 22.5)) + "°" };
    if (/Frequency|Speed|Freq$/.test(name) && /LFO|Speed|Mod Speed|AM Speed/.test(name) && min === 0 && max === 127) return { fmt: tab(VT.HZ, " Hz") };
    if (/EQ.*Freq|EQ Frequency|Crossover|Peak Frequency/.test(name) && max <= 60) return { fmt: tab(VT.EQF) };
    if (/(LPF|HPF|Cutoff)( Cutoff)? ?Freq|LPF Frequency|HPF Frequency|HPF Freq|CutoffFreq/.test(name) && !/Ofst|Offset/.test(name) && max <= 60) return { fmt: (v) => (VT.FF[v] === "thru" ? "thru" : (VT.FF[v] || v) + " Hz") };
    if (/Gain|PostDrive EQ|Dist EQ|Adjust/.test(name) && min === 52 && max === 76) return { fmt: (v) => db(v - 64) };
    if (/Output Gain/.test(name) && max === 42) return { fmt: (v) => db(v - 6) };
    if (/Width|Resonance|LPF Q|Noise LPF Q|^Q$/.test(name) && min === 10 && max === 120) return { fmt: (v) => (v / 10).toFixed(1) };
    if (/Damp/.test(name) && min === 1 && max <= 19) return { fmt: (v) => (v / 10).toFixed(1) };
    if (/Delay|Time/.test(name) && max >= 1800 && max <= 14800) return { fmt: (v) => (v / 10).toFixed(1) + " ms" };
    if (/Reverb Time/.test(name) && max === 69) return { fmt: tab(VT.RT, " s") };
    if (/^(Width|Height|Depth)$/.test(name) && max >= 37 && max <= 104) return { fmt: tab(VT.DIM, " m") };
    if (/^Pitch$/.test(name)) return { fmt: (v) => signed(v - 64) };
    if (/^Fine[12]$|^Detune$/.test(name)) return { fmt: (v) => signed(v - 64) + " cent" };
    if (/Delay Offset/.test(name) && max === 139) return { fmt: tab(VT.MS, " ms") };
    if (/Sampling FreqCtrl/.test(name)) return { fmt: tab(VT.SF) };
    if (/Threshold/.test(name) && max > 90) return { fmt: (v) => (v - 127) + " dB" };
    if (/Attack/.test(name) && max === 19) return { fmt: tab(VT.C20, " ms") };
    if (/Release/.test(name) && max === 15) return { fmt: tab(VT.C16, " ms") };
    if (/Ratio/.test(name) && max === 7) return { fmt: (v) => (VT.RAT[v] || v) + ":1" };
    if (/Input Mode/.test(name) && max === 1) return list(["mono", "stereo"]);
    if (/Input Select/.test(name) && max === 2) return list(["L", "R", "L&R"]);
    if (/Pan Direction/.test(name)) return list(["L<>R", "L>>R", "L<<R", "L turn", "R turn", "L/R"]);
    if (name === "Type" && max === 5) return list(["S-Hall", "L-Hall", "Random", "Reverse", "Plate", "Spring"]);
    if (name === "Type" && max === 1) return list(["type A", "type B"]);
    if (/AMP Type/.test(name) && max === 3) return list(["off", "Stack", "Combo", "Tube"]);
    if (name === "Device") return list(["Transistor", "Vintage tube", "Distortion 1", "Distortion 2", "Fuzz"]);
    if (name === "Speaker Type") return list(["Flat", "Stack", "Combo", "Twin", "Radio", "Megaphone"]);
    if (name === "Presence") return { fmt: (v) => signed(v - 10) };
    if (name === "Over Drive" || (/Drive/.test(name) && max === 100)) return { fmt: (v) => v + "%" };
    if (/Wave( Type)?$/.test(name) && max === 3) return list(["triangle", "sine", "saw up", "saw down"]);
    if (/LFO Wave/.test(name) && max === 2) return list(["triangle", "sine", "random"]);
    if (name === "Vowel") return list(["a", "i", "u", "e", "o"]);
    if (name === "Clip Band") return list(["Lo", "Hi", "Mid", "Lo&Hi"]);
    if (name === "Accuracy Type") return list(["sound4", "sound3", "sound2", "sound1", "normal", "rhythm1", "rhythm2", "rhythm3", "rhythm4"]);
    if (/Emphasis|On\/Off SW|Mute|Inverse R/.test(name) && max === 1) return list(["off", "on"]);
    if (name === "Wet Output Phase") return list(["normal", "inverse"]);
    if (name === "Speed Control") return list(["slow", "fast"]);
    return null;
  }
  // a program control's function (0..71 on the A4000, ..128 on the A5000): named after the effect parameters it reaches
  function pfuncName(v, fxTypes) {
    const fx = (e, k) => { const t = FX.types[fxTypes[e] | 0], p = t && t[1][k]; return "E" + (e + 1) + "-" + (k + 1) + (p ? ": " + p[0] : ""); };
    const fixed = { 0: "off", 1: "Portamento rate/time", 2: "S/H speed", 3: "AD in L&R pan", 4: "AD in L&R level", 5: "Program level", 6: "E1 output level", 7: "E1 pan",
      24: "E2 output level", 25: "E2 pan", 42: "E3 output level", 43: "E3 pan", 60: "E1 width", 61: "E2 width", 62: "E3 width", 63: "Program LFO depth",
      64: "AD in L pan", 65: "AD in R pan", 66: "AD in L level", 67: "AD in R level", 68: "Ctrl1 range", 69: "Ctrl2 range", 70: "Ctrl3 range", 71: "Ctrl4 range",
      88: "E4 output level", 89: "E4 pan", 90: "E4 width", 107: "E5 output level", 108: "E5 pan", 109: "E5 width", 126: "E6 output level", 127: "E6 pan", 128: "E6 width" };
    if (fixed[v]) return fixed[v];
    if (v >= 8 && v <= 23) return fx(0, v - 8); if (v >= 26 && v <= 41) return fx(1, v - 26); if (v >= 44 && v <= 59) return fx(2, v - 44);
    if (v >= 72 && v <= 87) return fx(3, v - 72); if (v >= 91 && v <= 106) return fx(4, v - 91); if (v >= 110 && v <= 125) return fx(5, v - 110);
    return String(v);
  }

  // ---- program-wide parameters: P1 = 1, P2 (P3 for the ones per channel / step); size, signed, range, tab, label, how to show ----
  const PP = (p2, label, min, max, tab, extra) => Object.assign({ p2, label, min, max, tab, size: 1, signed: min < 0 }, extra || {});
  const PROG = [
    PP(10, "Program level", 0, 127, "Program"), PP(13, "Transpose", -127, 127, "Program", { fmt: signed }),
    PP(16, "Portamento type", 0, 3, "Program", { labels: ["rate (fingered)", "rate (full time)", "time (fingered)", "time (full time)"] }),
    PP(17, "Portamento rate", 1, 127, "Program"), PP(18, "Portamento time", 1, 127, "Program"), PP(19, "S/H speed", 0, 127, "Program"),
    PP(23, "Effect 1-3 connection", 0, 4, "Program", { labels: ["1 / 2 / 3", "1→2 / 3", "1→2→3", "1 / 2→3", "1→2←3"] }),
    PP(32, "Effect 4-6 connection", 0, 4, "Program", { labels: ["4 / 5 / 6", "4→5 / 6", "4→5→6", "4 / 5→6", "4→5←6"], a5000: 1 }),
    PP(15, "LFO wave", 0, 6, "Program LFO", { labels: ["Sine", "Saw", "Triangle", "Square", "S/H", "Step wave", "6"] }), PP(14, "LFO tempo", 25, 250, "Program LFO"),
    PP(11, "LFO cycle", 0, 6, "Program LFO"), PP(12, "LFO sync", 0, 1, "Program LFO"), PP(24, "LFO initial phase", 0, 3, "Program LFO", { labels: ["0°", "90°", "180°", "270°"] }),
    PP(25, "LFO reset MIDI channel", -2, 32, "Program LFO", { fmt: chName }), PP(26, "LFO reset note", -1, 127, "Program LFO", { fmt: (v) => (v < 0 ? "all" : noteName(v)) }),
    PP(33, "Step wave: total steps", 0, 6, "Program LFO"), PP(34, "Step wave: slope", 0, 3, "Program LFO"),
    PP(3, "AD input", 0, 1, "AD input"), PP(4, "Source", 0, 2, "AD input", { labels: ["AD L", "AD L/R", "Stereo out"] }),
    PP(5, "L pan", -63, 63, "AD input", { fmt: panName }), PP(6, "L output 1", 0, 12, "AD input", { labels: OUT1 }), PP(7, "L output 1 level", 0, 127, "AD input"),
    PP(8, "L output 2", 0, 12, "AD input", { labels: OUT2 }), PP(9, "L output 2 level", 0, 127, "AD input"),
    PP(27, "R pan", -63, 63, "AD input", { fmt: panName }), PP(28, "R output 1", 0, 12, "AD input", { labels: OUT1 }), PP(29, "R output 1 level", 0, 127, "AD input"),
    PP(30, "R output 2", 0, 12, "AD input", { labels: OUT2 }), PP(31, "R output 2 level", 0, 127, "AD input"),
  ];
  for (let s = 0; s < 16; s++) PROG.push(PP(35, "Step " + (s + 1), 0, 127, "Program LFO", { p3: s }));
  for (let c = 0; c < 32; c++) {
    const ch = c < 16 ? "A" + String(c + 1).padStart(2, "0") : "B" + String(c - 15).padStart(2, "0");
    PROG.push(PP(1, "Controller reset " + ch, 0, 1, "MIDI", { p3: c, b: c >= 16 }), PP(2, "Note on toggles " + ch, 0, 1, "MIDI", { p3: c, b: c >= 16 }));
  }
  for (let c = 0; c < 4; c++) {
    PROG.push(PP(22, "Control " + (c + 1) + " device", 0, 126, "Program controls", { p3: c, p4: 0, fmt: ccName }),
      PP(22, "Control " + (c + 1) + " function", 0, 71, "Program controls", { p3: c, p4: 1, pfunc: 1 }),
      PP(22, "Control " + (c + 1) + " type", 0, 3, "Program controls", { p3: c, p4: 2, labels: CTYPE }),
      PP(22, "Control " + (c + 1) + " range", -63, 63, "Program controls", { p3: c, p4: 3, fmt: signed }));
  }
  // one effect's common settings: P4 numbers
  const FXC = [[0, "On (off = bypassed)", 0, 1], [1, "Input level", 0, 127], [2, "Output level", 0, 127], [3, "Pan", -63, 63, { fmt: panName }],
    [6, "Output", 0, 5, { labels: FXOUT }], [7, "Width", -126, 0, { fmt: String }]];

  const NOTE = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"];
  const noteName = (k) => NOTE[k % 12] + (Math.floor(k / 12) - 2);   // Yamaha numbering: 60 = C3
  const BE = (d, o, n) => { let v = 0; for (let k = 0; k < n; k++) v = v * 256 + d[o + k]; return v; };
  function readParam(p, block) {
    if (p.bit !== undefined) return (block[p.off] >> p.bit) & 1;
    if (p.bits !== undefined) return (block[p.off] >> p.bits) & 3;
    const n = T[p.type], v = BE(block, p.off, n);
    if (p.type === "SC") return s8(v);
    return v;
  }
  function writeParam(p, block, v) {
    if (p.bit !== undefined) { block[p.off] = (block[p.off] & ~(1 << p.bit)) | ((v & 1) << p.bit); return; }
    if (p.bits !== undefined) { block[p.off] = (block[p.off] & 0x3f) | ((v & 3) << 6); return; }
    const n = T[p.type];
    for (let k = n - 1; k >= 0; k--) { block[p.off + k] = v & 255; v = Math.floor(v / 256); }
    if (p.both !== undefined) for (let k = 0; k < n; k++) block[p.both + k] = block[p.off + k];
  }

  // ================= the sampler's memory, as far as the editor knows it =================
  const S = { objects: [], programs: new Map(), samples: new Map(), banks: new Map(), pparams: new Map(), prog: null, sel: null };
  // samples: name -> {block (224 B), wave, data (whole dump)}; banks: name -> {block, enable [3 x u32], members: [names]}
  // programs: number -> {name, entries: [{name, type, ee (56 B)}]}
  async function readAll() {
    ui.status("Reading the sampler's memory…", true);
    await identify();
    const d = await requestBulk("OL", "Object List");
    S.objects = [];
    for (let k = 0; k + 17 <= d.length; k += 17) S.objects.push({ type: d[k], name: trimName(dec(d.subarray(k + 1, k + 17))) });
    S.samples.clear(); S.banks.clear(); S.programs.clear(); S.pparams.clear();
    // programs that have something under them in the list, in their order
    const used = [];
    S.objects.forEach((o, i) => { if (o.type === 20 && S.objects[i + 1] && S.objects[i + 1].type !== 20) used.push(o.name); });
    for (const n of used) await readProgram(n);
    for (let i = 1; i <= 128; i++) { const n = String(i).padStart(3, "0"); if (!S.programs.has(n)) S.programs.set(n, { name: "", entries: [], empty: true }); }
    if (!S.prog) S.prog = used[0] || "001";
    await loadProgramObjects(S.prog);
    ui.status("", false);
    ui.render();
  }
  async function readProgram(n) {
    const d = await requestBulk("PG", n);
    const count = BE(d, 94, 2), entries = [];
    for (let k = 0; k < count; k++) {
      const e = d.slice(408 + 56 * k, 408 + 56 * (k + 1));
      entries.push({ name: trimName(dec(e.subarray(0, 16))), type: e[20], ee: e });
    }
    S.programs.set(n, { name: trimName(dec(d.subarray(64, 72))), entries, level: d[83], transpose: s8(d[86]) });
  }
  async function readSample(name, force) {
    if (!force && S.samples.has(name)) return S.samples.get(name);
    const d = await requestBulk("SP", name);
    const s = { block: d.slice(112, 336), wave: trimName(dec(d.subarray(64, 80))), stereo: d[80] !== 0, data: d };
    S.samples.set(name, s); return s;
  }
  async function readBank(name, force) {
    if (!force && S.banks.has(name)) return S.banks.get(name);
    const d = await requestBulk("SB", name);
    const n = d[304], members = [];
    for (let k = 0; k < n; k++) members.push(trimName(dec(d.subarray(312 + 20 * k, 312 + 20 * k + 16))));
    const b = { block: d.slice(64, 288), enable: [BE(d, 288, 4), BE(d, 292, 4), BE(d, 296, 4)], members };
    S.banks.set(name, b);
    for (const m of members) await readSample(m);
    return b;
  }
  async function loadProgramObjects(n) {
    const p = S.programs.get(n); if (!p) return;
    for (const e of p.entries) { if (e.type === 17) await readBank(e.name); else await readSample(e.name); }
  }
  const bankEnabled = (b, p2) => !!(b && (b.enable[p2 >> 5] >>> (p2 & 31)) & 1);

  // the zones of a program: one per sample, a bank's members each their own; the program's key / velocity limits applied
  function zones(n) {
    const p = S.programs.get(n), out = [];
    if (!p) return out;
    p.entries.forEach((e, idx) => {
      const lim = { kl: e.ee[31], kh: e.ee[30], vl: e.ee[34], vh: e.ee[33] };
      const one = (sname, bank) => {
        const s = S.samples.get(sname); if (!s) return;
        const src = (p2) => (bank && bankEnabled(S.banks.get(bank), p2) ? S.banks.get(bank).block : s.block);
        const orig = src(6)[46];
        let kh = src(10)[58], kl = s8(src(11)[59]);
        if (kh === 128) kh = orig; if (kl < 0) kl = orig;
        const vh = src(37)[114], vl = src(38)[115];
        out.push({ idx, entry: e, sample: sname, bank, orig, k0: Math.max(kl, lim.kl), k1: Math.min(kh, lim.kh), v0: Math.max(vl, lim.vl), v1: Math.min(vh, lim.vh),
          raw: { kl, kh, vl, vh }, lim });
      };
      if (e.type === 17) { const b = S.banks.get(e.name); if (b) b.members.forEach((m) => one(m, e.name)); }
      else one(e.name, null);
    });
    return out;
  }

  // ================= edits =================
  // a sample parameter of a zone: the bank's value when the bank overrides it, else the sample's
  async function setParam(z, p, v) {
    const bank = z.bank && bankEnabled(S.banks.get(z.bank), p.p2) ? z.bank : null;
    const obj = bank ? S.banks.get(bank) : S.samples.get(z.sample);
    let raw = v;
    if (p.bit !== undefined || p.bits !== undefined) raw = v;
    writeParam(p, obj.block, v);
    const size = p.bit !== undefined || p.bits !== undefined ? 1 : T[p.type];
    const addr = [2, p.p2]; if (p.sub !== undefined) addr.push(p.sub); if (p.sub2 !== undefined) addr.push(p.sub2);
    const bytes = [...objSelect(bank || z.sample, bank ? 17 : 16), ...objEdit(addr, raw & (size === 4 ? 0xffffffff : (1 << (8 * size)) - 1), size)];
    if (p.both !== undefined) bytes.push(...objEdit([2, p.p2, 1], raw & ((1 << (8 * size)) - 1), size));   // the R side of a stereo sample too
    await job(async () => { midi(bytes); await sleep(30); });
  }
  async function setEasy(progNo, idx, e, v) {
    const entry = S.programs.get(progNo).entries[idx];
    entry.ee[e.off] = v & 255;
    await job(async () => { midi([...objSelect(progNo, 20), ...objEdit([2, Math.floor(idx / 100), idx % 100, e.p4, 0], v & 255, 1)]); await sleep(30); });
  }
  // ---- program-wide settings and effects: read with parameter requests (a batch at a time), changed with object edits (P1 = 1) ----
  const pkey = (P) => P.join(",");
  const pAddr = (p) => [1, p.p2, p.p3 || 0, p.p4 || 0, 0, 0];
  const nfx = () => (model === "0475" ? 6 : 3);
  async function requestParams(progNo, list) {             // [[P(6), signed], ...] -> Map "P" -> value
    const out = new Map();
    for (let i = 0; i < list.length; i += 12) {
      const part = list.slice(i, i + 12);
      const ws = part.map(([P, sg]) => waitFor((m) => m[1] === 0x43 && m[3] === 0x58 && m[4] === 1 && P.every((x, k) => m[5 + k] === x), 2500).then((m) => {
        const d = m.subarray(11, m.length - 1), n = d.length >> 1; let v = 0;
        for (let k = 0; k < n; k++) v = v * 256 + ((d[2 * k] << 4) | d[2 * k + 1]);
        if (sg && v >= 2 ** (8 * n - 1)) v -= 2 ** (8 * n);
        out.set(pkey(P), v);
      }, () => {}));
      midi([...objSelect(progNo, 20), ...part.flatMap(([P]) => [0xF0, 0x43, 0x30, 0x58, 0x01, ...P, 0xF7])]);
      await Promise.all(ws);
    }
    return out;
  }
  async function readFxParams(progNo, e, type) {
    const t = FX.types[type] || FX.types[0];
    const v = await requestParams(progNo, t[1].map((p, k) => (p ? [[1, 21, e, 5, k, 0], true] : null)).filter(Boolean));
    return t[1].map((p, k) => (p ? v.get(pkey([1, 21, e, 5, k, 0])) : undefined));
  }
  async function readProgramParams(progNo) {
    const list = PROG.filter((p) => !(p.a5000 || p.b) || model === "0475").map((p) => [pAddr(p), p.signed]);
    for (let e = 0; e < nfx(); e++) { list.push([[1, 21, e, 4, 0, 0], false]); FXC.forEach(([p4, , min]) => list.push([[1, 21, e, p4, 0, 0], min < 0])); }
    const v = await requestParams(progNo, list), pp = { v, fx: [] };
    for (let e = 0; e < nfx(); e++) pp.fx.push(await readFxParams(progNo, e, v.get(pkey([1, 21, e, 4, 0, 0])) | 0));
    S.pparams.set(progNo, pp);
    return pp;
  }
  async function setProgParam(progNo, P, value, size) {
    const pp = S.pparams.get(progNo); if (pp) pp.v.set(pkey(P), value);
    await job(async () => { midi([...objSelect(progNo, 20), ...objEdit(P, value, size)]); await sleep(30); });
  }
  async function setFxParam(progNo, e, k, value) {
    const pp = S.pparams.get(progNo); if (pp) pp.fx[e][k] = value;
    await job(async () => { midi([...objSelect(progNo, 20), ...objEdit([1, 21, e, 5, k, 0], value, 2)]); await sleep(30); });
  }
  async function setFxType(progNo, e, type) {           // the sampler loads the type's own settings: read them back
    await job(async () => {
      midi([...objSelect(progNo, 20), ...objEdit([1, 21, e, 4, 0, 0], type, 1)]); await sleep(300);
      const pp = S.pparams.get(progNo); pp.v.set(pkey([1, 21, e, 4, 0, 0]), type);
      pp.fx[e] = await readFxParams(progNo, e, type);
    });
  }
  async function link(progNo, name, type, on) {
    await job(async () => {
      const before = S.programs.get(progNo).entries.length;
      midi(objLink(progNo, 20, name, type, on)); await sleep(250);
      await readProgram(progNo); await loadProgramObjects(progNo);
      if (on && S.programs.get(progNo).entries.length === before)
        ui.status("The sampler did not add " + name + " to this program. A sample that belongs to a bank goes in with its bank.", false);
      else ui.status("", false);
    });
    ui.render();
  }

  // ================= WAV / AIFF in =================
  function parseAudio(buf) {
    const v = new DataView(buf), tag = (o) => String.fromCharCode(v.getUint8(o), v.getUint8(o + 1), v.getUint8(o + 2), v.getUint8(o + 3));
    let ch = 1, rate = 44100, bits = 16, fmt = 1, data = null, le = true, loop = null, float = false;
    if (tag(0) === "RIFF" && tag(8) === "WAVE") {
      for (let o = 12; o + 8 <= v.byteLength;) {
        const id = tag(o), n = v.getUint32(o + 4, true), b = o + 8;
        if (id === "fmt ") { fmt = v.getUint16(b, true); ch = v.getUint16(b + 2, true); rate = v.getUint32(b + 4, true); bits = v.getUint16(b + 14, true); if (fmt === 0xFFFE) fmt = v.getUint16(b + 24, true); float = fmt === 3; }
        else if (id === "data") data = [b, Math.min(n, v.byteLength - b)];
        else if (id === "smpl" && v.getUint32(b + 28, true) > 0) loop = [v.getUint32(b + 36 + 8, true), v.getUint32(b + 36 + 12, true)];
        o = b + n + (n & 1);
      }
    } else if (tag(0) === "FORM" && (tag(8) === "AIFF" || tag(8) === "AIFC")) {
      le = false;
      for (let o = 12; o + 8 <= v.byteLength;) {
        const id = tag(o), n = v.getUint32(o + 4, false), b = o + 8;
        if (id === "COMM") {
          ch = v.getUint16(b, false); bits = v.getUint16(b + 6, false);
          const e = v.getUint16(b + 8, false) & 0x7fff, m = v.getUint32(b + 10, false);
          rate = Math.round(m * Math.pow(2, e - 16383 - 31));
          if (tag(8) === "AIFC" && n >= 22) { const c = tag(b + 18); if (c === "sowt") le = true; if (c === "fl32" || c === "FL32") float = true; }
        } else if (id === "SSND") { const off = v.getUint32(b, false); data = [b + 8 + off, n - 8 - off]; }
        o = b + n + (n & 1);
      }
    } else throw new Error("not a WAV or AIFF file");
    if (!data) throw new Error("no sound in the file");
    // mono stays mono; two channels or more give a stereo sample from the first two (left, right)
    const bps = bits >> 3, frames = Math.floor(data[1] / (bps * ch)), outs = [new Int16Array(frames)];
    if (ch >= 2) outs.push(new Int16Array(frames));
    for (let f = 0; f < frames; f++) {
      for (let c = 0; c < Math.min(ch, 2); c++) {
        const o = data[0] + (f * ch + c) * bps;
        let x;
        if (float) x = bps === 8 ? v.getFloat64(o, le) : v.getFloat32(o, le);
        else if (bps === 1) x = (v.getUint8(o) - 128) / 128;
        else if (bps === 2) x = v.getInt16(o, le) / 32768;
        else if (bps === 3) { const b0 = v.getUint8(o), b1 = v.getUint8(o + 1), b2 = v.getUint8(o + 2); let s = le ? (b2 << 16) | (b1 << 8) | b0 : (b0 << 16) | (b1 << 8) | b2; if (s & 0x800000) s -= 0x1000000; x = s / 8388608; }
        else x = v.getInt32(o, le) / 2147483648;
        outs[c][f] = Math.max(-32768, Math.min(32767, Math.round(x * 32767)));
      }
    }
    if (rate > 65535) throw new Error("sampling rate above 65,535 Hz");
    return { channels: outs, rate, loop };
  }
  // ---- files in through an emulated disk: the firmware's own import (DISK, Import) reads them over SCSI in a moment, where SysEx
  // would take seconds per second of sound (FINDINGS 22).  The editor writes the files as 16-bit WAVs on a FAT16 volume, the
  // emulator puts it on a free SCSI id, a key script mounts it and imports each file, and SysEx then puts the new samples into
  // the program and maps them.  The sampler names a sample after its file's 8.3 name, so the names are 8 characters.
  function wavBytes(a) {
    const ch = a.channels.length, n = a.channels[0].length, smpl = a.loop ? 68 : 0, size = 44 + 2 * ch * n + (smpl ? smpl + 8 : 0);
    const buf = new ArrayBuffer(size), v = new DataView(buf), tag = (o, t) => { for (let k = 0; k < 4; k++) v.setUint8(o + k, t.charCodeAt(k)); };
    tag(0, "RIFF"); v.setUint32(4, size - 8, true); tag(8, "WAVE");
    tag(12, "fmt "); v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, ch, true); v.setUint32(24, a.rate, true);
    v.setUint32(28, a.rate * 2 * ch, true); v.setUint16(32, 2 * ch, true); v.setUint16(34, 16, true);
    let o = 36;
    if (smpl) {
      tag(o, "smpl"); v.setUint32(o + 4, smpl, true); v.setUint32(o + 8 + 12, Math.round(1e9 / a.rate), true); v.setUint32(o + 8 + 16, 60, true);
      v.setUint32(o + 8 + 28, 1, true); v.setUint32(o + 8 + 44, 0, true); v.setUint32(o + 8 + 48, a.loop[0], true); v.setUint32(o + 8 + 52, a.loop[1], true);
      o += 8 + smpl;
    }
    tag(o, "data"); v.setUint32(o + 4, 2 * ch * n, true); o += 8;
    for (let i = 0; i < n; i++) for (let c = 0; c < ch; c++, o += 2) v.setInt16(o, a.channels[c][i], true);
    return new Uint8Array(buf);
  }
  function shortName(file, taken) {
    let base = file.name.replace(/\.[^.]*$/, "").toUpperCase().replace(/[^A-Z0-9_\-]/g, "").slice(0, 8) || "SAMPLE";
    let n = base, k = 2;
    while (taken.has(n.toLowerCase())) { const suf = "_" + k++; n = base.slice(0, 8 - suf.length) + suf; }
    taken.add(n.toLowerCase());
    return n;
  }
  let pending = {};                                     // replies from the emulator the import waits for
  const expect = (cmd, ms) => new Promise((resolve, reject) => { const t = setTimeout(() => { delete pending[cmd]; reject(new Error("the emulator did not answer (" + cmd + ")")); }, ms); pending[cmd] = (arg) => { clearTimeout(t); delete pending[cmd]; resolve(arg); }; });
  async function importFiles(files, progNo, key) {
    if (!L.uploadDisk || !window.ASeriesVDisk) throw new Error("this page's client cannot make disks");
    const taken = new Set(S.objects.map((o) => o.name.toLowerCase())), items = [];
    for (const f of files) {
      const a = parseAudio(await f.arrayBuffer());
      items.push({ file: f, a, name: shortName(f, taken), bytes: wavBytes(a) });
    }
    ui.status("Bringing in " + items.length + (items.length === 1 ? " file…" : " files…"), true);
    const idw = expect("ed-free-id", 3000); L.send("ed-free-id"); const id = +(await idw);
    if (!(id > 0)) throw new Error("no free SCSI id for the transfer disk (ids 2, 3, 5 and 6 are in use)");
    const vol = window.ASeriesVDisk.fromFiles(items.map((it) => ({ name: it.name + ".WAV", data: it.bytes })), "A4K EDITOR", undefined, true);
    const att = expect("scsi-in", 30000); L.uploadDisk(id, "A4K-EDITOR.img", vol.image); await att;
    try {
      // DISK, Disk page: the id, mount off and on (the firmware reads the new disk); Import page: the last drive (the transfer disk has the
      // highest id that is mounted), the file list from its top, then each file: knob 4 IMPORT, knob 5 YES
      // T:page:KEY presses KEY until the page shows (F5 and F6 switch between two pages each); C:ImportFile:KNOB5 answers YES only
      // when the question is on the screen
      const steps = ["DISK", "W400", "T:Disk:F5", "E1:-24", "W500", "E1:" + id, "W250", "E2:-1", "W700", "E2:1", "W1500", "T:Import:F6", "W400",
        "E1:8", "W500", "E3:-40", "W600", "U:ImportLabel:E3:1", "W250"];   // the first file (past "<Current Dir>" when the view shows it)
      items.forEach((it, i) => steps.push(...(i ? ["E3:1", "W250"] : []), "KNOB4", "C:ImportFile:KNOB5:3000", "W" + (300 + Math.round(it.bytes.length / 1000))));
      steps.push("PLAY", "W400");
      const done = expect("ed-keys-done", 30000 + 8000 * items.length); L.send("ed-keys " + steps.join(","));
      const res = await done;
      if (/^fail/.test(res)) throw new Error(res === "fail ImportFile" ? "the sampler did not ask to import a file: is the disk mounted?" : "the sampler's " + res.slice(5) + " page did not come up");
      // into the program, mapped: one file over the keyboard with its root where it was dropped, several one key each from there
      await job(async () => {
        const ol = await requestBulk("OL", "Object List");
        const have = new Set(); for (let k = 0; k + 17 <= ol.length; k += 17) have.add(trimName(dec(ol.subarray(k + 1, k + 17))).toLowerCase());
        const missing = items.filter((it) => !have.has(it.name.toLowerCase()));
        if (missing.length) throw new Error("the sampler did not import " + missing.map((m) => m.name).join(", ") + " (is it on a DISK page with a box open?)");
        items.forEach((it) => S.objects.push({ type: 16, name: it.name }));
        for (let i = 0; i < items.length; i++) {
          const it = items[i], k = Math.min(127, key + i), lo = items.length === 1 ? 0 : k, hi = items.length === 1 ? 127 : k;
          midi(objLink(progNo, 20, it.name, 16, true)); await sleep(150);
          midi([...objSelect(it.name, 16), ...objEdit([2, 6, 0], k, 1), ...objEdit([2, 6, 1], k, 1), ...objEdit([2, 11], lo, 1), ...objEdit([2, 10], hi, 1)]);
          await sleep(60);
        }
        await readProgram(progNo);
        for (const it of items) await readSample(it.name, true);
        await loadProgramObjects(progNo);
      });
    } finally {                                         // the transfer disk goes once it is read: MOUNT off on the Disk page, then off the bus
      try {
        const off = expect("ed-keys-done", 20000);
        L.send("ed-keys " + ["DISK", "W400", "T:Disk:F5", "W400", "E1:-24", "W500", "E1:" + id, "W250", "E2:-1", "W700", "PLAY", "W400"].join(","));
        await off;
      } catch (e) {}
      L.send("scsi-out " + id);
    }
    ui.status("", false);
    return items.map((it) => it.name);
  }

  // ================= the page =================
  let ui = null;
  function build() {
    const fontLink = document.createElement("link");
    fontLink.rel = "stylesheet"; fontLink.href = "https://fonts.googleapis.com/css2?family=Jost:wght@400;500;600&family=Staatliches&display=swap";
    document.head.appendChild(fontLink);
    const css = document.createElement("style");
    css.textContent = `
#a4kEd{--paper:#F7F7F4;--ink:#141414;--rule:#D9D9D3;--red:#D52A1E;--yellow:#F2BF1D;--blue:#1E4FA3;--mute:#6B6B66;
  font:14px/1.45 Jost,Futura,"Century Gothic","Avenir Next",system-ui,sans-serif;color:var(--ink);background:var(--paper);
  max-width:1600px;margin:6px auto 96px;padding:28px 32px 36px;box-sizing:border-box;border-top:6px solid var(--ink)}
#a4kEd *{box-sizing:border-box}
#a4kEd h2,#a4kEd h3,#a4kEd .zinfo b{font-family:Staatliches,Bahnschrift,"DIN Condensed",Impact,sans-serif;font-weight:400;letter-spacing:.04em}
#a4kEd h2{font-size:34px;line-height:1;margin:0;display:flex;align-items:center;gap:14px}
#a4kEd .mark{display:inline-flex;gap:5px;align-items:center}
#a4kEd .mark i{display:block;width:14px;height:14px}
#a4kEd .m-c{border-radius:50%;background:var(--red)} #a4kEd .m-q{background:var(--blue)}
#a4kEd .m-t{width:0!important;height:0!important;border-left:8px solid transparent;border-right:8px solid transparent;border-bottom:14px solid var(--yellow)}
#a4kEd header{display:flex;align-items:center;justify-content:space-between;gap:16px;flex-wrap:wrap;margin-bottom:22px}
#a4kEd button{font:inherit;font-weight:500;border:2px solid var(--ink);background:var(--paper);color:var(--ink);padding:6px 16px;cursor:pointer;border-radius:0}
#a4kEd button.primary{background:var(--ink);color:var(--paper)}
#a4kEd button:hover{background:var(--yellow);color:var(--ink)}
#a4kEd button:focus-visible,#a4kEd input:focus-visible,#a4kEd select:focus-visible{outline:3px solid var(--blue);outline-offset:2px}
#a4kEd .status{color:var(--mute);min-height:20px}
#a4kEd .status.busy::before{content:"";display:inline-block;width:9px;height:9px;border-radius:50%;background:var(--red);margin-right:8px;animation:a4kPulse 1s infinite alternate}
@keyframes a4kPulse{to{opacity:.25}}
@media (prefers-reduced-motion:reduce){#a4kEd .status.busy::before{animation:none}}
#a4kEd .grid{display:grid;grid-template-columns:260px minmax(0,1fr);gap:28px}
#a4kEd .lib h3,#a4kEd .main h3{font-size:20px;margin:0 0 8px;display:flex;align-items:center;gap:8px}
#a4kEd .lib h3 i{width:10px;height:10px;display:inline-block}
#a4kEd .lib section{margin-bottom:22px}
#a4kEd .list{max-height:260px;overflow:auto;border-top:2px solid var(--ink)}
#a4kEd .item{padding:5px 8px;border-bottom:1px solid var(--rule);cursor:grab;display:flex;justify-content:space-between;gap:8px;user-select:none}
#a4kEd .item:hover{background:#fff}
#a4kEd .item.on{background:var(--ink);color:var(--paper)}
#a4kEd .item small{color:var(--mute)} #a4kEd .item.on small{color:#bbb}
#a4kEd .progsel{display:flex;gap:10px;align-items:center;margin-bottom:12px;flex-wrap:wrap}
#a4kEd select,#a4kEd input[type=number]{font:inherit;border:2px solid var(--ink);background:#fff;padding:4px 6px;border-radius:0}
#a4kEd .map{position:relative;height:240px;background:#fff;border:2px solid var(--ink);overflow:hidden}
#a4kEd .map.drop{outline:4px solid var(--yellow);outline-offset:-4px}
#a4kEd .map .vgrid{position:absolute;left:0;right:0;border-top:1px dashed var(--rule)}
#a4kEd .map .oct{position:absolute;top:0;bottom:0;border-left:1px solid var(--rule)}
#a4kEd .zone{position:absolute;mix-blend-mode:multiply;cursor:move;border:2px solid var(--ink);display:flex;align-items:flex-start;overflow:visible}
#a4kEd .zone span{font-size:12px;padding:1px 4px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:100%;background:rgba(255,255,255,.75);pointer-events:none}
#a4kEd .zone.s{background:rgba(30,79,163,.30)} #a4kEd .zone.b{background:rgba(242,191,29,.45)}
#a4kEd .zone.sel{border-color:var(--red);border-width:3px;z-index:3}
#a4kEd .zone .edh{position:absolute;background:transparent;display:block;z-index:2}
#a4kEd .zone .edh-l,#a4kEd .zone .edh-r{top:-2px;bottom:-2px;width:9px;cursor:ew-resize} #a4kEd .zone .edh-l{left:-3px} #a4kEd .zone .edh-r{right:-3px}
#a4kEd .zone .edh-t,#a4kEd .zone .edh-b{left:6px;right:6px;height:8px;cursor:ns-resize} #a4kEd .zone .edh-t{top:-3px} #a4kEd .zone .edh-b{bottom:-3px}
#a4kEd .zone.sel .edh:hover{background:rgba(213,42,30,.25)}
#a4kEd .root{position:absolute;bottom:0;width:0;height:0;border-left:5px solid transparent;border-right:5px solid transparent;border-bottom:8px solid var(--red);pointer-events:none}
#a4kEd .keys{position:relative;height:56px;border:2px solid var(--ink);border-top:0;background:#fff;cursor:pointer;touch-action:none}
#a4kEd .keys div{position:absolute;top:0;bottom:0;border-right:1px solid var(--rule)}
#a4kEd .keys div.k{background:var(--ink);bottom:40%;border:0}
#a4kEd .keys div.hit{background:var(--yellow)!important}
#a4kEd .axis{display:flex;justify-content:space-between;color:var(--mute);font-size:12px;margin-top:4px}
#a4kEd .tabs{display:flex;gap:0;margin:26px 0 0;border-bottom:2px solid var(--ink);flex-wrap:wrap}
#a4kEd .tabs button{border:0;border-right:1px solid var(--rule);padding:8px 16px;background:transparent}
#a4kEd .tabs button.on{background:var(--ink);color:var(--paper)}
#a4kEd .tabs .tg{font-family:Staatliches,Bahnschrift,"DIN Condensed",Impact,sans-serif;font-size:15px;letter-spacing:.06em;padding:9px 12px 0 0;color:var(--mute)}
#a4kEd .tabs .tg.p{padding-left:10px;border-left:6px solid var(--red)}
#a4kEd .row select{grid-column:1/3;width:100%}
#a4kEd .row.sel{grid-template-columns:1fr}
#a4kEd .fx{grid-column:1/-1;display:grid;grid-template-columns:repeat(auto-fill,minmax(230px,1fr));gap:2px 28px;padding:16px 0 22px;border-top:2px solid var(--ink)}
#a4kEd .fx:first-child{border-top:0;padding-top:0}
#a4kEd .fxhead{grid-column:1/-1;display:flex;align-items:center;gap:14px;flex-wrap:wrap}
#a4kEd .fxhead h3{font-size:22px;margin:0;display:flex;align-items:center;gap:8px}
#a4kEd .fxhead h3 i{width:12px;height:12px;display:inline-block;border-radius:50%;background:var(--red)}
#a4kEd .fxhead select{font-size:15px;min-width:220px}
#a4kEd .fxhead.off h3{color:var(--mute)}
#a4kEd .pnote{grid-column:1/-1;color:var(--mute);font-size:13px;padding-top:4px}
#a4kEd .params{display:grid;grid-template-columns:repeat(auto-fill,minmax(230px,1fr));gap:2px 28px;padding-top:14px}
#a4kEd .row{display:grid;grid-template-columns:1fr 64px;gap:4px 10px;align-items:center;padding:6px 0;border-bottom:1px solid var(--rule)}
#a4kEd .row label{font-size:13px}
#a4kEd .row output{text-align:right;font-variant-numeric:tabular-nums}
#a4kEd .row input[type=range]{grid-column:1/3;width:100%;accent-color:var(--blue);margin:0}
#a4kEd .row.bank label::after{content:" (bank)";color:var(--yellow)}
#a4kEd .zinfo{display:flex;gap:16px;align-items:baseline;flex-wrap:wrap;margin-top:16px}
#a4kEd .zinfo b{font-size:24px}
#a4kEd .empty{padding:44px 20px;text-align:center;color:var(--mute)}
#a4kEd .drophint{color:var(--mute);font-size:13px;margin-top:6px}
@media (max-width:900px){#a4kEd .grid{grid-template-columns:1fr}#a4kEd{padding:20px 16px}}
`;
    document.head.appendChild(css);
    const root = document.createElement("section");
    root.id = "a4kEd";
    root.innerHTML = `
<header><h2><span class="mark"><i class="m-c"></i><i class="m-q"></i><i class="m-t"></i></span>Programs and samples</h2>
<div style="display:flex;gap:10px;align-items:center"><span class="status" id="edStatus">Read the sampler's memory to start.</span>
<button class="primary" id="edRead">Read memory</button></div></header>
<div class="grid">
 <div class="lib">
  <section><h3><i style="background:var(--blue)"></i>Samples</h3><div class="list" id="edSamples"></div></section>
  <section><h3><i style="background:var(--yellow)"></i>Sample banks</h3><div class="list" id="edBanks"></div></section>
  <div class="drophint">Drag a sample or a bank onto the keyboard map to put it in the program. Drop WAV or AIFF files there to bring them in.</div>
 </div>
 <div class="main">
  <div class="progsel"><h3 style="margin:0">Program</h3><select id="edProg"></select><span id="edProgInfo" class="status"></span></div>
  <div class="map" id="edMap"></div>
  <div class="keys" id="edKeys" title="Click to play"></div>
  <div class="axis"><span>C-2</span><span>velocity up, keys across</span><span>G8</span></div>
  <div class="zinfo" id="edZone"></div>
  <div class="tabs" id="edTabs"></div>
  <div class="params" id="edParams"></div>
 </div>
</div>`;
    const anchor = document.getElementById("rack");
    let host = anchor; while (host && host.parentElement && host.parentElement !== document.body) host = host.parentElement;
    if (host && host.parentElement === document.body) host.after(root); else document.body.appendChild(root);
    const $ = (id) => root.querySelector("#" + id);
    let tab = "Mapping";
    const GROUPS = ["Mapping", "Pitch", "Filter", "Amplitude", "LFO", "Wave", "Output", "Controls", "In this program"];
    const PTABS = ["Program", "Effects", "Program LFO", "Program controls", "AD input", "MIDI"];

    function status(t, busyNow) { const s = $("edStatus"); s.textContent = t; s.classList.toggle("busy", !!busyNow); }
    $("edRead").onclick = () => job(readAll).catch((e) => status(e.message, false));

    function renderLibrary() {
      const mk = (list, el, type) => {
        el.innerHTML = "";
        list.forEach((name) => {
          const it = document.createElement("div"); it.className = "item"; it.draggable = true;
          it.innerHTML = "<span></span><small></small>"; it.firstChild.textContent = name;
          if (type === 17 && S.banks.has(name)) it.lastChild.textContent = S.banks.get(name).members.length + " samples";
          it.addEventListener("dragstart", (e) => { e.dataTransfer.setData("text/a4k", JSON.stringify({ name, type })); e.dataTransfer.effectAllowed = "copy"; });
          it.onclick = () => audition(name, type);
          el.appendChild(it);
        });
        if (!list.length) el.innerHTML = '<div class="empty" style="padding:14px">None in memory</div>';
      };
      mk([...new Set(S.objects.filter((o) => o.type === 16).map((o) => o.name))].sort(), $("edSamples"), 16);
      mk([...new Set(S.objects.filter((o) => o.type === 17).map((o) => o.name))].sort(), $("edBanks"), 17);
    }
    function renderPrograms() {
      const sel = $("edProg"); sel.innerHTML = "";
      for (const [n, p] of S.programs) { const o = document.createElement("option"); o.value = n; o.textContent = n + (p.name ? "  " + p.name : p.empty ? "" : "  (empty)"); sel.appendChild(o); }
      sel.value = S.prog || "001";
      sel.onchange = () => {
        S.prog = sel.value; S.sel = null; status("Reading program " + S.prog + "…", true);
        job(async () => { await readProgram(S.prog); await loadProgramObjects(S.prog); }).then(() => { status("", false); render(); }, (e) => { status(e.message, false); render(); });
      };
      const p = S.programs.get(S.prog);
      $("edProgInfo").textContent = p && !p.empty ? p.entries.length + (p.entries.length === 1 ? " sample or bank" : " samples and banks") : "";
    }
    // ---- the keyboard map ----
    const map = $("edMap"), keys = $("edKeys");
    const kx = (k) => (k / 128) * 100, vy = (v) => (1 - (v + 1) / 128) * 100;
    function renderMap() {
      map.innerHTML = "";
      for (let v = 32; v < 128; v += 32) { const g = document.createElement("div"); g.className = "vgrid"; g.style.top = vy(v - 1) + "%"; map.appendChild(g); }
      for (let k = 0; k < 128; k += 12) { const g = document.createElement("div"); g.className = "oct"; g.style.left = kx(k) + "%"; map.appendChild(g); }
      const zs = zones(S.prog);
      if (!zs.length) {
        const e = document.createElement("div"); e.className = "empty";
        e.textContent = S.programs.size ? "This program is empty. Drag samples or WAV files here." : "Read the sampler's memory, then pick a program.";
        map.appendChild(e);
      }
      zs.forEach((z) => {
        if (z.k1 < z.k0 || z.v1 < z.v0) return;
        const el = document.createElement("div");
        el.className = "zone " + (z.bank ? "b" : "s") + (S.sel && S.sel.sample === z.sample && S.sel.idx === z.idx ? " sel" : "");
        el.style.left = kx(z.k0) + "%"; el.style.width = kx(z.k1 - z.k0 + 1) + "%";
        el.style.top = vy(z.v1) + "%"; el.style.height = ((z.v1 - z.v0 + 1) / 128) * 100 + "%";
        el.innerHTML = "<span></span>"; el.firstChild.textContent = z.sample;
        el.title = z.sample + (z.bank ? " (bank " + z.bank + ")" : "") + "\nkeys " + noteName(z.k0) + "–" + noteName(z.k1) + ", velocity " + z.v0 + "–" + z.v1;
        ["l", "r", "t", "b"].forEach((h) => { const d = document.createElement("div"); d.className = "edh edh-" + h; d.dataset.h = h; el.appendChild(d); });
        el.addEventListener("pointerdown", (e) => startDrag(e, z, el));
        map.appendChild(el);
        if (S.sel && S.sel.sample === z.sample && S.sel.idx === z.idx) {
          const r = document.createElement("div"); r.className = "root"; r.style.left = "calc(" + kx(z.orig + 0.5) + "% - 5px)"; map.appendChild(r);
        }
      });
    }
    function keyAt(clientX) { const r = map.getBoundingClientRect(); return Math.max(0, Math.min(127, Math.floor(((clientX - r.left) / r.width) * 128))); }
    function velAt(clientY) { const r = map.getBoundingClientRect(); return Math.max(0, Math.min(127, Math.round((1 - (clientY - r.top) / r.height) * 127))); }
    function startDrag(e, z, el) {
      e.preventDefault(); el.setPointerCapture(e.pointerId);
      S.sel = { sample: z.sample, idx: z.idx, bank: z.bank }; renderZone(); renderParams();
      root.querySelectorAll(".zone.sel").forEach((x) => x.classList.remove("sel")); el.classList.add("sel");
      const h = e.target.dataset.h || "move", k0 = keyAt(e.clientX), r = { ...z.raw, orig: z.orig };
      let moved = false;
      const move = (ev) => {
        moved = true;
        const k = keyAt(ev.clientX), v = velAt(ev.clientY);
        if (h === "l") r.kl = Math.min(k, r.kh); else if (h === "r") r.kh = Math.max(k, r.kl);
        else if (h === "t") r.vh = Math.max(v, r.vl); else if (h === "b") r.vl = Math.min(v, r.vh);
        else { const d = Math.max(-z.raw.kl, Math.min(127 - z.raw.kh, k - k0)); r.kl = z.raw.kl + d; r.kh = z.raw.kh + d; r.orig = Math.max(0, Math.min(127, z.orig + d)); }
        el.style.left = kx(Math.max(r.kl, z.lim.kl)) + "%"; el.style.width = kx(Math.min(r.kh, z.lim.kh) - Math.max(r.kl, z.lim.kl) + 1) + "%";
        el.style.top = vy(Math.min(r.vh, z.lim.vh)) + "%"; el.style.height = ((Math.min(r.vh, z.lim.vh) - Math.max(r.vl, z.lim.vl) + 1) / 128) * 100 + "%";
        status(z.sample + ": keys " + noteName(r.kl) + "–" + noteName(r.kh) + ", velocity " + r.vl + "–" + r.vh, false);
      };
      const up = async () => {
        el.removeEventListener("pointermove", move); el.removeEventListener("pointerup", up);
        if (!moved) return;
        const byP = (p2, off) => SAMPLE.find((p) => p.p2 === p2 && p.off === off);
        const edits = [];
        if (r.kl !== z.raw.kl) edits.push([byP(11, 59), r.kl]);
        if (r.kh !== z.raw.kh) edits.push([byP(10, 58), r.kh]);
        if (r.vl !== z.raw.vl) edits.push([byP(38, 115), r.vl]);
        if (r.vh !== z.raw.vh) edits.push([byP(37, 114), r.vh]);
        if (r.orig !== z.orig) edits.push([byP(6, 46), r.orig]);
        for (const [p, v] of edits) await setParam(z, p, v);
        // a program limit narrower than the new range would hide it: widen the limit to the range
        const prog = S.programs.get(S.prog), e2 = prog.entries[z.idx];
        if (e2.type === 16) {
          const ez = (p4) => EASY.find((x) => x.p4 === p4);
          if (e2.ee[31] > r.kl) await setEasy(S.prog, z.idx, ez(8), r.kl);
          if (e2.ee[30] < r.kh) await setEasy(S.prog, z.idx, ez(7), r.kh);
          if (e2.ee[34] > r.vl) await setEasy(S.prog, z.idx, ez(11), r.vl);
          if (e2.ee[33] < r.vh) await setEasy(S.prog, z.idx, ez(10), r.vh);
        }
        status("", false); render();
      };
      el.addEventListener("pointermove", move); el.addEventListener("pointerup", up);
    }
    map.addEventListener("dragover", (e) => { e.preventDefault(); map.classList.add("drop"); });
    map.addEventListener("dragleave", () => map.classList.remove("drop"));
    map.addEventListener("drop", async (e) => {
      e.preventDefault(); map.classList.remove("drop");
      if (!S.programs.size) { status("Read the sampler's memory first.", false); return; }
      const key = keyAt(e.clientX), lib = e.dataTransfer.getData("text/a4k");
      try {
        if (lib) { const o = JSON.parse(lib); status("Adding " + o.name + "…", true); await link(S.prog, o.name, o.type, true); return; }
        const files = [...e.dataTransfer.files].filter((f) => /\.(wav|wave|aif|aiff|aifc)$/i.test(f.name));
        if (!files.length) { status("Drop WAV or AIFF files.", false); return; }
        await importFiles(files, S.prog, key);
        renderLibrary(); render();
      } catch (err) { status(err.message, false); }
    });
    // ---- the keyboard: plays the program (MIDI channel 1 = the basic channel by default) ----
    function renderKeys() {
      keys.innerHTML = "";
      for (let k = 0; k < 128; k++) {
        const d = document.createElement("div"), black = [1, 3, 6, 8, 10].includes(k % 12);
        d.className = black ? "k" : ""; d.style.left = kx(k) + "%"; d.style.width = kx(1) + "%"; if (black) d.style.zIndex = 1;
        keys.appendChild(d);
      }
    }
    let held = -1;
    const play = (k, on) => { L.send("midi " + (on ? "90 " : "80 ") + k.toString(16) + (on ? " 64" : " 00")); };
    keys.addEventListener("pointerdown", (e) => {
      const r = keys.getBoundingClientRect(), k = Math.max(0, Math.min(127, Math.floor(((e.clientX - r.left) / r.width) * 128)));
      keys.setPointerCapture(e.pointerId); held = k; play(k, true); keys.children[k].classList.add("hit");
    });
    const release = () => { if (held >= 0) { play(held, false); keys.children[held].classList.remove("hit"); held = -1; } };
    keys.addEventListener("pointerup", release); keys.addEventListener("pointercancel", release);
    function audition(name, type) {
      S.sel = null;
      const zs = zones(S.prog).filter((z) => z.sample === name || z.bank === name);
      if (zs.length) { S.sel = { sample: zs[0].sample, idx: zs[0].idx, bank: zs[0].bank }; render(); }
    }
    // ---- the selected zone and its parameters ----
    function currentZone() { if (!S.sel) return null; return zones(S.prog).find((z) => z.sample === S.sel.sample && z.idx === S.sel.idx) || null; }
    function renderZone() {
      const z = currentZone(), el = $("edZone"); el.innerHTML = "";
      if (!z) return;
      const b = document.createElement("b"); b.textContent = z.sample; el.appendChild(b);
      const t = document.createElement("span");
      t.textContent = (z.bank ? "in bank " + z.bank + ", " : "") + "keys " + noteName(z.k0) + "–" + noteName(z.k1) + ", velocity " + z.v0 + "–" + z.v1 + ", root " + noteName(z.orig);
      el.appendChild(t);
      const rm = document.createElement("button"); rm.textContent = z.bank ? "Remove bank from program" : "Remove from program";
      rm.onclick = () => { const e = S.programs.get(S.prog).entries[z.idx]; S.sel = null; link(S.prog, e.name, e.type, false); };
      el.appendChild(rm);
    }
    function renderTabs() {
      const el = $("edTabs"); el.innerHTML = "";
      const group = (title, list, cls) => {
        const t = document.createElement("span"); t.className = "tg" + (cls ? " " + cls : ""); t.textContent = title; el.appendChild(t);
        list.forEach((g) => { const b = document.createElement("button"); b.textContent = g; if (g === tab) b.className = "on"; b.onclick = () => { tab = g; renderTabs(); renderParams(); }; el.appendChild(b); });
      };
      group("Sample", GROUPS); const br = document.createElement("span"); br.style.flexBasis = "100%"; el.appendChild(br); group("Whole program", PTABS, "p");
    }
    function control(label, value, min, max, note, onSet, cls, opt) {
      const row = document.createElement("div"); row.className = "row" + (cls ? " " + cls : "");
      const id = "ed" + Math.random().toString(36).slice(2);
      if (opt && opt.labels) {                                 // a choice between names
        row.classList.add("sel");
        const lab = document.createElement("label"), s = document.createElement("select");
        lab.textContent = label; lab.htmlFor = id; s.id = id;
        for (let v = min; v <= max; v++) { const o = document.createElement("option"); o.value = v; o.textContent = opt.labels[v] !== undefined ? opt.labels[v] : String(v); s.appendChild(o); }
        if (value === undefined || value < min || value > max) { const o = document.createElement("option"); o.value = value; o.textContent = value === undefined ? "?" : String(value); s.prepend(o); }
        s.value = value; s.onchange = () => onSet(+s.value);
        row.append(lab, s); return row;
      }
      row.innerHTML = '<label></label><output></output><input type="range">';
      const [lab, out, rng] = row.children;
      lab.textContent = label; lab.htmlFor = id; rng.id = id;
      rng.min = min; rng.max = max; rng.value = value === undefined ? min : value; rng.step = 1;
      const show = (v) => { out.textContent = v === undefined ? "?" : note ? noteName(+v) : opt && opt.fmt ? opt.fmt(+v) : String(v); };
      show(value);
      if (min === 0 && max === 1) {                       // a switch
        rng.remove(); out.remove();
        const c = document.createElement("input"); c.type = "checkbox"; c.id = id; c.checked = !!value; c.style.justifySelf = "end"; c.style.accentColor = "var(--red)";
        c.onchange = () => onSet(c.checked ? 1 : 0); row.appendChild(c); return row;
      }
      if (max - min > 100000) { rng.remove(); const n = document.createElement("input"); n.type = "number"; n.min = min; n.max = max; n.value = value; n.id = id; n.style.gridColumn = "1/3"; n.onchange = () => onSet(Math.max(min, Math.min(max, +n.value))); row.appendChild(n); out.remove(); }
      else { rng.oninput = () => show(rng.value); rng.onchange = () => onSet(+rng.value); }
      return row;
    }
    function renderParams() {
      const el = $("edParams"); el.innerHTML = "";
      if (PTABS.includes(tab)) { renderProgParams(el); return; }
      const z = currentZone();
      if (!z) { el.innerHTML = '<div class="empty">Select a sample on the map to edit it.</div>'; return; }
      if (tab === "In this program") {
        const e = S.programs.get(S.prog).entries[z.idx];
        EASY.forEach((p) => {
          const v = p.min < 0 ? s8(e.ee[p.off]) : e.ee[p.off];
          el.appendChild(control(p.label, v, p.min, p.max, p.note, (nv) => setEasy(S.prog, z.idx, p, nv).then(() => { renderMap(); renderZone(); }), "", EFMT[p.p4]));
        });
        return;
      }
      const s = S.samples.get(z.sample), b = z.bank ? S.banks.get(z.bank) : null;
      SAMPLE.filter((p) => p.group === tab).forEach((p) => {
        const fromBank = b && bankEnabled(b, p.p2), v = readParam(p, fromBank ? b.block : s.block);
        const opt = p.p2 === 83 ? CFMT[p.sub2] : SFMT[p.p2];
        el.appendChild(control(p.label, v, p.min, p.max, p.note, (nv) => setParam(z, p, nv).then(() => { renderMap(); renderZone(); }), fromBank ? "bank" : "", opt));
      });
    }
    // ---- the program's own settings and its effects ----
    let readingPP = null;
    function renderProgParams(el) {
      const p = S.programs.get(S.prog);
      if (!p) { el.innerHTML = '<div class="empty">Read the sampler\'s memory, then pick a program.</div>'; return; }
      const pp = S.pparams.get(S.prog);
      if (!pp) {
        el.innerHTML = '<div class="empty">Reading program ' + S.prog + '\'s settings…</div>';
        if (readingPP !== S.prog) {
          const n = (readingPP = S.prog);
          job(() => readProgramParams(n)).then(() => { readingPP = null; if (n === S.prog) renderParams(); }, (e) => { readingPP = null; status(e.message, false); });
        }
        return;
      }
      const a5 = model === "0475", fxTypes = [...Array(nfx())].map((_, e) => pp.v.get(pkey([1, 21, e, 4, 0, 0])) | 0);
      const rowFor = (q) => {
        const P = pAddr(q), max = q.pfunc ? (a5 ? 128 : 71) : q.max;
        const opt = q.pfunc ? { fmt: (v) => pfuncName(v, fxTypes) } : q;
        return control(q.label, pp.v.get(pkey(P)), q.min, max, false, (nv) => setProgParam(S.prog, P, nv, 1), "", opt.labels || opt.fmt ? opt : null);
      };
      if (tab === "Effects") { renderEffects(el, pp, fxTypes); return; }
      PROG.filter((q) => q.tab === tab && (!(q.a5000 || q.b) || a5)).forEach((q) => el.appendChild(rowFor(q)));
      if (tab === "MIDI") { const n = document.createElement("div"); n.className = "pnote"; n.textContent = "Per MIDI channel: whether the program resets controllers, and whether note-ons toggle notes on and off."; el.prepend(n); }
    }
    function renderEffects(el, pp, fxTypes) {
      for (let e = 0; e < nfx(); e++) {
        const box = document.createElement("div"); box.className = "fx";
        const head = document.createElement("div"); head.className = "fxhead";
        const h = document.createElement("h3"); h.innerHTML = "<i></i>"; h.append("Effect " + (e + 1));
        const sel = document.createElement("select"); sel.setAttribute("aria-label", "Effect " + (e + 1) + " type");
        FX.order.forEach((t, i) => { const o = document.createElement("option"); o.value = t; o.textContent = String(i).padStart(3, "0") + "  " + FX.types[t][0]; sel.appendChild(o); });
        sel.value = fxTypes[e];
        sel.onchange = () => { status("Loading effect " + (e + 1) + "…", true); setFxType(S.prog, e, +sel.value).then(() => { status("", false); renderParams(); }, (err) => status(err.message, false)); };
        head.append(h, sel);
        if (!pp.v.get(pkey([1, 21, e, 0, 0, 0]))) head.classList.add("off");
        box.appendChild(head);
        FXC.forEach(([p4, label, min, max, opt]) => {
          const P = [1, 21, e, p4, 0, 0];
          box.appendChild(control(label, pp.v.get(pkey(P)), min, max, false, (nv) => setProgParam(S.prog, P, nv, 1).then(() => { if (p4 === 0) head.classList.toggle("off", !nv); }), "", opt));
        });
        (FX.types[fxTypes[e]] || FX.types[0])[1].forEach((q, k) => {
          if (!q) return;
          const [name, min, max] = q;
          box.appendChild(control(name, pp.fx[e][k], min, max, false, (nv) => setFxParam(S.prog, e, k, nv), "", fxFmt(name, min, max)));
        });
        el.appendChild(box);
      }
    }
    function render() { renderLibrary(); renderPrograms(); renderMap(); renderZone(); renderTabs(); renderParams(); }
    document.addEventListener("keydown", (e) => {
      if ((e.key === "Delete" || e.key === "Backspace") && S.sel && document.activeElement === document.body) {
        const z = currentZone(); if (!z) return;
        const en = S.programs.get(S.prog).entries[z.idx]; S.sel = null; link(S.prog, en.name, en.type, false);
      }
    });
    renderKeys();
    ui = { status, render };
    render();
  }
  if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", build); else build();
  window.ASeriesEditor = { state: S, render: () => ui && ui.render(), readAll: () => job(readAll), importFiles: (fs, k) => importFiles(fs, S.prog, k), zones: () => zones(S.prog) };
})();
