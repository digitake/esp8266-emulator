// Promise API over vkz.js (the VKZ1 codec built to WASM, see `make wasm`).
//   const vkz = await VKZ.load('vkz.js');          // path to the emscripten module (SINGLE_FILE, no .wasm needed)
//   vkz.encodeRaw(Uint8Array raw, nch, rateHz, {ids, chunk, layout}) -> Uint8Array   raw = --gpio-raw layout (nch bytes / 8 samples)
//   vkz.decodeRaw(Uint8Array)  -> { raw, nch, rate }
//   vkz.toVcd(Uint8Array)      -> string (VCD text, 1 ns timescale)
//   vkz.fromVcd(string|Uint8Array, {rate, chunk, layout}) -> Uint8Array    (rate 0/omitted: derive from timestamps)
//   vkz.fromCsv(string|Uint8Array, {rate, chunk, layout}) -> Uint8Array    Saleae Logic digital CSV export (rate 0/omitted: detected)
// opt.chunk = frames per independent chunk (default 65536, 0 = whole capture as one chunk);
// opt.layout = 0 interleaved frames, or 8/16/32/64/128/256 samples per symbol, one channel at a time (default 8).
(function (root) {
  let loading = null;
  function load(src) {
    if (loading) return loading;
    loading = new Promise((resolve, reject) => {
      const boot = () => (root.createVkz || (typeof createVkz !== 'undefined' && createVkz))().then(M => resolve(wrap(M)), reject);
      if (root.createVkz) return boot();
      if (typeof importScripts === 'function') { try { importScripts(src || 'vkz.js'); } catch (e) { return reject(e); } return boot(); }
      const s = document.createElement('script'); s.src = src || 'vkz.js'; s.onload = boot; s.onerror = () => reject(new Error('cannot load ' + (src || 'vkz.js'))); document.head.appendChild(s);
    });
    return loading;
  }
  function wrap(M) {
    const f = n => M['_' + n];
    const put = bytes => { const p = f('malloc')(bytes.length || 1); M.HEAPU8.set(bytes, p); return p; };
    const take = (p, n) => { const out = M.HEAPU8.slice(p, p + n); f('vkzw_free')(p); return out; };
    const err = () => M.UTF8ToString(f('vkzw_error')());
    const result = p => { if (!p) throw new Error(err() || 'VKZ conversion failed'); return p; };
    const u8 = x => typeof x === 'string' ? new TextEncoder().encode(x) : x;
    return {
      encodeRaw(raw, nch, rate, opt = {}) {
        const rp = put(raw), ip = opt.ids ? put(Uint8Array.from(opt.ids)) : 0;
        const p = f('vkzw_encode_raw')(rp, raw.length, nch, rate >>> 0, ip, opt.chunk === undefined ? 65536 : opt.chunk, opt.layout === undefined ? 8 : opt.layout);
        f('free')(rp); if (ip) f('free')(ip);
        return take(result(p), f('vkzw_out_len')());
      },
      decodeRaw(vkz) {
        const vp = put(vkz), p = f('vkzw_decode_raw')(vp, vkz.length); f('free')(vp);
        result(p);
        const nch = f('vkzw_out_nch')(), rate = f('vkzw_out_rate')();
        return { raw: take(p, f('vkzw_out_len')()), nch, rate };
      },
      toVcd(vkz) {
        const vp = put(vkz), p = f('vkzw_to_vcd')(vp, vkz.length); f('free')(vp);
        result(p);
        const n = f('vkzw_out_len')(), s = new TextDecoder().decode(M.HEAPU8.subarray(p, p + n)); f('vkzw_free')(p);
        return s;
      },
      fromCsv(csv, opt = {}) {
        const b = u8(csv), vp = put(b);
        const p = f('vkzw_from_csv')(vp, b.length, (opt.rate || 0) >>> 0, opt.chunk === undefined ? 65536 : opt.chunk, opt.layout === undefined ? 8 : opt.layout); f('free')(vp);
        return take(result(p), f('vkzw_out_len')());
      },
      fromVcd(vcd, opt = {}) {
        const b = u8(vcd), vp = put(b);
        const p = f('vkzw_from_vcd')(vp, b.length, (opt.rate || 0) >>> 0, opt.chunk === undefined ? 65536 : opt.chunk, opt.layout === undefined ? 8 : opt.layout); f('free')(vp);
        return take(result(p), f('vkzw_out_len')());
      },
    };
  }
  root.VKZ = { load };
})(typeof self !== 'undefined' ? self : globalThis);
