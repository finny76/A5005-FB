// Connects the A-Series panel page (window.ASeries) to the native emulator (build/aseries) over its WebSocket.  build/aseries serves the page
// with this script (and web/aseries_vdisk.js) put in; the page comes up as http://host:port/?ws=ws://host:port/.
//
// Page -> emulator, text: key NAME 0|1, enc I D, push I, midi HEX.., midi-b HEX.., power 0|1, reset, vol V, simm MB, eject, scsi-out ID,
//   turbo 0|1, model A4004|A5005, save-floppy, console, hello, cd-cue ID BASE64 NAME (a CD-ROM from a cue sheet and the cdpart
//   files sent before it), setup-get, set KEY VALUE, setup-apply ROM<TAB>IMAGES<TAB>FLOPPIES<TAB>EEPROM[<TAB>SCSI FOLDER<TAB>ITS ID], fs-list PATH, restart,
//   writeback-now, floppy-file NAME, scsi-file auto|cd|disk NAME (older pages: the library's images), lib-list REL, lib-open REL,
//   drives, drive-act eject|out0|out4|backup|new-internal|wb|info (the page's FILES / DRIVES: the library); uploads: up-begin firmware|floppy SIZE NAME / up-begin cdpart SIZE ID NAME / up-begin scsi SIZE ID CDROM
//   NAME, up-data BASE64, up-end.  A firmware upload is either processor's: 0475mst1.pgm or the A5000's slave firmware 0475slv1.pgm.
// Emulator -> page: binary L + 3200 bytes (LCD, 320 x 80, 1 bpp), A + int16 stereo 44.1 kHz (sound), D + bytes (floppy image);
//   text: leds MASK (bit n = key n, 16 = floppy motor, 17 = floppy written), status SECONDS TURBO, note TEXT, info AUDIO SIMM POWER MODEL FIXED,
//   model A4004|A5005 (the machine that now runs), setup JSON, setup-note TEXT, fs JSON, hostfiles JSON, scsi-in ID NAME, mo HEX..,
//   lib JSON (a library folder), drives JSON (what is in the drives), lib-note TEXT (what loading did), lib-changed,
//   (MIDI OUT), binary Z + name + 0 + bytes (a zip from the floppy folder),
//   log BASE64, lcd-clear; for the editor (web/aseries_editor.js): eo HEX.. (MIDI OUT while it transfers), eq N (MIDI IN bytes still
//   queued), eok (the bulk box was confirmed), ed-state 0|1 protect-ok|protect-unknown.  Page -> emulator for the editor: ed-mode 0|1,
//   ed-midi HEX...
(function () {
  "use strict";
  const panel = window.ASeries || window.A5005 || window.A4004;   // (A5005: pages before aseries_ui-m40; A4004: before a5005_ui-m30)
  if (!panel) { console.error("aseries_ws.js: the panel page (window.ASeries) is missing"); return; }
  const V = window.ASeriesVDisk;
  const wsUrl = new URLSearchParams(location.search).get("ws") || ((location.protocol === "https:" ? "wss://" : "ws://") + location.host + "/");
  const KEY_NAMES = ["F1", "F2", "F3", "F4", "F5", "F6", "COMMAND", "ASSIGNABLE", "AUDITION", "PLAY", "EDIT", "REC", "DISK", "UTILITY"];
  let running = "A4000";   // the machine the emulator runs (A5000 = with the slave processor)
  let ws = null, connected = false, note = "", machineS = 0, turbo = false, audioToPage = true, floppyWritten = false;

  // ---------------- control strip ----------------
  const bar = document.createElement("div");
  bar.style.cssText = "position:fixed;left:8px;bottom:8px;z-index:50;display:flex;gap:6px;align-items:center;flex-wrap:wrap;" +
    "font:12px system-ui,sans-serif;background:rgba(20,20,20,.85);color:#ddd;padding:6px 8px;border-radius:6px;max-width:calc(100vw - 32px)";
  bar.innerHTML =
    '<span id="a4kConn" title="the native emulator (build/aseries)">connecting…</span>' +
    '<label title="Run as fast as possible (the first 12 s of every boot do)"><input id="a4kTurbo" type="checkbox"> turbo</label>' +
    '<select id="a4kSimm" title="Sample memory: the 4 MB on the board plus a pair of SIMMs (at the next Reset)">' +
    '<option value="0">4 MB</option><option value="32">36 MB</option><option value="64">68 MB</option><option value="128">128 MB</option></select>' +
    '<label title="Play the sound in this page (when the emulator streams it here)"><input id="a4kSound" type="checkbox" checked> sound</label>' +
    '<select id="a4kImg" title="How a .img from the Drive Image or Folder Browser goes on the SCSI bus: auto = a CD-ROM (id 4) when its contents show a CD (raw 2352-byte sectors or ISO 9660), else a hard disk (id 0)">' +
    '<option value="auto">.img: auto</option><option value="cd">.img: CD-ROM</option><option value="disk">.img: disk</option></select>' +
    '<button id="a4kLog" title="Boot text">log</button>' +
    '<button id="a4kSaveDisk" title="Download the floppy image (after the A4000 wrote to it)" disabled>save floppy</button>' +
    '<span id="a4kStatus"></span>';
  // a page with a place for it (Settings, Emulator: #a4kEmuHost) gets the strip there; an older one as a bar at the window's foot
  const emuHost = document.getElementById("a4kEmuHost");
  if (emuHost) { bar.style.cssText = ""; emuHost.replaceChildren(bar); }
  else document.body.appendChild(bar);
  const $ = (id) => document.getElementById(id);
  const showStatus = () => {
    $("a4kConn").textContent = connected ? running + " " + machineS.toFixed(1) + " s" : "not connected - start build/aseries";
    $("a4kStatus").textContent = note;
    $("a4kTurbo").checked = turbo;
  };
  const send = (s) => { if (ws && connected) ws.send(s); };
  // the editor under the panel (web/aseries_editor.js): its link to the emulator
  const editorLink = window.ASeriesEditorLink = { send: (s) => send(s), connected: () => connected, on: null, model: () => running };

  // ---------------- sound: 44.1 kHz stereo blocks from the emulator -> an AudioWorklet with a small jitter buffer ----------------
  const workletSrc = `
    class A4kOut extends AudioWorkletProcessor {
      constructor() {
        super();
        this.q = []; this.off = 0; this.buffered = 0; this.primed = false; this.pos = 0; this.step = 44100 / sampleRate;
        this.port.onmessage = (e) => {
          if (e.data === "flush") { this.q = []; this.off = 0; this.buffered = 0; this.primed = false; return; }
          this.q.push(e.data); this.buffered += e.data.length / 2;
          while (this.buffered > 44100 * 0.25 && this.q.length > 1) { this.buffered -= (this.q[0].length - this.off) / 2; this.q.shift(); this.off = 0; }
        };
      }
      process(inputs, outputs) {
        const o = outputs[0], L = o[0], R = o[1] || o[0];
        if (!this.primed && this.buffered < 44100 * 0.06) { L.fill(0); R.fill(0); return true; }
        this.primed = true;
        for (let k = 0; k < L.length; k++) {
          if (!this.q.length) { L.fill(0, k); R.fill(0, k); this.primed = false; break; }
          const h = this.q[0];
          L[k] = h[this.off]; R[k] = h[this.off + 1];
          this.pos += this.step;
          while (this.pos >= 1 && this.q.length) { this.pos -= 1; this.off += 2; this.buffered--; if (this.off >= this.q[0].length) { this.q.shift(); this.off = 0; } }
        }
        return true;
      }
    }
    registerProcessor("a4k-out", A4kOut);`;
  let actx = null, anode = null, gain = null, audioStarting = null, masterVol = 0.7;
  const volGain = (v) => 2 * v * v;
  window.ASeriesAudio = { frames: 0, peak: 0, context: () => actx && { state: actx.state, rate: actx.sampleRate } };
  function ensureAudio() {
    if (!$("a4kSound").checked || !audioToPage) return;
    if (actx) { if (actx.state === "suspended") actx.resume(); return; }
    if (audioStarting || !window.AudioContext) return;
    try { actx = new AudioContext({ sampleRate: 44100, latencyHint: "interactive" }); } catch (e) { actx = new AudioContext(); }
    audioStarting = actx.audioWorklet.addModule("data:text/javascript," + encodeURIComponent(workletSrc))
      .catch(() => actx.audioWorklet.addModule(URL.createObjectURL(new Blob([workletSrc], { type: "text/javascript" })))).then(() => {
        anode = new AudioWorkletNode(actx, "a4k-out", { numberOfInputs: 0, outputChannelCount: [2] });
        gain = actx.createGain(); gain.gain.value = volGain(masterVol);
        anode.connect(gain); gain.connect(actx.destination);
      }).catch((e) => { note = "no sound: " + e.message; actx = null; }).finally(() => { audioStarting = null; });
  }
  addEventListener("pointerdown", ensureAudio, true);
  addEventListener("keydown", ensureAudio, true);
  // ---------------- the main LCD, drawn as RS7007 draws its LCD (ui/web/panel.js), whatever the panel page's own drawing is ----------------
  // A canvas over the page's #lcd, at the size it is shown in device pixels.  RS7007's colours (dots, background and the lines
  // between the dots), contrast curve, hue turn and INV, taken from the panel's Main LCD look; lines 1/8 of the dot pitch wide; every
  // screen pixel gets the exact share of dot and line it covers (an area average).
  const RSL = (() => {
    const pageCv = document.getElementById("lcd"), wrap = pageCv && pageCv.parentElement;
    if (!pageCv || !wrap) return null;
    const cv = document.createElement("canvas");
    cv.id = "a4kLcd";
    cv.style.cssText = "position:absolute;left:0;top:0;width:100%;height:100%;display:block;pointer-events:none;image-rendering:auto";
    wrap.insertBefore(cv, pageCv.nextSibling);
    pageCv.style.opacity = "0";                                     // the page's own drawing stays underneath, unseen
    const st = document.createElement("style");                    // RS7007's LCD has no glass reflection over the dots
    st.textContent = "#" + (wrap.id || "lcdwrap") + "::after{display:none!important}";
    document.head.appendChild(st);
    const cx = cv.getContext("2d");
    const W0 = 320, H0 = 80, LINE = 1 / 8;
    const BG = [0xB7, 0xBD, 0x0D], FG = [0x18, 0x22, 0x10], GAP = [0xA5, 0xAA, 0x0C];
    const WHITE = { bg: [0xF0, 0xF1, 0xEC], fg: [0x1A, 0x1C, 0x1E], gap: [0xD8, 0xD9, 0xD4] };
    const mix = (a, b, t) => a.map((v, i) => Math.round(v + (b[i] - v) * t));
    const lin = (c) => { c /= 255; return c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4); };
    const gam = (c) => 255 * (c <= 0.0031308 ? 12.92 * c : 1.055 * Math.pow(c, 1 / 2.4) - 0.055);
    function toOklch(rgb) {
      const [r, g, b] = rgb.map(lin);
      const l = Math.cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b), m = Math.cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b),
        q = Math.cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
      const L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * q, A = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * q,
        B = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * q;
      return [L, Math.hypot(A, B), Math.atan2(B, A)];
    }
    function fromOklch(L, C, h) {
      const A = C * Math.cos(h), B = C * Math.sin(h);
      const l = (L + 0.3963377774 * A + 0.2158037573 * B) ** 3, m = (L - 0.1055613458 * A - 0.0638541728 * B) ** 3, q = (L - 0.0894841775 * A - 1.2914855480 * B) ** 3;
      const rgb = [4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * q, -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * q,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * q];
      return rgb.every((v) => v >= -1e-4 && v <= 1 + 1e-4) ? rgb.map((v) => Math.round(gam(Math.min(1, Math.max(0, v))))) : null;
    }
    function hueTurn(rgb, turn) {
      if (!turn) return rgb.slice();
      const [L, C, h] = toOklch(rgb);
      let lo = 0, hi = C, best = fromOklch(L, 0, 0);
      for (let i = 0; i < 18; i++) { const c = (lo + hi) / 2, v = fromOklch(L, c, h + turn * 2 * Math.PI); if (v) { best = v; lo = c; } else hi = c; }
      return fromOklch(L, hi, h + turn * 2 * Math.PI) || best;
    }
    function look() {                                               // the panel's Main LCD look: hue 0..100, inv, contrast 0..1
      try { const l = panel.settings && panel.settings.lcdLook && panel.settings.lcdLook(); if (l) return { hue: +l.hue || 0, inv: !!l.inv, contrast: l.contrast === undefined ? 0.5 : +l.contrast }; } catch (e) { /* ignore */ }
      return { hue: 0, inv: false, contrast: 0.5 };
    }
    function colors(L) {
      const v = L.hue, t = v <= 90 ? v / 90 : 1;
      let bg = hueTurn(BG, t % 1), fg = hueTurn(FG, t % 1), gap = hueTurn(GAP, t % 1);
      if (v > 90) { const w = (v - 90) / 10; bg = mix(bg, WHITE.bg, w); fg = mix(fg, WHITE.fg, w); gap = mix(gap, WHITE.gap, w); }
      const k = L.contrast;
      const f = k <= 0.5 ? mix(bg, fg, 0.12 + 0.88 * k / 0.5) : mix(fg, [0, 0, 0], (k - 0.5) / 0.5 * 0.6);
      const shade = Math.max(0, k - 0.7) / 0.3 * 0.18;
      const b = mix(bg, fg, shade), g = mix(gap, fg, shade);
      return L.inv ? { bg: f, fg: b, gap: mix(f, [0, 0, 0], 0.18) } : { bg: b, fg: f, gap: g };
    }
    function axis(px, dots) {
      const s = dots / px, inner = 1 - LINE, idx = [], w = [];
      for (let p = 0; p < px; p++) {
        const a = p * s, b = a + s, i = [], v = [];
        for (let d = Math.floor(a); d < Math.min(dots, Math.ceil(b)); d++) { const len = Math.min(b, d + inner) - Math.max(a, d); if (len > 0) { i.push(d); v.push(len / s); } }
        idx.push(i); w.push(v);
      }
      return { idx, w };
    }
    let bits = new Uint8Array(W0 * H0), geom = null, lastLook = "", lastOn = null;
    function place() {                                              // over the page's dot matrix (inset in the window on newer pages)
      const ps = pageCv.style, abs = getComputedStyle(pageCv).position === "absolute";
      cv.style.left = abs && ps.left ? ps.left : "0"; cv.style.top = abs && ps.top ? ps.top : "0";
      cv.style.width = abs && ps.width ? ps.width : "100%"; cv.style.height = abs && ps.height ? ps.height : "100%";
    }
    function fit() {
      place();
      const r = cv.getBoundingClientRect(), dpr = window.devicePixelRatio || 1;
      let w = Math.round(r.width * dpr), h = Math.round(r.height * dpr);
      if (w < 8 || h < 2) { w = W0 * 4; h = H0 * 4; }
      if (cv.width !== w || cv.height !== h || !geom) { cv.width = w; cv.height = h; geom = { w, h, x: axis(w, W0), y: axis(h, H0) }; return true; }
      return false;
    }
    function render() {
      const on = !!panel.powered;
      cv.style.visibility = on ? "visible" : "hidden";
      if (!on) return;
      if (!geom) fit();
      const { w: W, h: H, x: ax, y: ay } = geom, col = colors(look());
      const img = cx.createImageData(W, H), px = new Uint32Array(img.data.buffer), bg = col.bg, fg = col.fg, gap = col.gap;
      let o = 0;
      for (let y = 0; y < H; y++) {
        const yi = ay.idx[y], yw = ay.w[y];
        for (let x = 0; x < W; x++) {
          const xi = ax.idx[x], xw = ax.w[x];
          let lit = 0, dark = 0;
          for (let j = 0; j < yi.length; j++) { const row = yi[j] * W0, wy = yw[j]; for (let i = 0; i < xi.length; i++) { const a = wy * xw[i]; if (bits[row + xi[i]]) lit += a; else dark += a; } }
          const g = 1 - lit - dark;
          px[o++] = (255 << 24) | (Math.round(fg[2] * lit + bg[2] * dark + gap[2] * g) << 16) | (Math.round(fg[1] * lit + bg[1] * dark + gap[1] * g) << 8) | Math.round(fg[0] * lit + bg[0] * dark + gap[0] * g);
        }
      }
      cx.putImageData(img, 0, 0);
      wrap.style.background = "rgb(" + bg.join(",") + ")";            // the backing round the dots
    }
    if (window.ResizeObserver) new ResizeObserver(() => { if (fit()) render(); }).observe(cv);
    addEventListener("resize", () => { if (fit()) render(); });
    setInterval(() => {                                             // follow the panel's look (contrast, hue, INV) and power
      const l = JSON.stringify(look()), on = !!panel.powered;
      if (l !== lastLook || on !== lastOn) { lastLook = l; lastOn = on; render(); }
    }, 150);
    return {
      frame(f) { const b = new Uint8Array(W0 * H0); for (let y = 0; y < H0; y++) for (let x = 0; x < W0; x++) b[y * W0 + x] = (f[y * 40 + (x >> 3)] >> (7 - (x & 7))) & 1; bits = b; render(); },
      clear() { bits = new Uint8Array(W0 * H0); render(); },
    };
  })();

  // ---------------- connection ----------------
  function connect() {
    try { ws = new WebSocket(wsUrl); } catch (e) { setTimeout(connect, 2000); return; }
    ws.binaryType = "arraybuffer";
    ws.onopen = () => { connected = true; ws.send("hello"); showStatus(); if (editorLink.on) editorLink.on("open", ""); };
    ws.onclose = () => { connected = false; ws = null; if (panel.lib) panel.lib.on(false); showStatus(); setTimeout(connect, 2000); };
    ws.onmessage = (ev) => {
      if (typeof ev.data !== "string") {
        const b = new Uint8Array(ev.data), kind = b[0];
        if (kind === 0x4C) { panel.lcd.writeFrame(b.subarray(1, 3201)); if (RSL) RSL.frame(b.subarray(1, 3201)); }   // L
        else if (kind === 0x41) {                                                      // A: copy out of the odd offset first
          const c = new ArrayBuffer(b.length - 1); new Uint8Array(c).set(b.subarray(1));
          const s = new Int16Array(c), f = new Float32Array(s.length);
          for (let i = 0; i < s.length; i++) f[i] = s[i] / 32768;
          const st = window.ASeriesAudio; st.frames += f.length / 2;
          for (let i = 0; i < f.length; i += 32) { const v = Math.abs(f[i]); if (v > st.peak) st.peak = v; }
          if (anode && $("a4kSound").checked) anode.port.postMessage(f, [f.buffer]);
        } else if (kind === 0x44) download(b.slice(1), floppyName || "aseries_floppy.img");   // D
        else if (kind === 0x5A) {                                                     // Z: a zip from the floppy folder
          const z = b.indexOf(0, 1), name = new TextDecoder().decode(b.subarray(1, z));
          sendZip(name, b.slice(z + 1));
        }
        return;
      }
      const sp = ev.data.indexOf(" "), cmd = sp < 0 ? ev.data : ev.data.slice(0, sp), arg = sp < 0 ? "" : ev.data.slice(sp + 1);
      if (cmd === "leds") {
        const m = +arg;
        KEY_NAMES.forEach((n, i) => panel.led(n, !!(m & (1 << i))));
        panel.led("FLOPPY", !!(m & 0x10000));
        floppyWritten = !!(m & 0x20000); $("a4kSaveDisk").disabled = !floppyWritten && !floppyName;
      } else if (cmd === "status") { const p = arg.split(" "); machineS = +p[0]; turbo = p[1] === "1"; showStatus(); }
      else if (cmd === "note") { note = arg; showStatus(); }
      else if (cmd === "model") { running = arg === "A5005" ? "A5000" : "A4000"; showStatus(); }
      else if (cmd === "info") {
        const p = arg.split(" "); audioToPage = p[0] === "page"; $("a4kSimm").value = p[1]; if (p[2] === "on" && !panel.powered) panel.power(true);
        // the model: --model on the command line wins (the panel follows it), else the panel's own Model setting does
        if (p[3] && p[3] !== panelModel()) { if (p[4] === "1") { try { panel.settings.model = p[3]; } catch (e) {} } else send("model " + panelModel()); }
      }
      else if (cmd === "lcd-clear") { panel.lcd.clear(); if (RSL) RSL.clear(); }
      else if (cmd === "mo") { if (panel.midiOut) panel.midiOut(arg.split(" ").map((h) => parseInt(h, 16))); }
      else if (cmd === "eo" || cmd === "eq" || cmd === "eok" || cmd === "ed-state" || cmd === "ed-free-id" || cmd === "ed-keys-done") { if (editorLink.on) editorLink.on(cmd, arg); }
      else if (cmd === "setup") { if (panel.setup) panel.setup.show(JSON.parse(arg)); }
      else if (cmd === "setup-note") { if (panel.setup) panel.setup.note(arg); }
      else if (cmd === "fs") { if (panel.setup) panel.setup.browse(JSON.parse(arg)); }
      else if (cmd === "drives") { if (panel.lib) { panel.lib.on(true); panel.lib.drives(JSON.parse(arg)); } }   // (the hello's answer: this page has FILES / DRIVES)
      else if (cmd === "lib") { if (panel.lib) panel.lib.list(JSON.parse(arg)); }
      else if (cmd === "lib-note") { if (panel.lib) panel.lib.note(arg); if (panel.setup) panel.setup.note(arg); note = arg; showStatus(); }
      else if (cmd === "lib-changed") { if (panel.lib && panel.lib.active) send("lib-list " + panel.lib.rel); }
      else if (cmd === "hostfiles") {
        if (panel.lib) return;                                         // (FILES lists the library itself)
        const h = JSON.parse(arg), conv = (l) => l.map((e) => ({ name: e.n, size: e.s }));
        if (panel.floppy && panel.floppy.host) panel.floppy.host(conv(h.floppies));
        if (panel.drive && panel.drive.host) panel.drive.host(conv(h.drives));
      }
      else if (cmd === "scsi-in") { const k = arg.indexOf(" "); driveIds[arg.slice(k + 1)] = +arg.slice(0, k); if (editorLink.on) editorLink.on(cmd, arg); }
      else if (cmd === "log") showLog(new TextDecoder("latin1").decode(Uint8Array.from(atob(arg), (c) => c.charCodeAt(0))));
    };
  }
  connect();
  setInterval(showStatus, 1000);

  // ---------------- uploads: files go to the emulator in 384 KB base64 pieces, one at a time ----------------
  let uploadChain = Promise.resolve(), floppyName = "";
  function b64(bytes) { let s = ""; for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000)); return btoa(s); }
  function upload(head, blob, label) {
    uploadChain = uploadChain.then(async () => {
      if (!connected) { note = label + ": not connected"; showStatus(); return; }
      ws.send("up-begin " + head.replace("SIZE", String(blob.size)));
      const CH = 384 * 1024;
      for (let off = 0; off < blob.size; off += CH) {
        const part = new Uint8Array(await blob.slice(off, off + CH).arrayBuffer());
        while (ws && ws.bufferedAmount > 4 * 1024 * 1024) await new Promise((r) => setTimeout(r, 20));
        if (!ws) return;
        ws.send("up-data " + b64(part));
        if (blob.size > 4 * CH) { note = label + ": " + Math.round(100 * Math.min(1, (off + CH) / blob.size)) + "%"; showStatus(); }
      }
      ws.send("up-end");
    }).catch((e) => { note = label + ": " + e.message; showStatus(); });
  }
  // ---------------- CD-ROM images (SCSI id 4): .iso / .cdr / .toast, .bin (raw 2352- or 2048-byte sectors; its .cue is used when it
  // is next to it), .cue (with the .bin / .wav files it names, from the same browser view), .ccd (CloneCD: its .img), and .img when
  // the strip's ".img" choice or its contents say CD.  The emulator reads the tracks (src/cd_image.hpp).
  const extOf = (n) => { const m = /\.([^.\/\\]+)$/.exec(n || ""); return m ? m[1].toLowerCase() : ""; };
  async function looksCd(file) {
    const h = new Uint8Array(await file.slice(0, 12).arrayBuffer());
    if (h.length === 12 && h[0] === 0 && h[11] === 0 && h.subarray(1, 11).every((b) => b === 0xFF)) return true;   // raw sector sync
    const iso = new Uint8Array(await file.slice(0x8001, 0x8006).arrayBuffer());
    return String.fromCharCode.apply(null, iso) === "CD001";
  }
  async function isCdFile(name, file) {
    const ext = extOf(name);
    if (["iso", "cdr", "toast", "bin", "cue", "ccd"].includes(ext)) return true;
    if (ext !== "img") return false;
    const how = $("a4kImg").value;
    return how === "cd" || (how === "auto" && file && await looksCd(file));
  }
  editorLink.uploadDisk = (id, name, bytes) => upload("scsi SIZE " + id + " 0 " + name, new Blob([bytes]), name);   // the editor's transfer disk
  function queueText(text) { uploadChain = uploadChain.then(() => send(text)); }
  // lookup(name) -> a File from the same place (the drive list or the folder) or null
  async function mountCd(name, file, lookup) {
    const ext = extOf(name), find = async (n) => { try { return lookup ? await lookup(n) : null; } catch (e) { return null; } };
    if (ext === "cue") return sendCue(name, file, find);
    if (ext === "ccd") {
      const img = await find(name.replace(/\.ccd$/i, ".img"));
      if (!img) { note = name + ": its .img is not next to it"; showStatus(); return; }
      return sendScsi(4, true, img.name, img);
    }
    if (ext === "bin") { const cue = await find(name.replace(/\.bin$/i, ".cue")); if (cue) return sendCue(cue.name, cue, find); }
    sendScsi(4, true, name, file);
  }
  async function sendCue(name, file, find) {
    const text = await file.text();
    const names = [...text.matchAll(/^\s*FILE\s+(?:"([^"]+)"|(\S+))/gmi)].map((m) => (m[1] || m[2]).split(/[\\/]/).pop());
    if (!names.length) { note = name + ": no FILE in the cue sheet"; showStatus(); return; }
    const files = [];
    for (const n of names) {
      const f = await find(n);
      if (!f) { note = name + ": " + n + " is not next to it (add it to the same browser view)"; showStatus(); return; }
      files.push(f);
    }
    files.forEach((f, i) => upload("cdpart SIZE 4 " + names[i], f, names[i]));
    queueText("cd-cue 4 " + b64(new TextEncoder().encode(text)) + " " + name);
  }
  const driveIds = {};                                              // drive image -> the SCSI id it went to
  const driveLookup = (n) => (panel.drive && panel.drive.file ? panel.drive.file(n) : null);
  const folderLookup = (n) => (panel.folder && panel.folder.file ? panel.folder.file(n) : null);
  const sendFloppy = (name, bytes) => { floppyName = name.replace(/\.zip$/i, ".img"); upload("floppy SIZE " + name, new Blob([bytes]), name); };
  const sendScsi = (id, cdrom, name, blob) => upload("scsi SIZE " + id + " " + (cdrom ? 1 : 0) + " " + name, blob, name);
  async function sendZip(name, bytes) {
    try {
      const r = await V.fromZip(bytes, name);
      if (r.kind === "floppy") sendFloppy(name, r.image); else sendScsi(5, false, name, new Blob([r.image]));
    } catch (e) { note = name + ": " + e.message; showStatus(); }
  }
  const isZip = (name, b) => /\.zip$/i.test(name || "") || (b && b[0] === 0x50 && b[1] === 0x4B && b[2] === 3 && b[3] === 4);

  // ---------------- panel -> emulator ----------------
  panel.on("button", ({ name, down }) => send("key " + name + " " + (down ? 1 : 0)));
  panel.on("encoder", ({ index, delta }) => send("enc " + (index - 1) + " " + delta));
  panel.on("encoderclick", ({ index }) => send("push " + index));
  // (clock, Start / Stop and Song Position go too: the emulator passes them on when Setup's MIDI sync is on)
  panel.on("midi", ({ data }) => { if (data && data.length && data[0] !== 0xFE) send("midi " + data.map((x) => x.toString(16)).join(" ")); });
  panel.on("pot", ({ name, value }) => {
    if (name !== "MASTER_VOL") return;
    masterVol = value;
    if (gain) gain.gain.setTargetAtTime(volGain(value), actx.currentTime, 0.02);
    send("vol " + value.toFixed(3));                               // for a local audio device
  });
  panel.on("power", ({ on }) => send("power " + (on ? 1 : 0)));    // Settings / toolbar (the rocker opens Settings)
  panel.on("reset", () => { if (anode) anode.port.postMessage("flush"); send("reset"); });
  panel.on("firmware", ({ name, data }) => upload("firmware SIZE " + name, new Blob([data]), name));
  // the panel's Model setting picks the machine: A5005 = the A5000 (master + slave processor, needs 0475slv1.pgm too)
  function panelModel() {
    try { const st = panel.settings || {}; return (st.model || (st.values && st.values.model)) === "A5005" ? "A5005" : "A4004"; } catch (e) { return "A4004"; }
  }
  panel.on("settings", ({ key, value }) => { if (key === "model") send("model " + (value === "A5005" ? "A5005" : "A4004")); });
  // Setup... (the panel's Settings): the emulator's folders, MIDI ports, MIDI sync, audio and options
  panel.on("setup", (e) => {
    if (!e || !connected) { if (panel.setup && e && e.action === "open") panel.setup.note("not connected to the emulator"); return; }
    if (e.action === "open") send("setup-get");
    else if (e.action === "set") send("set " + e.key + " " + e.value);
    else if (e.action === "apply") send("setup-apply " + [e.rom, e.images, e.floppies, e.eeprom].concat(e.scsiFolder === undefined ? [] : [e.scsiFolder, String(e.scsiFolderId)])
      .map((v) => (v || "").replace(/\t/g, " ")).join("\t"));
    else if (e.action === "restart") { if (anode) anode.port.postMessage("flush"); send("restart"); }
    else if (e.action === "writeback") send("writeback-now");
    else if (e.action === "browse") send("fs-list " + (e.path || ""));
    else if (e.action === "drive") send("drive-act " + e.act);
  });
  // the browser's FILES / DRIVES (the emulator's library folder, Setup): what to list, what to load or take out
  panel.on("lib", (e) => {
    if (!e || !connected) return;
    if (e.action === "list") send("lib-list " + (e.rel || ""));
    else if (e.action === "open") send("lib-open " + e.rel);
    else if (e.action === "drives") send("drives");
    else if (e.action === "act") send("drive-act " + e.act);
  });
  panel.on("floppy", ({ inserted, name, data, host }) => {
    if (!inserted) { send("eject"); return; }
    if (host) { floppyName = name; send("floppy-file " + name); return; }   // from the emulator's floppy folder
    const b = new Uint8Array(data);
    if (isZip(name, b)) sendZip(name, b); else sendFloppy(name, b);
  });
  panel.on("drive", async ({ inserted, name, file, host }) => {
    if (!inserted) { send("scsi-out " + (driveIds[name] !== undefined ? driveIds[name] : 0)); delete driveIds[name]; return; }
    if (host) { send("scsi-file " + $("a4kImg").value + " " + name); return; }   // from the emulator's image folder (it answers scsi-in)
    if (!file) return;
    if (await isCdFile(name, file)) { driveIds[name] = 4; mountCd(name, file, driveLookup); }
    else { driveIds[name] = 0; sendScsi(0, false, name, file); }
  });
  panel.on("folderfile", async ({ name, file }) => {
    if (!file) return;
    const kind = V.kind(name, file.size);
    if (kind !== "floppy" && kind !== "zip" && await isCdFile(name, file)) return mountCd(name, file, folderLookup);
    if (kind === "zip") sendZip(name, new Uint8Array(await file.arrayBuffer()));
    else if (kind === "floppy") sendFloppy(name, new Uint8Array(await file.arrayBuffer()));
    else if (kind === "cdrom" || kind === "disk") sendScsi(kind === "cdrom" ? 4 : 0, kind === "cdrom", name, file);
    else if (file.size <= 1457664) {
      const img = V.fat12Floppy(file.name, new Uint8Array(await file.arrayBuffer()), "FOLDER");
      sendFloppy(name, img);
      note = name + " on a floppy: DISK, F6 (Import), knob 4 to the file, push knob 4, knob 5 = YES"; showStatus();
    } else { const vol = V.fat16Volume(file.name, file, "FOLDER"); if (vol) sendScsi(5, false, name, vol.blob()); }
  });
  $("a4kTurbo").onchange = (e) => send("turbo " + (e.target.checked ? 1 : 0));
  $("a4kSimm").onchange = (e) => send("simm " + e.target.value);
  $("a4kSound").onchange = (e) => { if (e.target.checked) ensureAudio(); else if (anode) anode.port.postMessage("flush"); };
  $("a4kSaveDisk").onclick = () => send("save-floppy");
  $("a4kLog").onclick = () => { if (logBox) { logBox.remove(); logBox = null; } else send("console"); };
  const held = {};                                                  // Shift+1..5 = knob push, held while the key is
  addEventListener("keydown", (e) => { const m = /^Digit([1-5])$/.exec(e.code); if (m && e.shiftKey && !e.repeat) { held[m[1]] = true; send("key KNOB" + m[1] + " 1"); e.preventDefault(); } });
  addEventListener("keyup", (e) => { const m = /^Digit([1-5])$/.exec(e.code); if (m && held[m[1]]) { held[m[1]] = false; send("key KNOB" + m[1] + " 0"); } });

  function download(bytes, name) {
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([bytes], { type: "application/octet-stream" }));
    a.download = name.replace(/(\.[^.]*)?$/, "_saved$1");
    a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 10000);
  }
  let logBox = null;
  function showLog(text) {
    if (!logBox) {
      logBox = document.createElement("pre");
      logBox.style.cssText = "position:fixed;right:8px;bottom:48px;z-index:51;max-height:60vh;max-width:min(560px,calc(100vw - 32px));overflow:auto;" +
        "background:#111;color:#cfc;font:11px ui-monospace,monospace;padding:8px;border-radius:6px;margin:0;white-space:pre-wrap";
      logBox.onclick = () => { logBox.remove(); logBox = null; };
      if (emuHost) { logBox.style.position = "static"; logBox.style.maxHeight = "40vh"; logBox.style.maxWidth = "none"; logBox.style.marginTop = "8px"; emuHost.appendChild(logBox); }   // in Settings, under the strip
      else document.body.appendChild(logBox);
    }
    logBox.textContent = text || "(no text yet)";
    logBox.scrollTop = logBox.scrollHeight;
  }
  showStatus();
})();
