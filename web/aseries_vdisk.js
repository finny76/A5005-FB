// Disks made from the user's files, for the core in the Web Worker (web/aseries_web.js):
//   ASeriesVDisk.blobReader(blob)            -> read(offset, dst): a large image (a File) read in slices, never copied whole
//   ASeriesVDisk.fat12Floppy(name, bytes)    -> a 1.44 MB FAT12 floppy image holding one file
//   ASeriesVDisk.fat16Volume(name, file)     -> { size, read, blob() }: a FAT16 volume (no partition table) holding one file, read on demand
//   ASeriesVDisk.kind(name, size)            -> "floppy" | "cdrom" | "disk" | "zip" | "file": what a file from the folder browser is
//   ASeriesVDisk.unzip(bytes)                -> Promise of [{ path, data }] (stored and deflated entries)
//   ASeriesVDisk.fromFiles(files, label)     -> { kind: "floppy" | "disk", image }: many files on a FAT12 floppy, or a FAT16 volume when
//                                             they do not fit; an A3000 / A4000 volume (YAMAHA.SYM) keeps its 8.3 names
//   ASeriesVDisk.fromZip(bytes, name)        -> Promise of the same, from a .zip of such files
// Blob reads are synchronous (FileReaderSync, so a worker only); in Node a blob can be { size, readSync(offset, length) }.
(function (root) {
  "use strict";

  const FLOPPY_SIZES = [1474560, 737280, 1228800, 1261568];

  function readBlob(blob, off, len) {
    if (blob.readSync) return blob.readSync(off, len);
    return new Uint8Array(new FileReaderSync().readAsArrayBuffer(blob.slice(off, off + len)));
  }

  // 1 MB chunks, the last 16 kept: the A4000 reads a few blocks at a time, and a slice per request would be slow
  function blobReader(blob) {
    const CH = 1 << 20, cache = new Map();
    const chunk = (i) => {
      let c = cache.get(i);
      if (c) { cache.delete(i); cache.set(i, c); return c; }
      const off = i * CH;
      c = off < blob.size ? readBlob(blob, off, Math.min(CH, blob.size - off)) : new Uint8Array(0);
      cache.set(i, c);
      if (cache.size > 16) cache.delete(cache.keys().next().value);
      return c;
    };
    return (off, dst) => {
      let done = 0;
      while (done < dst.length) {
        const p = off + done, i = Math.floor(p / CH), o = p - i * CH, c = chunk(i);
        const n = Math.min(dst.length - done, CH - o);
        if (o < c.length) dst.set(c.subarray(o, Math.min(c.length, o + n)), done);
        if (o + n > c.length) dst.fill(0, done + Math.max(0, c.length - o), done + n);
        done += n;
      }
    };
  }

  // segments [{ off, len, bytes | read }], anything not covered reads as zero
  function segmentsReader(segs) {
    return (off, dst) => {
      dst.fill(0);
      const end = off + dst.length;
      for (const s of segs) {
        const a = Math.max(off, s.off), b = Math.min(end, s.off + s.len);
        if (a >= b) continue;
        if (s.bytes) dst.set(s.bytes.subarray(a - s.off, b - s.off), a - off);
        else s.read(a - s.off, dst.subarray(a - off, b - off));
      }
    };
  }

  // 8.3 directory name: upper case, characters FAT allows, "~1" when the base is cut
  function shortName(name) {
    const clean = (t) => t.toUpperCase().replace(/[^A-Z0-9!#$%&'()\-@^_`{}~]/g, "_");
    const dot = name.lastIndexOf(".");
    let base = clean(dot > 0 ? name.slice(0, dot) : name).replace(/^_+$/, "") || "FILE", ext = clean(dot > 0 ? name.slice(dot + 1) : "").slice(0, 3);
    if (base.length > 8) base = base.slice(0, 6) + "~1";
    const out = new Uint8Array(11).fill(0x20);
    for (let i = 0; i < base.length; i++) out[i] = base.charCodeAt(i);
    for (let i = 0; i < ext.length; i++) out[8 + i] = ext.charCodeAt(i);
    return out;
  }
  function label11(text) {
    const out = new Uint8Array(11).fill(0x20), t = text.toUpperCase().replace(/[^A-Z0-9 _\-]/g, "_").slice(0, 11);
    for (let i = 0; i < t.length; i++) out[i] = t.charCodeAt(i);
    return out;
  }
  function dosTime(d) {
    return { time: (d.getHours() << 11) | (d.getMinutes() << 5) | (d.getSeconds() >> 1),
             date: ((Math.max(1980, d.getFullYear()) - 1980) << 9) | ((d.getMonth() + 1) << 5) | d.getDate() };
  }
  function dirEntry(v, at, name11, attr, cluster, size, when) {
    const u8 = new Uint8Array(v.buffer, v.byteOffset);
    u8.set(name11, at);
    v.setUint8(at + 11, attr);
    const t = dosTime(when);
    v.setUint16(at + 14, t.time, true); v.setUint16(at + 16, t.date, true); v.setUint16(at + 18, t.date, true);
    v.setUint16(at + 22, t.time, true); v.setUint16(at + 24, t.date, true);
    v.setUint16(at + 26, cluster, true); v.setUint32(at + 28, size, true);
  }
  // boot sector with a BPB; fat16 adds the extended fields' "FAT16"
  function bootSector(v, p) {
    const u8 = new Uint8Array(v.buffer, v.byteOffset, 512);
    u8.set([0xEB, 0x3C, 0x90], 0); u8.set([...("MSWIN4.1")].map((c) => c.charCodeAt(0)), 3);
    v.setUint16(11, 512, true); v.setUint8(13, p.spc); v.setUint16(14, 1, true); v.setUint8(16, 2); v.setUint16(17, p.rootEntries, true);
    if (p.total < 65536) v.setUint16(19, p.total, true); else v.setUint32(32, p.total, true);
    v.setUint8(21, p.media); v.setUint16(22, p.fatSecs, true); v.setUint16(24, p.spt, true); v.setUint16(26, p.heads, true);
    v.setUint8(36, p.media === 0xF0 ? 0 : 0x80); v.setUint8(38, 0x29); v.setUint32(39, 0x4A4D3034, true);
    u8.set(label11(p.label), 43); u8.set([...(p.fat16 ? "FAT16   " : "FAT12   ")].map((c) => c.charCodeAt(0)), 54);
    u8[510] = 0x55; u8[511] = 0xAA;
  }

  // a 1.44 MB FAT12 floppy with one file (up to 1,457,664 bytes)
  function fat12Floppy(name, bytes, label, when) {
    when = when || new Date();
    const img = new Uint8Array(1474560), v = new DataView(img.buffer);
    const p = { spc: 1, rootEntries: 224, total: 2880, media: 0xF0, fatSecs: 9, spt: 18, heads: 2, label: label || "A4000", fat16: false };
    bootSector(v, p);
    const dataSec = 1 + 2 * 9 + 14, clusters = Math.ceil(bytes.length / 512);
    if (dataSec + clusters > 2880) return null;
    const fat = new Uint8Array(9 * 512);
    const set12 = (n, val) => { const o = (n * 3) >> 1; if (n & 1) { fat[o] = (fat[o] & 0x0F) | ((val << 4) & 0xF0); fat[o + 1] = val >> 4; } else { fat[o] = val & 0xFF; fat[o + 1] = (fat[o + 1] & 0xF0) | ((val >> 8) & 0x0F); } };
    set12(0, 0xFF0); set12(1, 0xFFF);
    for (let c = 0; c < clusters; c++) set12(2 + c, c === clusters - 1 ? 0xFFF : 3 + c);
    img.set(fat, 512); img.set(fat, 512 + 9 * 512);
    const rootOff = (1 + 18) * 512;
    dirEntry(v, rootOff, label11(p.label), 0x08, 0, 0, when);
    dirEntry(v, rootOff + 32, shortName(name), 0x20, bytes.length ? 2 : 0, bytes.length, when);
    img.set(bytes, dataSec * 512);
    return img;
  }

  // a FAT16 volume with one file, at least 32 MB; the file's clusters are one run, read from the File itself
  function fat16Volume(name, file, label, when) {
    when = when || new Date();
    const MB = 1 << 20;
    const total = Math.ceil(Math.max(32 * MB, file.size + 4 * MB) / MB) * MB / 512;
    let spc = 4, clusters = 0, fatSecs = 0;
    for (;;) {
      clusters = Math.floor((total - 1 - 32) / spc);
      fatSecs = Math.ceil((clusters + 2) * 2 / 512);
      clusters = Math.floor((total - 1 - 2 * fatSecs - 32) / spc);
      if (clusters <= 65524 || spc >= 64) break;
      spc *= 2;
    }
    if (clusters > 65524) return null;                              // over 2 GB
    const p = { spc, rootEntries: 512, total, media: 0xF8, fatSecs, spt: 32, heads: 64, label: label || "A4000", fat16: true };
    const dataSec = 1 + 2 * fatSecs + 32, meta = new Uint8Array(dataSec * 512), v = new DataView(meta.buffer);
    bootSector(v, p);
    const cb = spc * 512, used = Math.ceil(file.size / cb);
    const fat = new DataView(new ArrayBuffer(fatSecs * 512));
    fat.setUint16(0, 0xFFF8, true); fat.setUint16(2, 0xFFFF, true);
    for (let c = 0; c < used; c++) fat.setUint16((2 + c) * 2, c === used - 1 ? 0xFFFF : 3 + c, true);
    meta.set(new Uint8Array(fat.buffer), 512); meta.set(new Uint8Array(fat.buffer), 512 + fatSecs * 512);
    const rootOff = (1 + 2 * fatSecs) * 512;
    dirEntry(v, rootOff, label11(p.label), 0x08, 0, 0, when);
    dirEntry(v, rootOff + 32, shortName(name), 0x20, file.size ? 2 : 0, file.size, when);
    const fr = blobReader(file);
    return { size: total * 512, read: segmentsReader([{ off: 0, len: meta.length, bytes: meta }, { off: meta.length, len: file.size, read: fr }]),
             // the whole volume as a Blob (the File itself is its data area, nothing is read): for sending it somewhere
             blob: () => new Blob([meta, file, new Uint8Array(total * 512 - meta.length - file.size)]) };
  }

  // ---- zip archives (central directory; extra fields are skipped by length, not parsed)
  async function inflateRaw(data) {
    if (typeof DecompressionStream !== "undefined") {
      const ds = new DecompressionStream("deflate-raw"), w = ds.writable.getWriter();
      w.write(data); w.close();
      return new Uint8Array(await new Response(ds.readable).arrayBuffer());
    }
    return new Uint8Array(require("zlib").inflateRawSync(data));
  }
  async function unzip(bytes) {
    const v = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength), td = new TextDecoder();
    let e = bytes.length - 22;
    while (e >= 0 && v.getUint32(e, true) !== 0x06054B50) e--;
    if (e < 0) throw new Error("not a zip file");
    const count = v.getUint16(e + 10, true);
    let p = v.getUint32(e + 16, true);
    const out = [];
    for (let i = 0; i < count; i++) {
      if (v.getUint32(p, true) !== 0x02014B50) throw new Error("broken zip directory");
      const method = v.getUint16(p + 10, true), csize = v.getUint32(p + 20, true), usize = v.getUint32(p + 24, true);
      const nlen = v.getUint16(p + 28, true), xlen = v.getUint16(p + 30, true), clen = v.getUint16(p + 32, true), loc = v.getUint32(p + 42, true);
      const path = td.decode(bytes.subarray(p + 46, p + 46 + nlen));
      p += 46 + nlen + xlen + clen;
      if (path.endsWith("/") || /(^|\/)(__MACOSX|\.DS_Store)/.test(path)) continue;
      const at = loc + 30 + v.getUint16(loc + 26, true) + v.getUint16(loc + 28, true), raw = bytes.subarray(at, at + csize);
      if (method === 0) out.push({ path, data: raw.slice() });
      else if (method === 8) { const d = await inflateRaw(raw); out.push({ path, data: d.length === usize ? d : d.subarray(0, usize) }); }
      else throw new Error(path + ": zip method " + method + " is not supported");
    }
    return out;
  }

  // ---- many files on one FAT volume, all in the root directory, laid out one after another
  function uniqueNames(files) {
    const seen = new Set();
    return files.map((f) => {
      let n = shortName(f.name), k = 1;
      const key = (x) => String.fromCharCode(...x);
      while (seen.has(key(n))) {                                     // BASE~k.EXT
        const base = String.fromCharCode(...n.subarray(0, 8)).trimEnd(), tag = "~" + (k++);
        const nb = (base.replace(/~\d+$/, "").slice(0, 8 - tag.length) + tag).padEnd(8, " ");
        n = new Uint8Array(11); for (let i = 0; i < 8; i++) n[i] = nb.charCodeAt(i); n.set(shortName(f.name).subarray(8), 8);
      }
      seen.add(key(n));
      return n;
    });
  }
  function fromFiles(files, label, when, diskOnly) {   // diskOnly: a FAT16 volume even when the files would fit a floppy
    when = when || new Date();
    const names = uniqueNames(files);
    const layout = (p) => {                                          // -> image, or null when it does not fit
      const total = p.total, dataSec = 1 + 2 * p.fatSecs + p.rootEntries * 32 / 512, cb = p.spc * 512;
      if (files.length + 1 > p.rootEntries) return null;
      const need = files.reduce((n, f) => n + Math.ceil(f.data.length / cb), 0);
      if (dataSec + need * p.spc > total) return null;
      const img = new Uint8Array(total * 512), v = new DataView(img.buffer);
      bootSector(v, p);
      const fat = new Uint8Array(p.fatSecs * 512), fv = new DataView(fat.buffer);
      const set = p.fat16 ? (n, val) => fv.setUint16(n * 2, val, true)
        : (n, val) => { const o = (n * 3) >> 1; if (n & 1) { fat[o] = (fat[o] & 0x0F) | ((val << 4) & 0xF0); fat[o + 1] = val >> 4; } else { fat[o] = val & 0xFF; fat[o + 1] = (fat[o + 1] & 0xF0) | ((val >> 8) & 0x0F); } };
      const eoc = p.fat16 ? 0xFFFF : 0xFFF;
      set(0, p.fat16 ? 0xFFF8 : 0xF00 | p.media); set(1, eoc);
      const rootOff = (1 + 2 * p.fatSecs) * 512;
      dirEntry(v, rootOff, label11(label), 0x08, 0, 0, when);
      let c = 2;
      files.forEach((f, i) => {
        const n = Math.ceil(f.data.length / cb);
        dirEntry(v, rootOff + 32 * (i + 1), names[i], 0x20, n ? c : 0, f.data.length, when);
        img.set(f.data, (dataSec + (c - 2) * p.spc) * 512);
        for (let k = 0; k < n; k++) set(c + k, k === n - 1 ? eoc : c + k + 1);
        c += n;
      });
      img.set(fat, 512); img.set(fat, 512 + p.fatSecs * 512);
      return img;
    };
    const fl = diskOnly ? null : layout({ spc: 1, rootEntries: 224, total: 2880, media: 0xF0, fatSecs: 9, spt: 18, heads: 2, label, fat16: false });
    if (fl && !diskOnly) return { kind: "floppy", image: fl };
    const MB = 1 << 20, bytes = files.reduce((n, f) => n + f.data.length, 0);
    // the editor's import disk (diskOnly) is sent to the server on every import, so it is kept small: 8 MB and up, 1 kB clusters
    const total = Math.ceil(Math.max((diskOnly ? 8 : 32) * MB, bytes * 1.05 + 4 * MB) / MB) * MB / 512;
    let spc = diskOnly ? 2 : 4, fatSecs = 0;
    for (;;) { const cl = Math.floor((total - 1 - 32) / spc); fatSecs = Math.ceil((cl + 2) * 2 / 512); if (Math.floor((total - 1 - 2 * fatSecs - 32) / spc) <= 65524 || spc >= 64) break; spc *= 2; }
    const hd = layout({ spc, rootEntries: 512, total, media: 0xF8, fatSecs, spt: 32, heads: 64, label, fat16: true });
    if (!hd) throw new Error("too many files or too large for one volume");
    return { kind: "disk", image: hd };
  }
  // the files of a zip as one volume: those in the folder holding YAMAHA.SYM (an A3000 / A4000 volume) if there is one, else all of them;
  // the label is the volume name from YAMAHA.SYM, else the zip's name
  async function fromZip(bytes, zipName) {
    let files = await unzip(bytes);
    const dir = (p) => p.includes("/") ? p.slice(0, p.lastIndexOf("/") + 1) : "";
    const sym = files.find((f) => /(^|\/)YAMAHA\.SYM$/i.test(f.path));
    if (sym) files = files.filter((f) => dir(f.path) === dir(sym.path));
    if (!files.length) throw new Error("the zip holds no files");
    let label = (zipName || "ZIP").replace(/\.zip$/i, "").replace(/^[0-9a-f]{8}-/, "");
    if (sym && sym.data.length > 17) { const t = String.fromCharCode(...sym.data.subarray(1, 17)).replace(/\0.*$/, "").trim(); if (t) label = t; }
    const named = files.map((f) => ({ name: f.path.slice(f.path.lastIndexOf("/") + 1), data: f.data }));
    return Object.assign(fromFiles(named, label), { label, count: named.length });
  }

  function kind(name, size) {
    if (/\.zip$/i.test(name)) return "zip";
    if (FLOPPY_SIZES.includes(size)) return "floppy";
    if (/\.(iso|cdr|toast)$/i.test(name) && size % 2048 === 0) return "cdrom";
    if (/\.(img|ima|hds|hdf|hda|dsk|raw|vhd)$/i.test(name) && size >= 4 * 1024 * 1024) return "disk";
    return "file";
  }

  const api = { blobReader, segmentsReader, fat12Floppy, fat16Volume, fromFiles, fromZip, unzip, kind, shortName, FLOPPY_SIZES };
  if (typeof module !== "undefined" && module.exports) module.exports = api;
  else root.ASeriesVDisk = api;
})(typeof self !== "undefined" ? self : this);
