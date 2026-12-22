// Loads web/aseries.wasm and wraps its C API (web/aseries_wasm.cpp).  Works in a browser, a Web Worker and Node.
//   const core = await ASeriesCore.load(wasmBytes);  core.init(firmwareBytes) ...
(function (root) {
  "use strict";

  // The few WASI calls the C++ runtime makes: no files, no environment; stdout / stderr go to the console.
  function wasiImports(getMemory) {
    const td = new TextDecoder();
    const out = { 1: "", 2: "" };
    const ENOSYS = 52, EBADF = 8;
    return {
      environ_get: () => 0,
      environ_sizes_get: (pc, ps) => { const v = new DataView(getMemory().buffer); v.setUint32(pc, 0, true); v.setUint32(ps, 0, true); return 0; },
      clock_time_get: (id, precision, ptime) => {
        const ns = BigInt(Math.round((id === 0 ? Date.now() : performance.now()) * 1e6));
        new DataView(getMemory().buffer).setBigUint64(ptime, ns, true);
        return 0;
      },
      clock_res_get: (id, pres) => { new DataView(getMemory().buffer).setBigUint64(pres, 1000n, true); return 0; },
      random_get: (p, n) => { const b = new Uint8Array(getMemory().buffer, p, n); for (let i = 0; i < n; i++) b[i] = (Math.random() * 256) | 0; return 0; },
      fd_close: () => 0,
      fd_fdstat_get: () => EBADF,
      fd_fdstat_set_flags: () => ENOSYS,
      fd_prestat_get: () => EBADF,
      fd_prestat_dir_name: () => EBADF,
      fd_read: () => EBADF,
      fd_seek: () => ENOSYS,
      path_open: () => ENOSYS,
      proc_exit: (code) => { throw new Error("aseries core exited (" + code + ")"); },
      fd_write: (fd, iovs, n, pwritten) => {
        const mem = getMemory(), v = new DataView(mem.buffer);
        let total = 0;
        for (let i = 0; i < n; i++) {
          const p = v.getUint32(iovs + i * 8, true), len = v.getUint32(iovs + i * 8 + 4, true);
          if (fd === 1 || fd === 2) out[fd] += td.decode(new Uint8Array(mem.buffer, p, len));
          total += len;
        }
        for (const k of [1, 2]) { let j; while ((j = out[k].indexOf("\n")) >= 0) { (k === 1 ? console.log : console.warn)(out[k].slice(0, j)); out[k] = out[k].slice(j + 1); } }
        v.setUint32(pwritten, total, true);
        return 0;
      },
    };
  }

  // Key codes of the firmware's test-mode key table (0x1A9428) and the panel page's button names.
  const KEYS = { F1: 0, F2: 1, F3: 2, F4: 3, F5: 4, F6: 5, COMMAND: 6, ASSIGNABLE: 7, AUDITION: 8,
                 PLAY: 9, EDIT: 10, REC: 11, DISK: 12, UTILITY: 13, KNOB1: 14, KNOB2: 15, KNOB3: 16, KNOB4: 17, KNOB5: 18 };
  // F1-F6 are the PROGRAM, SAMPLE, EASY EDIT, EFFECT, SETUP, CONTROL keys.
  const KEY_NAMES = Object.keys(KEYS);

  async function load(wasmBytes) {
    let memory = null;
    const hostReaders = {};   // SCSI id -> (offset, Uint8Array dst) for targets read on demand
    const a4k_host = {
      read: (id, off, ptr, n) => {
        const dst = new Uint8Array(memory.buffer, ptr, n), r = hostReaders[id];
        if (r) r(off, dst); else dst.fill(0);
      },
    };
    const { instance } = await WebAssembly.instantiate(wasmBytes, { wasi_snapshot_preview1: wasiImports(() => memory), a4k_host });
    const x = instance.exports;
    memory = x.memory;
    if (x._initialize) x._initialize();
    const bytes = (p, n) => new Uint8Array(memory.buffer, p, n);
    const td = new TextDecoder("latin1");
    return {
      KEYS, KEY_NAMES,
      init(fw, simmMb) {
        x.a4k_simm(simmMb | 0);                                              // SIMMs: 0 (4 MB on the board), 32, 64 or 128 MB
        const p = x.a4k_alloc(fw.length);
        bytes(p, fw.length).set(fw);
        const r = x.a4k_init(p, fw.length);
        if (r) throw new Error(r === 1 ? "not a valid A4000/5000 update file" : "the firmware image does not fit the flash");
      },
      eeprom() { return bytes(x.a4k_eeprom(), x.a4k_eeprom_size()); },     // live view: copy it to keep it
      setEeprom(data) { const e = bytes(x.a4k_eeprom(), x.a4k_eeprom_size()); e.set(data.subarray(0, e.length)); },
      run(ms) { return x.a4k_run(ms); },
      key(name, down) { const c = typeof name === "number" ? name : KEYS[name]; if (c !== undefined) x.a4k_key(c, down ? 1 : 0); },
      encoder(index, delta) { x.a4k_encoder(index, delta); },               // index 0-4
      frame() { return bytes(x.a4k_frame(), 3200).slice(); },               // 320x80, 1 bpp, MSB first
      leds() { const m = x.a4k_leds(); const r = {}; KEY_NAMES.slice(0, 14).forEach((n, i) => { r[n] = !!(m & (1 << i)); }); return r; },
      // floppy: a raw image (1440 / 720 / 1200 / 1232 KB); returns false for other sizes
      insertDisk(data, writeProtect) { const p = x.a4k_alloc_disk(data.length); bytes(p, data.length).set(data); return x.a4k_disk_insert(data.length, writeProtect ? 1 : 0) === 0; },
      ejectDisk() { x.a4k_disk_eject(); },
      diskDirty() { return !!x.a4k_disk_dirty(); },
      diskImage() { const n = x.a4k_disk_size(); const d = n ? bytes(x.a4k_disk_data(), n).slice() : new Uint8Array(0); x.a4k_disk_clean(); return d; },
      // SCSI: a disk image (512-byte blocks) or a CD-ROM image (2048-byte blocks) at id 0-6
      attachScsi(id, data, cdrom) { const p = x.a4k_alloc_disk(data.length); bytes(p, data.length).set(data); return x.a4k_scsi_attach(id, data.length, cdrom ? 1 : 0) === 0; },
      detachScsi(id) { x.a4k_scsi_detach(id); delete hostReaders[id]; },
      scsiDirty(id) { return !!x.a4k_scsi_dirty(id); },
      // a SCSI target read on demand: read(offset, dst) fills dst from the image (sync); writes stay in the core (scsiOverlay)
      attachScsiHost(id, size, read, cdrom) { hostReaders[id] = read; return x.a4k_scsi_attach_host(id, size, cdrom ? 1 : 0) === 0; },
      scsiOverlay(id) {                                                     // [{ block (512-byte index), data }] written so far
        const n = x.a4k_scsi_ovl_count(id), out = [];
        for (let i = 0; i < n; i++) out.push({ block: x.a4k_scsi_ovl_block(i), data: bytes(x.a4k_scsi_ovl_data(i), 512).slice() });
        return out;
      },
      scsiClean(id) { x.a4k_scsi_clean(id); },
      scsiImage(id) { const n = x.a4k_scsi_size(id); return n ? bytes(x.a4k_scsi_data(id), n).slice() : new Uint8Array(0); },
      fdcControl() { return x.a4k_fdc_control(); },
      // sound: everything rendered since the last call, as interleaved stereo Float32 (44.1 kHz)
      audio() {
        const parts = []; let total = 0;
        for (;;) {
          const n = x.a4k_audio_take(8192); if (!n) break;
          const s = new Int16Array(memory.buffer, x.a4k_audio_buf(), 2 * n), f = new Float32Array(2 * n);
          for (let i = 0; i < f.length; i++) f[i] = s[i] / 32768;
          parts.push(f); total += f.length;
          if (n < 8192) break;
        }
        if (parts.length === 1) return parts[0];
        const out = new Float32Array(total); let o = 0; for (const p of parts) { out.set(p, o); o += p.length; }
        return out;
      },
      voices() { return x.a4k_voices(); },
      midi(data) { for (let o = 0; o < data.length; o += 256) { const c = data.subarray(o, o + 256); bytes(x.a4k_midi_buf(), c.length).set(c); x.a4k_midi(c.length); } },
      console() { return td.decode(bytes(x.a4k_console(), x.a4k_console_len())); },
    };
  }

  const api = { load, KEYS, KEY_NAMES };
  if (typeof module !== "undefined" && module.exports) module.exports = api;
  else root.ASeriesCore = api;
})(typeof self !== "undefined" ? self : this);
