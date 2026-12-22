// Connects the A-Series panel page (window.ASeries) to the emulator core running in a Web Worker.
// Needs, defined before this script: A4000_WASM_B64 (the wasm, base64), A4000_CORE_SRC (web/aseries_core.js + web/aseries_vdisk.js as text)
// and ASeriesVDisk (web/aseries_vdisk.js); make_page.py puts them in.
//
// The firmware is the user's own file (0475mst1.pgm or a decoded image), chosen with "Load firmware" or dropped on the page; it is kept in
// this browser (IndexedDB) so a reload can start again without choosing it.  The settings EEPROM is kept in localStorage.
(function () {
  "use strict";
  const panel = window.ASeries || window.A5005 || window.A4004;   // (A5005: pages before aseries_ui-m40; A4004: before a5005_ui-m30)
  if (!panel) { console.error("aseries_web.js: the panel page (window.ASeries) is missing"); return; }

  // ---------------- worker ----------------
  // ASeriesCore (web/aseries_core.js) and ASeriesVDisk (web/aseries_vdisk.js) are in A4000_CORE_SRC.
  const workerSrc = A4000_CORE_SRC + "\n;(" + function () {
    let core = null, running = false, turbo = true, machineMs = 0, lastWall = 0, lastPost = 0, eepromSig = "", scsiCheck = 0, sound = true;
    const sources = {};   // SCSI id -> { name, cdrom, data | blob | vol }: what is on the bus, for saving
    const sig = (a) => { let h = 2166136261; for (let i = 0; i < a.length; i++) { h ^= a[i]; h = Math.imul(h, 16777619); } return (h >>> 0).toString(16); };
    const readAll = (blob) => new Uint8Array(new FileReaderSync().readAsArrayBuffer(blob));
    function tick() {
      if (!running) return;
      const now = performance.now();
      const budgetEnd = now + 12;                   // keep each slice short so messages (keys) get through
      if (turbo) { while (performance.now() < budgetEnd) { core.run(20); machineMs += 20; } }
      else {
        const due = Math.min(now - lastWall, 100); // real time; never try to catch up more than 100 ms
        lastWall = now;
        let left = due;
        while (left > 0 && performance.now() < budgetEnd) { const s = Math.min(left, 10); core.run(s); machineMs += s; left -= s; }
      }
      const a = core.audio();                        // the SWP30B's output; dropped in turbo (it would play too fast)
      if (!turbo && sound && a.length) postMessage({ t: "audio", data: a }, [a.buffer]);
      if (now - lastPost > 33) {
        lastPost = now;
        const f = core.frame();
        postMessage({ t: "frame", frame: f, leds: core.leds(), fdc: core.fdcControl(), ms: machineMs }, [f.buffer]);
        const e = core.eeprom(), s = sig(e);
        if (s !== eepromSig) { eepromSig = s; postMessage({ t: "eeprom", data: e.slice() }); }
        if (core.diskDirty()) { const d = core.diskImage(); postMessage({ t: "disk", data: d }, [d.buffer]); }   // the image after the firmware wrote to it
        if (++scsiCheck % 60 === 0) for (const id in sources) if (!sources[id].dirty && core.scsiDirty(+id)) { sources[id].dirty = true; postMessage({ t: "scsiDirty", id: +id, name: sources[id].name }); }
      }
      setTimeout(tick, 0);
    }
    // a SCSI source: { id, name, cdrom, data (bytes, kept in memory) | file (a File: an image read in slices) | wrap (a File put on a FAT16 volume) }
    function attach(src) {
      let ok;
      if (src.data) { ok = core.attachScsi(src.id, new Uint8Array(src.data), src.cdrom); sources[src.id] = { name: src.name, cdrom: src.cdrom }; }
      else if (src.file) { ok = core.attachScsiHost(src.id, src.file.size, ASeriesVDisk.blobReader(src.file), src.cdrom); sources[src.id] = { name: src.name, cdrom: src.cdrom, blob: src.file }; }
      else if (src.wrap) {
        const vol = ASeriesVDisk.fat16Volume(src.wrap.name, src.wrap, src.label || "FOLDER");
        ok = !!vol && core.attachScsiHost(src.id, vol.size, vol.read, false);
        if (ok) sources[src.id] = { name: src.name, cdrom: false, vol };
      }
      if (!ok) postMessage({ t: "error", message: "SCSI id " + src.id + ": " + src.name + " could not be attached" });
    }
    function detach(id) { core.detachScsi(id); delete sources[id]; }
    // the image as it is now: the original (a File, or the volume read in 1 MB pieces) with the blocks the A4000 wrote on top
    function scsiBlob(id) {
      const src = sources[id]; if (!src) return null;
      if (!src.blob && !src.vol) return new Blob([core.scsiImage(id)]);
      const ovl = core.scsiOverlay(id), size = src.blob ? src.blob.size : src.vol.size, parts = [];
      const CH = 1 << 20;
      for (let off = 0, k = 0; off < size; off += CH) {
        const end = Math.min(size, off + CH), mine = [];
        while (k < ovl.length && ovl[k].block * 512 < end) mine.push(ovl[k++]);
        if (!mine.length && src.blob) { parts.push(src.blob.slice(off, end)); continue; }
        const buf = new Uint8Array(end - off);
        if (src.blob) buf.set(readAll(src.blob.slice(off, end))); else src.vol.read(off, buf);
        for (const o of mine) buf.set(o.data.subarray(0, Math.min(512, end - o.block * 512)), o.block * 512 - off);
        parts.push(buf);
      }
      return new Blob(parts, { type: "application/octet-stream" });
    }
    onmessage = async (ev) => {
      const m = ev.data;
      if (m.t === "start") {
        try {
          if (!core) core = await ASeriesCore.load(m.wasm);
          core.init(new Uint8Array(m.firmware), m.simm);
          if (m.eeprom) core.setEeprom(new Uint8Array(m.eeprom));
          eepromSig = sig(core.eeprom());
          if (m.disk && !core.insertDisk(new Uint8Array(m.disk), false)) postMessage({ t: "error", message: "floppy image size not supported" });
          for (const id in sources) delete sources[id];
          for (const src of m.scsi || []) attach(src);
          machineMs = 0; lastWall = performance.now(); running = true; turbo = !!m.turbo; sound = m.sound !== false;
          postMessage({ t: "started" });
          tick();
        } catch (err) { postMessage({ t: "error", message: String(err && err.message || err) }); }
      } else if (m.t === "stop") running = false;
      else if (m.t === "turbo") { turbo = !!m.on; lastWall = performance.now(); }
      else if (m.t === "sound") sound = !!m.on;
      else if (!core) return;
      else if (m.t === "midi") core.midi(new Uint8Array(m.data));
      else if (m.t === "key") core.key(m.name, m.down);
      else if (m.t === "encoder") core.encoder(m.index, m.delta);
      else if (m.t === "console") postMessage({ t: "console", text: core.console() });
      else if (m.t === "insert") { if (!core.insertDisk(new Uint8Array(m.data), !!m.wp)) postMessage({ t: "error", message: "floppy image: 1440, 720, 1200 or 1232 KB raw images only" }); }
      else if (m.t === "eject") core.ejectDisk();
      else if (m.t === "scsi") attach(m.src);
      else if (m.t === "scsiOut") detach(m.id);
      else if (m.t === "scsiSave") { const b = scsiBlob(m.id); if (b) { sources[m.id].dirty = false; core.scsiClean(m.id); postMessage({ t: "scsiBlob", id: m.id, name: sources[m.id].name, blob: b }); } }
      else if (m.t === "wrapFloppy") {                 // a small file from the folder browser on a fresh FAT12 floppy
        const img = ASeriesVDisk.fat12Floppy(m.file.name, readAll(m.file), m.label || "FOLDER");
        if (img && core.insertDisk(img, false)) postMessage({ t: "floppyIn", name: m.file.name, data: img }, [img.buffer]);
        else postMessage({ t: "error", message: m.file.name + " does not fit on a floppy" });
      }
    };
  }.toString() + ")();";

  const wasm = Uint8Array.from(atob(A4000_WASM_B64), (c) => c.charCodeAt(0));
  let worker = null, firmware = null, firmwareName = "", status = "", machineMs = 0, bootTurbo = true, fastUntilMs = 12000;
  let disk = null, diskName = "", diskWritten = false, note = "";
  const scsi = {};   // id -> the source as sent to the worker ({ id, name, cdrom, data | file | wrap }), kept to re-attach after a reset
  // SCSI ids: a hard-disk image from the drive browser (or the SCSI button) at 0, a CD-ROM image at 4, a folder file's volume at 5 (6 is the A4000)
  const ID_DISK = 0, ID_CD = 4, ID_FOLDER = 5;

  // ---------------- small control strip ----------------
  const bar = document.createElement("div");
  bar.style.cssText = "position:fixed;left:8px;bottom:8px;z-index:50;display:flex;gap:6px;align-items:center;flex-wrap:wrap;" +
    "font:12px system-ui,sans-serif;background:rgba(20,20,20,.85);color:#ddd;padding:6px 8px;border-radius:6px;max-width:calc(100vw - 32px)";
  bar.innerHTML =
    '<button id="a4kLoad">Load firmware…</button><input id="a4kFile" type="file" accept=".pgm,.bin" hidden>' +
    '<label title="Run as fast as the browser allows (the boot takes about 10 s of machine time; turbo switches off after 12 s)"><input id="a4kTurbo" type="checkbox" checked> turbo</label>' +
    '<select id="a4kSimm" title="Sample memory: the 4 MB on the board plus a pair of SIMMs (takes effect at the next power-on or Reset)">' +
    '<option value="0">4 MB</option><option value="32">36 MB</option><option value="64">68 MB</option><option value="128">128 MB</option></select>' +
    '<label title="Play the SWP30B\'s output (44.1 kHz stereo)"><input id="a4kSound" type="checkbox" checked> sound</label>' +
    '<button id="a4kLog" title="Boot text">log</button>' +
    '<button id="a4kSaveDisk" title="Download the floppy image (after the A4000 wrote to it)" disabled>save floppy</button>' +
    '<button id="a4kScsi" title="Attach a SCSI hard-disk image (raw, 512-byte blocks) as id 0, or a CD-ROM image (.iso, 2048-byte blocks) as id 4. The panel\'s Drive Image Browser does the same. Then DISK, F5 (Disk page), MOUNT on with knob 3">SCSI disk…</button>' +
    '<input id="a4kScsiFile" type="file" hidden>' +
    '<button id="a4kSaveScsi" title="Download the SCSI images the A4000 wrote to (the original with its changes)" disabled>save SCSI</button><span id="a4kStatus"></span>';
  // a page with a place for it (Settings, Emulator: #a4kEmuHost) gets the strip there; an older one as a bar at the window's foot
  const emuHost = document.getElementById("a4kEmuHost");
  if (emuHost) { bar.style.cssText = ""; emuHost.replaceChildren(bar); }
  else document.body.appendChild(bar);
  const $ = (id) => document.getElementById(id);
  const setStatus = (s) => { status = s; $("a4kStatus").textContent = s; };

  // ---------------- sound: the worker's 44.1 kHz stereo blocks -> an AudioWorklet with a small jitter buffer ----------------
  const workletSrc = `
    class A4kOut extends AudioWorkletProcessor {
      constructor() {
        super();
        this.q = []; this.off = 0; this.buffered = 0; this.primed = false; this.pos = 0; this.step = 44100 / sampleRate;
        this.port.onmessage = (e) => {
          if (e.data === "flush") { this.q = []; this.off = 0; this.buffered = 0; this.primed = false; return; }
          this.q.push(e.data); this.buffered += e.data.length / 2;
          while (this.buffered > 44100 * 0.25 && this.q.length > 1) { this.buffered -= (this.q[0].length - this.off) / 2; this.q.shift(); this.off = 0; }   // too far behind: drop
        };
      }
      process(inputs, outputs) {
        const o = outputs[0], L = o[0], R = o[1] || o[0];
        if (!this.primed && this.buffered < 44100 * 0.06) { L.fill(0); R.fill(0); return true; }   // wait for 60 ms before (re)starting
        this.primed = true;
        for (let k = 0; k < L.length; k++) {
          if (!this.q.length) { L.fill(0, k); R.fill(0, k); this.primed = false; break; }
          const h = this.q[0];
          L[k] = h[this.off]; R[k] = h[this.off + 1];
          this.pos += this.step;                       // 1 when the context runs at 44.1 kHz; else a plain sample-and-hold resampler
          while (this.pos >= 1 && this.q.length) {
            this.pos -= 1; this.off += 2; this.buffered--;
            if (this.off >= this.q[0].length) { this.q.shift(); this.off = 0; }
          }
        }
        return true;
      }
    }
    registerProcessor("a4k-out", A4kOut);`;
  let actx = null, anode = null, audioStarting = null, gain = null, masterVol = 0.7;
  const volGain = (v) => 2 * v * v;                   // the MASTER VOL pot (analog, after the DACs): about unity at its 0.7 default
  window.ASeriesAudio = { frames: 0, dropped: 0, peak: 0, context: () => actx && { state: actx.state, rate: actx.sampleRate }, node: () => anode };   // for tests
  function ensureAudio() {
    if (!$("a4kSound").checked) return;
    if (actx) { if (actx.state === "suspended") actx.resume(); return; }
    if (audioStarting || !window.AudioContext) return;
    try { actx = new AudioContext({ sampleRate: 44100, latencyHint: "interactive" }); } catch (e) { actx = new AudioContext(); }
    // a data: URL loads from a page opened from disk (file://), where Chromium refuses a blob: worklet; blob: is the fallback
    audioStarting = actx.audioWorklet.addModule("data:text/javascript," + encodeURIComponent(workletSrc))
      .catch(() => actx.audioWorklet.addModule(URL.createObjectURL(new Blob([workletSrc], { type: "text/javascript" })))).then(() => {
      anode = new AudioWorkletNode(actx, "a4k-out", { numberOfInputs: 0, outputChannelCount: [2] });
      gain = actx.createGain(); gain.gain.value = volGain(masterVol);
      anode.connect(gain); gain.connect(actx.destination);
    }).catch((e) => { note = "no sound: " + e.message; actx = null; }).finally(() => { audioStarting = null; });
  }
  addEventListener("pointerdown", ensureAudio, true);   // browsers start audio only after a click or a key
  addEventListener("keydown", ensureAudio, true);

  // ---------------- MIDI IN: the panel's settings pick the Web MIDI input; clock and active sensing are left out (they would only queue up)
  panel.on("midi", ({ data }) => {
    if (!worker || !data || !data.length || data[0] === 0xF8 || data[0] === 0xFE) return;
    const d = Uint8Array.from(data); worker.postMessage({ t: "midi", data: d.buffer }, [d.buffer]);
  });

  // ---------------- persistence ----------------
  function idb() {
    return new Promise((res, rej) => {
      const r = indexedDB.open("aseries", 1);
      r.onupgradeneeded = () => r.result.createObjectStore("files");
      r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error);
    });
  }
  async function saveFirmware(name, bytes) {
    try { const db = await idb(); db.transaction("files", "readwrite").objectStore("files").put({ name, bytes }, "firmware"); } catch (e) { /* private mode: not kept */ }
  }
  async function loadSavedFirmware() {
    try {
      const db = await idb();
      return await new Promise((res) => { const r = db.transaction("files").objectStore("files").get("firmware"); r.onsuccess = () => res(r.result || null); r.onerror = () => res(null); });
    } catch (e) { return null; }
  }
  function savedEeprom() {
    try { const s = localStorage.getItem("a4000emu.eeprom"); return s ? Uint8Array.from(atob(s), (c) => c.charCodeAt(0)) : null; } catch (e) { return null; }
  }
  function keepEeprom(data) {
    try { let s = ""; for (let i = 0; i < data.length; i++) s += String.fromCharCode(data[i]); localStorage.setItem("a4000emu.eeprom", btoa(s)); } catch (e) { /* not kept */ }
  }

  // ---------------- emulator lifecycle ----------------
  function start() {
    if (!firmware) { setStatus("load the firmware (0475mst1.pgm) to start"); return; }
    stop();
    worker = new Worker(URL.createObjectURL(new Blob([workerSrc], { type: "text/javascript" })));
    worker.onmessage = (ev) => {
      const m = ev.data;
      if (m.t === "frame") {
        panel.lcd.writeFrame(m.frame);
        for (const [name, on] of Object.entries(m.leds)) panel.led(name, on);
        panel.led("FLOPPY", (m.fdc & 0x30) === 0x20);   // drive motor on (FDC control 0xE1; 0xD1 / 0xFF = off)
        machineMs = m.ms;
        if (bootTurbo && machineMs > fastUntilMs && $("a4kTurbo").checked) { bootTurbo = false; $("a4kTurbo").checked = false; worker.postMessage({ t: "turbo", on: false }); }
        $("a4kStatus").textContent = firmwareName + "  " + (machineMs / 1000).toFixed(1) + " s" + (note ? "  -  " + note : "");
      } else if (m.t === "audio") {
        const st = window.ASeriesAudio; st.frames += m.data.length / 2;
        for (let i = 0; i < m.data.length; i++) { const v = Math.abs(m.data[i]); if (v > st.peak) st.peak = v; }
        if (anode) anode.port.postMessage(m.data, [m.data.buffer]); else st.dropped += m.data.length / 2;
      }
      else if (m.t === "eeprom") keepEeprom(m.data);
      else if (m.t === "disk") { disk = m.data; diskWritten = true; $("a4kSaveDisk").disabled = false; }
      else if (m.t === "floppyIn") { disk = m.data; diskName = m.name.replace(/\.[^.]*$/, "") + ".img"; diskWritten = false; }
      else if (m.t === "scsiDirty") { $("a4kSaveScsi").disabled = false; dirtyScsi.add(m.id); }
      else if (m.t === "scsiBlob") download(m.blob, m.name);
      else if (m.t === "error") setStatus("error: " + m.message);
      else if (m.t === "console") showLog(m.text);
    };
    $("a4kTurbo").checked = true; bootTurbo = true;   // every boot runs in turbo until fastUntilMs
    note = panelModel() === "A5005" ? "A5005 panel, A4000 emulation (the A5000 is not emulated yet)" : "";
    if (anode) anode.port.postMessage("flush");
    worker.postMessage({ t: "start", wasm, firmware: firmware.slice().buffer, eeprom: savedEeprom(), turbo: bootTurbo, sound: $("a4kSound").checked, simm: +$("a4kSimm").value, disk: disk ? disk.slice().buffer : null,
      scsi: Object.values(scsi).map((v) => v.data ? Object.assign({}, v, { data: v.data.slice().buffer }) : v) });
    dirtyScsi.clear(); $("a4kSaveScsi").disabled = true;
  }
  function stop() { if (worker) { worker.terminate(); worker = null; } }

  async function useFile(file) { useFirmware(file.name, new Uint8Array(await file.arrayBuffer())); }
  function useFirmware(name, bytes) {
    firmware = bytes; firmwareName = name;
    saveFirmware(name, bytes);
    if (!panel.powered) panel.power(true);
    start();
  }
  panel.on("firmware", ({ name, data }) => useFirmware(name, new Uint8Array(data)));   // from the panel's settings
  // the panel's model switch (A4004 / A5005) is a boot-time choice, like the hardware: read at each power-on / Reset.  Only the A4000 is
  // emulated so far (no slave SWP30B / CPU), so an A5005 panel still runs the A4000.
  const panelModel = () => (panel.settings && panel.settings.values && panel.settings.values.model) || "A4004";
  panel.on("settings", ({ key, value }) => { if (key === "model") note = value === "A5005" ? "A5005 panel: the next Reset still starts an A4000 (A5000 not emulated yet)" : "A4004 panel: takes effect at the next Reset"; });
  $("a4kLoad").onclick = () => $("a4kFile").click();
  $("a4kFile").onchange = (e) => { if (e.target.files[0]) useFile(e.target.files[0]); };
  addEventListener("dragover", (e) => e.preventDefault());
  addEventListener("drop", (e) => {
    const f = e.dataTransfer && e.dataTransfer.files[0];
    if (f && /\.(pgm|bin)$/i.test(f.name)) { e.preventDefault(); useFile(f); }
  });
  try { const v = localStorage.getItem("a4000emu.simm"); if (v !== null) $("a4kSimm").value = v; } catch (e) { /* default */ }
  $("a4kSimm").onchange = (e) => { try { localStorage.setItem("a4000emu.simm", e.target.value); } catch (err) { /* not kept */ } note = "sample memory: press Reset"; };
  $("a4kSound").onchange = (e) => {
    if (e.target.checked) ensureAudio(); else if (anode) anode.port.postMessage("flush");
    if (worker) worker.postMessage({ t: "sound", on: e.target.checked });
  };
  $("a4kTurbo").onchange = (e) => { bootTurbo = false; if (worker) worker.postMessage({ t: "turbo", on: e.target.checked }); };

  // ---------------- panel events -> emulator ----------------
  panel.on("power", ({ on }) => { if (on) start(); else { stop(); panel.lcd.clear(); } });   // Settings / toolbar (the rocker opens Settings)
  panel.on("reset", () => { if (panel.powered) start(); });
  // a .zip of files (an A3000 / A4000 volume with YAMAHA.SYM, WAVs ...) becomes a FAT floppy, or a volume at SCSI id 5 when it is larger
  const isZip = (name, bytes) => /\.zip$/i.test(name || "") || (bytes && bytes[0] === 0x50 && bytes[1] === 0x4B && bytes[2] === 3 && bytes[3] === 4);
  async function loadZip(name, bytes) {
    try {
      const r = await ASeriesVDisk.fromZip(bytes, name);
      if (r.kind === "floppy") {
        disk = r.image; diskName = name.replace(/\.zip$/i, "") + ".img"; diskWritten = false; $("a4kSaveDisk").disabled = true;
        if (worker) worker.postMessage({ t: "insert", data: disk.slice().buffer });
        note = name + ": " + r.count + " files on a floppy (\"" + r.label + "\")" + (worker && machineMs > 4000 ? ", DISK shows it" : "");
      } else scsiAttach({ id: ID_FOLDER, name, cdrom: false, data: r.image }, name + " (" + r.count + " files, \"" + r.label + "\")");
    } catch (e) { note = name + ": " + e.message; }
  }
  panel.on("floppy", ({ inserted, name, data }) => {
    if (inserted && isZip(name, new Uint8Array(data, 0, Math.min(4, data.byteLength)))) { loadZip(name, new Uint8Array(data)); return; }
    if (inserted) {
      disk = new Uint8Array(data); diskName = name; diskWritten = false; $("a4kSaveDisk").disabled = true;
      if (worker) worker.postMessage({ t: "insert", data: disk.slice().buffer });
      note = worker && machineMs > 4000 ? name + " in the drive: DISK shows it" : "";   // the firmware checks the drive whenever a DISK page wants it
    } else {
      if (worker) worker.postMessage({ t: "eject" });
      disk = diskWritten ? disk : null;      // keep a written image so it can still be saved
    }
  });
  function download(bytes, name) {
    const a = document.createElement("a");
    a.href = URL.createObjectURL(bytes instanceof Blob ? bytes : new Blob([bytes], { type: "application/octet-stream" }));
    a.download = (name || "aseries.img").replace(/(\.[^.]*)?$/, "_saved$1");
    a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 10000);
  }
  $("a4kScsi").onclick = () => $("a4kScsiFile").click();
  // SCSI: images are read from the File in slices (never copied whole); the A4000's writes stay in the core until "save SCSI"
  const dirtyScsi = new Set();
  function scsiAttach(src, what) {
    scsi[src.id] = src;
    if (worker) worker.postMessage({ t: "scsi", src });
    note = what + " on SCSI id " + src.id + ": DISK, F5 (Disk), knob 2 to id " + src.id + ", knob 3 MOUNT on (the line shows ---- until then)";
  }
  function scsiDetach(id) { if (!scsi[id]) return; delete scsi[id]; dirtyScsi.delete(id); if (worker) worker.postMessage({ t: "scsiOut", id }); }
  const isCd = (name) => /\.(iso|cdr|toast)$/i.test(name);
  $("a4kScsiFile").onchange = (e) => {
    const f = e.target.files[0]; if (!f) return;
    const cdrom = isCd(f.name);
    scsiAttach({ id: cdrom ? ID_CD : ID_DISK, name: f.name, cdrom, file: f }, (cdrom ? "CD-ROM " : "disk ") + f.name);
    e.target.value = "";
  };
  $("a4kSaveScsi").onclick = () => { if (worker) for (const id of dirtyScsi) worker.postMessage({ t: "scsiSave", id }); dirtyScsi.clear(); $("a4kSaveScsi").disabled = true; };
  // the panel's Drive Image Browser: hard-disk images (id 0) and CD-ROM images (id 4), handed over as File objects
  panel.on("drive", ({ inserted, name, file }) => {
    const cdrom = isCd(name || ""), id = cdrom ? ID_CD : ID_DISK;
    if (!inserted) { scsiDetach(id); note = name + " off SCSI id " + id; return; }
    if (file) scsiAttach({ id, name, cdrom, file }, (cdrom ? "CD-ROM " : "disk ") + name);
  });
  // the panel's Folder Browser: a floppy image goes in the drive, a disk / CD image on the SCSI bus, and any other file (WAV, AIFF, ...)
  // on a FAT disk of its own (a floppy when it fits, else a SCSI volume at id 5), which the A4000 reads with DISK, F6 (Import)
  panel.on("folderfile", async ({ name, file }) => {
    if (!file) return;
    const kind = ASeriesVDisk.kind(name, file.size);
    if (kind === "zip") loadZip(name, new Uint8Array(await file.arrayBuffer()));
    else if (kind === "floppy") {
      const data = new Uint8Array(await file.arrayBuffer());
      disk = data; diskName = name; diskWritten = false;
      if (worker) worker.postMessage({ t: "insert", data: data.slice().buffer });
      note = name + " in the floppy drive";
    } else if (kind === "cdrom") scsiAttach({ id: ID_CD, name, cdrom: true, file }, "CD-ROM " + name);
    else if (kind === "disk") scsiAttach({ id: ID_DISK, name, cdrom: false, file }, "disk " + name);
    else if (file.size <= 1457664) {
      if (worker) worker.postMessage({ t: "wrapFloppy", file });
      note = name + " on a floppy: DISK, F6 (Import), knob 4 to the file, push knob 4, knob 5 = YES";
    } else { scsiAttach({ id: ID_FOLDER, name, cdrom: false, wrap: file }, name + " (volume FOLDER)"); note += ", then F6 (Import)"; }
  });
  $("a4kSaveDisk").onclick = () => {
    if (!disk) return;
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([disk], { type: "application/octet-stream" }));
    a.download = (diskName || "aseries_floppy.img").replace(/(\.[^.]*)?$/, "_saved$1");
    a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 5000);
  };
  panel.on("pot", ({ name, value }) => {
    if (name !== "MASTER_VOL") return;
    masterVol = value;
    if (gain) gain.gain.setTargetAtTime(volGain(value), actx.currentTime, 0.02);
  });
  panel.on("button", ({ name, down }) => { if (worker) worker.postMessage({ t: "key", name, down }); });
  panel.on("encoder", ({ index, delta }) => { if (worker) worker.postMessage({ t: "encoder", index: index - 1, delta }); });
  const push = (n, down) => { if (worker) worker.postMessage({ t: "key", name: "KNOB" + n, down }); };
  // a click on an encoder is its push switch: held 150 ms (the panel task scans every ~6 ms)
  panel.on("encoderclick", ({ index }) => { push(index, true); setTimeout(() => push(index, false), 150); });
  const held = {};
  addEventListener("keydown", (e) => { const m = /^Digit([1-5])$/.exec(e.code); if (m && e.shiftKey && !e.repeat) { held[m[1]] = true; push(+m[1], true); e.preventDefault(); } });
  addEventListener("keyup", (e) => { const m = /^Digit([1-5])$/.exec(e.code); if (m && held[m[1]]) { held[m[1]] = false; push(+m[1], false); } });

  // ---------------- boot text ----------------
  let logBox = null;
  function showLog(text) {
    if (!logBox) {
      logBox = document.createElement("pre");
      logBox.style.cssText = "position:fixed;right:8px;bottom:48px;z-index:51;max-height:60vh;max-width:min(560px,calc(100vw - 32px));overflow:auto;" +
        "background:#111;color:#cfc;font:11px ui-monospace,monospace;padding:8px;border-radius:6px;margin:0;white-space:pre-wrap";
      logBox.onclick = () => { logBox.remove(); logBox = null; };
      if (emuHost) { logBox.style.position = "static"; logBox.style.maxHeight = "40vh"; logBox.style.maxWidth = "none"; logBox.style.marginTop = "8px"; emuHost.appendChild(logBox); } else document.body.appendChild(logBox);
    }
    logBox.textContent = text || "(no text yet)";
    logBox.scrollTop = logBox.scrollHeight;
  }
  $("a4kLog").onclick = () => { if (logBox) { logBox.remove(); logBox = null; } else if (worker) worker.postMessage({ t: "console" }); };

  // ---------------- resume with the firmware kept from last time ----------------
  loadSavedFirmware().then((saved) => {
    if (saved && saved.bytes) { firmware = saved.bytes; firmwareName = saved.name; setStatus(saved.name + " (press POWER)"); }
    else setStatus("load the firmware (0475mst1.pgm) to start");
  });
})();
