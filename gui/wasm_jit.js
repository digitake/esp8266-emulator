// Experimental Xtensa LX106 -> WebAssembly Dynamic Basic-Block JIT (gui/wasm_jit.js)
// Standalone, zero-dependency WebAssembly binary emitter + Xtensa LX106 basic-block
// compiler sharing the emulator's linear WebAssembly.Memory directly.
//
// Works in both Web Workers (via importScripts('wasm_jit.js') -> self.XtensaWasmJit)
// and Node.js (via module.exports = { XtensaWasmJit, WasmBuilder }).
(function (root) {
  'use strict';

  // ---- ESP8266 Memory Map Constants (match src/emu.h) ----
  const DRAM_BASE     = 0x3FFE8000 >>> 0;
  const DRAM_SIZE     = 0x00018000 >>> 0;
  const IRAM_BASE     = 0x40100000 >>> 0;
  const IRAM_SIZE     = 0x00010000 >>> 0;
  const FLASHMAP_BASE = 0x40200000 >>> 0;
  const FLASHMAP_SIZE = 0x00100000 >>> 0;

  // Flat uint32_t descriptor indices (match src/components/wasm_jit_bridge.h)
  const WJIT_REGS_PTR      = 0;
  const WJIT_PC_PTR        = 1;
  const WJIT_SAR_PTR       = 2;
  const WJIT_DRAM_PTR      = 3;
  const WJIT_IRAM_PTR      = 4;
  const WJIT_ROM_PTR       = 5;
  const WJIT_FLASH_PTR     = 6;
  const WJIT_FLASH_SIZE    = 7;
  const WJIT_FLASH_MAP_OFF = 8;
  const WJIT_EPOCH         = 9;
  const WJIT_ICACHE_MODEL  = 10;
  const WJIT_ENABLED       = 11;
  const WJIT_TAG_PTR       = 12;
  const WJIT_FN_PTR        = 13;
  const WJIT_CACHE_MASK    = 14;

  const B4CONST  = [-1, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256];
  const B4CONSTU = [32768, 65536, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256];

  function sext(v, bits) {
    const sh = 32 - bits;
    return (v << sh) >> sh;
  }

  // ---- Minimal WebAssembly Binary Emitter ----
  const OP = {
    BLOCK: 0x02, LOOP: 0x03, END: 0x0B, BR: 0x0C, BR_IF: 0x0D, BR_TABLE: 0x0E, RETURN: 0x0F,
    IF: 0x04, ELSE: 0x05,
    LOCAL_GET: 0x20, LOCAL_SET: 0x21, LOCAL_TEE: 0x22,
    I32_LOAD: 0x28, I32_LOAD8_U: 0x2D, I32_LOAD16_S: 0x2E, I32_LOAD16_U: 0x2F,
    I32_STORE: 0x36, I32_STORE8: 0x3A, I32_STORE16: 0x3B,
    I32_CONST: 0x41,
    I32_EQZ: 0x45, I32_EQ: 0x46, I32_NE: 0x47,
    I32_LT_S: 0x48, I32_LT_U: 0x49, I32_GT_S: 0x4A, I32_GT_U: 0x4B,
    I32_LE_S: 0x4C, I32_LE_U: 0x4D, I32_GE_S: 0x4E, I32_GE_U: 0x4F,
    I32_ADD: 0x6A, I32_SUB: 0x6B, I32_MUL: 0x6C,
    I32_AND: 0x71, I32_OR: 0x72, I32_XOR: 0x73,
    I32_SHL: 0x74, I32_SHR_S: 0x75, I32_SHR_U: 0x76,
    I32_SELECT: 0x1B,
  };

  function uleb(out, v) {
    v >>>= 0;
    do {
      let b = v & 0x7F;
      v >>>= 7;
      if (v !== 0) b |= 0x80;
      out.push(b);
    } while (v !== 0);
  }

  function sleb(out, v) {
    v |= 0;
    let more = true;
    while (more) {
      let b = v & 0x7F;
      v >>= 7;
      if ((v === 0 && (b & 0x40) === 0) || (v === -1 && (b & 0x40) !== 0)) {
        more = false;
      } else {
        b |= 0x80;
      }
      out.push(b);
    }
  }

  function section(id, payload) {
    const out = [id];
    uleb(out, payload.length);
    for (let i = 0; i < payload.length; i++) out.push(payload[i]);
    return out;
  }

  class WasmBuilder {
    constructor() {
      this.code = [];
      this.nLocals = 0; // additional i32 locals beyond params
    }
    b(...bytes) { for (let i = 0; i < bytes.length; i++) this.code.push(bytes[i]); return this; }
    i32Const(v) { this.code.push(OP.I32_CONST); sleb(this.code, v | 0); return this; }
    localGet(idx) { this.code.push(OP.LOCAL_GET); uleb(this.code, idx); return this; }
    localSet(idx) { this.code.push(OP.LOCAL_SET); uleb(this.code, idx); return this; }
    localTee(idx) { this.code.push(OP.LOCAL_TEE); uleb(this.code, idx); return this; }
    load32(align, off)  { this.code.push(OP.I32_LOAD);     uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    load8u(align, off)  { this.code.push(OP.I32_LOAD8_U);  uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    load16u(align, off) { this.code.push(OP.I32_LOAD16_U); uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    load16s(align, off) { this.code.push(OP.I32_LOAD16_S); uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    store32(align, off) { this.code.push(OP.I32_STORE);    uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    store8(align, off)  { this.code.push(OP.I32_STORE8);   uleb(this.code, align); uleb(this.code, off >>> 0); return this; }
    store16(align, off) { this.code.push(OP.I32_STORE16);  uleb(this.code, align); uleb(this.code, off >>> 0); return this; }

    // Build a single-function module: (import "e" "m" (memory minPages))
    // (export "run" (func (param i32 i32 i32 i32) (result i32)))
    // Params: 0 = regsPtr, 1 = pcPtr, 2 = sarPtr, 3 = dramPtr
    // Returns: number of executed Xtensa instructions (writes next PC to *pcPtr).
    br(depth) { this.code.push(OP.BR); uleb(this.code, depth); return this; }
    brTable(targets, defTarget) {
      this.code.push(OP.BR_TABLE);
      uleb(this.code, targets.length);
      for (let i = 0; i < targets.length; i++) uleb(this.code, targets[i]);
      uleb(this.code, defTarget);
      return this;
    }

    build(minPages, nParams) {
      const np = nParams || 4;
      const paramTypes = [];
      for (let i = 0; i < np; i++) paramTypes.push(0x7F);
      // Type section: 1 func type: (i32 * np) -> (i32)
      const typeSec = section(1, [1, 0x60, np, ...paramTypes, 1, 0x7F]);
      // Import section: 1 import: "e"."m" memory minPages
      const impPayload = [1, 1, 0x65, 1, 0x6D, 0x02, 0x00];
      uleb(impPayload, minPages || 1);
      const importSec = section(2, impPayload);
      // Function section: 1 func of type 0
      const funcSec = section(3, [1, 0]);
      // Export section: 1 export "run" -> func 0
      const exportSec = section(7, [1, 3, 0x72, 0x75, 0x6E, 0x00, 0]);
      // Code section: 1 body
      const body = [];
      if (this.nLocals > 0) {
        body.push(1); // 1 local declaration group
        uleb(body, this.nLocals);
        body.push(0x7F); // i32
      } else {
        body.push(0);
      }
      for (let i = 0; i < this.code.length; i++) body.push(this.code[i]);
      body.push(OP.END);

      const codePayload = [1];
      uleb(codePayload, body.length);
      for (let i = 0; i < body.length; i++) codePayload.push(body[i]);
      const codeSec = section(10, codePayload);

      const totalLen = 8 + typeSec.length + importSec.length + funcSec.length + exportSec.length + codeSec.length;
      const bytes = new Uint8Array(totalLen);
      bytes.set([0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00], 0);
      let off = 8;
      for (const sec of [typeSec, importSec, funcSec, exportSec, codeSec]) {
        bytes.set(sec, off);
        off += sec.length;
      }
      return bytes;
    }
  }

  // ---- Xtensa LX106 Basic-Block Compiler ----
  class XtensaWasmJit {
    constructor(wasmMemory, infoPtr, opts) {
      this.memory = wasmMemory;
      this.infoPtr = infoPtr >>> 0;
      this.table = (opts && opts.wasmTable) ? opts.wasmTable : null;
      this.tableSlots = new Map(); // pc -> table slot index
      this.opts = Object.assign({
        hotThreshold: 16,
        maxBlockInsns: 64,
        maxCachedBlocks: 1024,
      }, opts || {});
      this.enabled = false;
      this.mode = 0;               // 0=off, 1=safe (respects iCache), 2=fast-flash (ignores iCache, immutable ROM)
      this.lastEpoch = 0;
      this.lastFlashMapOff = 0;
      this._buf = null;
      this._u32View = null;
      this._u8View = null;
      this._lastPc = -1;
      this._lastBlk = null;
      this.blocks = new Map();      // IRAM pc -> { fn, maxInsns, byteSize }
      this.flashBlocks = new Map(); // Immutable FlashMap pc -> { fn, maxInsns, byteSize }
      this.hotCounts = new Map();  // pc -> entry count
      this.blacklist = new Set();  // pc that starts with unsupported/MMIO opcode
      this.stats = {
        blocksCompiled: 0,
        blocksExecuted: 0,
        insnsExecuted: 0,
        sideExits: 0,
        invalidations: 0,
        compileMs: 0,
      };
    }

    _syncViews() {
      const buf = this.memory.buffer;
      if (buf !== this._buf) {
        this._buf = buf;
        this._u32View = new Uint32Array(buf);
        this._u8View = new Uint8Array(buf);
      }
    }
    _u32() { this._syncViews(); return this._u32View; }
    _u8()  { this._syncViews(); return this._u8View; }

    setMode(m) {
      this.mode = (m >= 0 && m <= 3) ? (m | 0) : 0;
      this.enabled = this.mode !== 0;
    }

    flush(iramOnly) {
      this.blocks.clear();
      if (!iramOnly) {
        this.flashBlocks.clear();
        this.hotCounts.clear();
        this.blacklist.clear();
      }
      this._lastPc = -1;
      this._lastBlk = null;
      this.stats.invalidations++;
    }

    // Resolve guest PC (IRAM or FlashMap) to byte offset in linear memory, or -1 if unmapped.
    _guestToHostOff(addr, u32) {
      addr >>>= 0;
      if (addr >= IRAM_BASE && addr < IRAM_BASE + IRAM_SIZE) {
        return (u32[(this.infoPtr >>> 2) + WJIT_IRAM_PTR] + (addr - IRAM_BASE)) >>> 0;
      }
      if (addr >= FLASHMAP_BASE && addr < FLASHMAP_BASE + FLASHMAP_SIZE) {
        const flashPtr = u32[(this.infoPtr >>> 2) + WJIT_FLASH_PTR];
        const flashSize = u32[(this.infoPtr >>> 2) + WJIT_FLASH_SIZE];
        const mapOff = u32[(this.infoPtr >>> 2) + WJIT_FLASH_MAP_OFF];
        const off = mapOff + (addr - FLASHMAP_BASE);
        if (flashPtr && off + 4 <= flashSize) return (flashPtr + off) >>> 0;
      }
      return -1;
    }

    _readInsn24(addr, u8, u32) {
      const h = this._guestToHostOff(addr, u32);
      if (h < 0 || h + 3 > u8.length) return -1;
      return (u8[h] | (u8[h + 1] << 8) | (u8[h + 2] << 16)) >>> 0;
    }

    _readLit32(addr, u8, u32) {
      const h = this._guestToHostOff(addr, u32);
      if (h < 0 || h + 4 > u8.length) return null;
      return (u8[h] | (u8[h + 1] << 8) | (u8[h + 2] << 16) | (u8[h + 3] << 24)) | 0;
    }

    // Compile a straight-line Xtensa LX106 basic block starting at startPc.
    compileBlock(startPc) {
      const t0 = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      const u32 = this._u32();
      const u8 = this._u8();

      // Params: 0=regsPtr, 1=pcPtr, 2=sarPtr, 3=dramPtr
      // Locals: 4=tmpAddr, 5=tmpVal, 6=tmp2
      const L_REGS = 0, L_PC = 1, L_SAR = 2, L_DRAM = 3;
      const L_ADDR = 4, L_VAL = 5, L_TMP = 6;
      const w = new WasmBuilder();
      w.nLocals = 3;

      const loadReg = (idx) => w.localGet(L_REGS).load32(2, (idx & 15) * 4);
      const storeRegStart = (idx) => w.localGet(L_REGS);
      const storeRegEnd = (idx) => w.store32(2, (idx & 15) * 4);

      const emitExit = (nextPc, count) => {
        w.localGet(L_PC).i32Const(nextPc | 0).store32(2, 0);
        w.i32Const(count).b(OP.RETURN);
      };

      // Emit a DRAM-only load/store with bounds + alignment check; side-exits before the insn if outside DRAM.
      const emitDramCheck = (pc, countSoFar, baseReg, immOff, alignMask, width) => {
        // tmpAddr = (a[baseReg] + immOff) - DRAM_BASE
        loadReg(baseReg);
        if (immOff !== 0) w.i32Const(immOff).b(OP.I32_ADD);
        w.i32Const(DRAM_BASE | 0).b(OP.I32_SUB).localTee(L_ADDR);
        // Check: (tmpAddr >= DRAM_SIZE - (width - 1)) || (tmpAddr & alignMask) != 0
        w.i32Const((DRAM_SIZE - (width - 1)) | 0).b(OP.I32_GE_U);
        if (alignMask !== 0) {
          w.localGet(L_ADDR).i32Const(alignMask).b(OP.I32_AND).b(OP.I32_OR);
        }
        w.b(OP.IF, 0x40);
        emitExit(pc, countSoFar);
        w.b(OP.END);
      };

      let pc = startPc >>> 0;
      let count = 0;
      let terminated = false;

      while (count < this.opts.maxBlockInsns && !terminated) {
        const raw = this._readInsn24(pc, u8, u32);
        if (raw < 0) break;
        const op0 = raw & 0xF;
        const t = (raw >>> 4) & 0xF;
        const s = (raw >>> 8) & 0xF;
        const r = (raw >>> 12) & 0xF;
        const op1 = (raw >>> 16) & 0xF;
        const op2 = (raw >>> 20) & 0xF;
        const isNarrow = op0 >= 8;
        const nextPc = (pc + (isNarrow ? 2 : 3)) >>> 0;

        if (isNarrow) {
          if (op0 === 8) { // L32I.N a[t], a[s], r<<2
            emitDramCheck(pc, count, s, r << 2, 3, 4);
            storeRegStart(t).localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD).load32(2, 0);
            storeRegEnd(t);
          } else if (op0 === 9) { // S32I.N a[t], a[s], r<<2
            emitDramCheck(pc, count, s, r << 2, 3, 4);
            w.localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD);
            loadReg(t).store32(2, 0);
          } else if (op0 === 10) { // ADD.N a[r] = a[s] + a[t]
            storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_ADD); storeRegEnd(r);
          } else if (op0 === 11) { // ADDI.N a[r] = a[s] + (t ? t : -1)
            storeRegStart(r); loadReg(s); w.i32Const(t ? t : -1).b(OP.I32_ADD); storeRegEnd(r);
          } else if (op0 === 12) {
            if ((t & 8) === 0) { // MOVI.N a[s] = imm
              let imm = ((t & 7) << 4) | r;
              if ((imm & 0x60) === 0x60) imm -= 128;
              storeRegStart(s).i32Const(imm); storeRegEnd(s);
            } else { // BEQZ.N / BNEZ.N
              const target = (pc + 4 + ((t & 3) << 4) + r) >>> 0;
              const isBnez = (t & 4) !== 0;
              w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
              loadReg(s);
              if (!isBnez) w.b(OP.I32_EQZ);
              w.b(OP.I32_SELECT).store32(2, 0);
              w.i32Const(count + 1).b(OP.RETURN);
              count++; terminated = true; break;
            }
          } else if (op0 === 13 && r === 0) { // MOV.N a[t] = a[s]
            if (t !== s) { storeRegStart(t); loadReg(s); storeRegEnd(t); }
          } else if (op0 === 13 && r === 15 && t === 0) { // RET.N: pc = a[0]
            w.localGet(L_PC); loadReg(0); w.store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (op0 === 13 && r === 15 && t === 3) { // NOP.N
            // no-op
          } else {
            break;
          }
          count++; pc = nextPc;
          continue;
        }

        // ---- 24-bit instructions ----
        let handled = true;
        if (op0 === 0) {
          if (op1 === 0) {
            if (op2 === 0 && r === 0 && t === 8) { // RET: pc = a[0]
              w.localGet(L_PC); loadReg(0); w.store32(2, 0);
              w.i32Const(count + 1).b(OP.RETURN);
              count++; terminated = true; break;
            } else if (op2 === 0 && r === 0 && t === 10) { // JX: pc = a[s]
              w.localGet(L_PC); loadReg(s); w.store32(2, 0);
              w.i32Const(count + 1).b(OP.RETURN);
              count++; terminated = true; break;
            } else if (op2 === 0 && r === 0 && t === 12) { // CALLX0: target=a[s], a[0]=nextPc, pc=target
              loadReg(s).localSet(L_TMP);
              storeRegStart(0).i32Const(nextPc | 0); storeRegEnd(0);
              w.localGet(L_PC).localGet(L_TMP).store32(2, 0);
              w.i32Const(count + 1).b(OP.RETURN);
              count++; terminated = true; break;
            } else if (op2 === 0 && r === 2) {
              // NOP
            } else if (op2 === 1) { // AND
              storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_AND); storeRegEnd(r);
            } else if (op2 === 2) { // OR
              storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_OR); storeRegEnd(r);
            } else if (op2 === 3) { // XOR
              storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_XOR); storeRegEnd(r);
            } else if (op2 === 4 && r === 0) { // SSR: sar = a[s] & 31
              w.localGet(L_SAR); loadReg(s).i32Const(31).b(OP.I32_AND).store32(2, 0);
            } else if (op2 === 4 && r === 1) { // SSL: sar = 32 - (a[s] & 31)
              w.localGet(L_SAR).i32Const(32); loadReg(s).i32Const(31).b(OP.I32_AND).b(OP.I32_SUB).store32(2, 0);
            } else if (op2 === 4 && r === 2) { // SSA8L: sar = (a[s] & 3) << 3
              w.localGet(L_SAR); loadReg(s).i32Const(3).b(OP.I32_AND).i32Const(3).b(OP.I32_SHL).store32(2, 0);
            } else if (op2 === 4 && r === 3) { // SSA8B: sar = 32 - ((a[s] & 3) << 3)
              w.localGet(L_SAR).i32Const(32); loadReg(s).i32Const(3).b(OP.I32_AND).i32Const(3).b(OP.I32_SHL).b(OP.I32_SUB).store32(2, 0);
            } else if (op2 === 4 && r === 4) { // SSAI: sar = s | ((t&1)<<4)
              w.localGet(L_SAR).i32Const(s | ((t & 1) << 4)).store32(2, 0);
            } else if (op2 >= 8 && op2 <= 15) {
              // 8:ADD 9:ADDX2 10:ADDX4 11:ADDX8 12:SUB 13:SUBX2 14:SUBX4 15:SUBX8
              const sh = (op2 - 8) & 3;
              const isSub = op2 >= 12;
              storeRegStart(r); loadReg(s);
              if (sh) w.i32Const(sh).b(OP.I32_SHL);
              loadReg(t);
              w.b(isSub ? OP.I32_SUB : OP.I32_ADD);
              storeRegEnd(r);
            } else if (op2 === 6 && s === 0) { // NEG a[r] = -a[t]
              storeRegStart(r).i32Const(0); loadReg(t); w.b(OP.I32_SUB); storeRegEnd(r);
            } else if (op2 === 6 && s === 1) { // ABS a[r] = abs(a[t])
              loadReg(t).localTee(L_VAL);
              w.i32Const(0).localGet(L_VAL).b(OP.I32_SUB); // -val
              w.localGet(L_VAL).i32Const(0).b(OP.I32_GE_S);
              w.b(OP.I32_SELECT).localSet(L_TMP);
              storeRegStart(r).localGet(L_TMP); storeRegEnd(r);
            } else {
              handled = false;
            }
          } else if (op1 === 1) {
            if (op2 === 0 || op2 === 1) { // SLLI: a[r] = a[s] << (32 - (((op2&1)<<4)|t))
              const sa = 32 - (((op2 & 1) << 4) | t);
              storeRegStart(r); loadReg(s).i32Const(sa & 31).b(OP.I32_SHL); storeRegEnd(r);
            } else if (op2 === 2 || op2 === 3) { // SRAI
              const sa = ((op2 & 1) << 4) | s;
              storeRegStart(r); loadReg(t).i32Const(sa & 31).b(OP.I32_SHR_S); storeRegEnd(r);
            } else if (op2 === 4) { // SRLI
              storeRegStart(r); loadReg(t).i32Const(s & 15).b(OP.I32_SHR_U); storeRegEnd(r);
            } else if (op2 === 9) { // SRL: a[r] = (sar >= 32 ? 0 : a[t] >>> sar)
              w.localGet(L_SAR).load32(2, 0).localTee(L_TMP);
              w.i32Const(32).b(OP.I32_GE_U);
              w.b(OP.IF, 0x40);
                storeRegStart(r).i32Const(0); storeRegEnd(r);
              w.b(OP.ELSE);
                storeRegStart(r); loadReg(t).localGet(L_TMP).b(OP.I32_SHR_U); storeRegEnd(r);
              w.b(OP.END);
            } else if (op2 === 10) { // SLL: a[r] = (sar >= 32 ? 0 : a[s] << (32 - sar))
              w.localGet(L_SAR).load32(2, 0).localTee(L_TMP);
              w.i32Const(32).b(OP.I32_GE_U);
              w.b(OP.IF, 0x40);
                storeRegStart(r).i32Const(0); storeRegEnd(r);
              w.b(OP.ELSE);
                storeRegStart(r); loadReg(s).i32Const(32).localGet(L_TMP).b(OP.I32_SUB).b(OP.I32_SHL); storeRegEnd(r);
              w.b(OP.END);
            } else if (op2 === 11) { // SRA: a[r] = a[t] >> min(sar, 31)
              w.localGet(L_SAR).load32(2, 0).localTee(L_TMP);
              w.i32Const(31).localGet(L_TMP).i32Const(31).b(OP.I32_GT_U).b(OP.I32_SELECT).localSet(L_TMP);
              storeRegStart(r); loadReg(t).localGet(L_TMP).b(OP.I32_SHR_S); storeRegEnd(r);
            } else {
              handled = false;
            }
          } else if (op1 === 2 && op2 === 8) { // MULL
            storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_MUL); storeRegEnd(r);
          } else if (op1 === 3 && op2 === 2) {
              const sh = 24 - t;
              storeRegStart(r); loadReg(s); if (sh > 0) w.i32Const(sh).b(OP.I32_SHL).i32Const(sh).b(OP.I32_SHR_S); storeRegEnd(r);
            } else if (op1 === 3 && op2 >= 8 && op2 <= 11) { // MOVEQZ/MOVNEZ/MOVLTZ/MOVGEZ
            storeRegStart(r); loadReg(s); loadReg(r); loadReg(t);
            if (op2 === 8) w.b(OP.I32_EQZ);
            else if (op2 === 10) w.i32Const(0).b(OP.I32_LT_S);
            else if (op2 === 11) w.i32Const(0).b(OP.I32_GE_S);
            w.b(OP.I32_SELECT); storeRegEnd(r);
          } else if (op1 === 4 || op1 === 5) { // EXTUI
            const shift = ((op1 & 1) << 4) | s;
            const mask = ((1 << (op2 + 1)) - 1) >>> 0;
            storeRegStart(r); loadReg(t);
            if (shift) w.i32Const(shift).b(OP.I32_SHR_U);
            w.i32Const(mask | 0).b(OP.I32_AND);
            storeRegEnd(r);
          } else {
            handled = false;
          }
        } else if (op0 === 1) { // L32R: literal pool load (const-folded from IRAM/Flash!)
          const litAddr = (((pc + 3) & ~3) + (((0xFFFF0000 | (raw >>> 8)) << 2) | 0)) >>> 0;
          const litVal = this._readLit32(litAddr, u8, u32);
          if (litVal === null) { handled = false; }
          else { storeRegStart(t).i32Const(litVal); storeRegEnd(t); }
        } else if (op0 === 2) {
          const imm8 = (raw >>> 16) & 0xFF;
          if (r === 0) { // L8UI
            emitDramCheck(pc, count, s, imm8, 0, 1);
            storeRegStart(t).localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD).load8u(0, 0); storeRegEnd(t);
          } else if (r === 1) { // L16UI
            emitDramCheck(pc, count, s, imm8 << 1, 1, 2);
            storeRegStart(t).localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD).load16u(1, 0); storeRegEnd(t);
          } else if (r === 2 || r === 11) { // L32I
            emitDramCheck(pc, count, s, imm8 << 2, 3, 4);
            storeRegStart(t).localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD).load32(2, 0); storeRegEnd(t);
          } else if (r === 4) { // S8I
            emitDramCheck(pc, count, s, imm8, 0, 1);
            w.localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD); loadReg(t).store8(0, 0);
          } else if (r === 5) { // S16I
            emitDramCheck(pc, count, s, imm8 << 1, 1, 2);
            w.localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD); loadReg(t).store16(1, 0);
          } else if (r === 6 || r === 15) { // S32I
            emitDramCheck(pc, count, s, imm8 << 2, 3, 4);
            w.localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD); loadReg(t).store32(2, 0);
          } else if (r === 7) { // cache prefetch -> NOP
            // no-op
          } else if (r === 9) { // L16SI
            emitDramCheck(pc, count, s, imm8 << 1, 1, 2);
            storeRegStart(t).localGet(L_DRAM).localGet(L_ADDR).b(OP.I32_ADD).load16s(1, 0); storeRegEnd(t);
          } else if (r === 10) { // MOVI
            const imm12 = sext((s << 8) | imm8, 12);
            storeRegStart(t).i32Const(imm12); storeRegEnd(t);
          } else if (r === 12) { // ADDI
            storeRegStart(t); loadReg(s).i32Const(sext(imm8, 8)).b(OP.I32_ADD); storeRegEnd(t);
          } else if (r === 13) { // ADDMI
            storeRegStart(t); loadReg(s).i32Const(sext(imm8, 8) << 8).b(OP.I32_ADD); storeRegEnd(t);
          } else {
            handled = false;
          }
        } else if (op0 === 5 && (t & 3) === 0) { // CALL0
          const target = (((pc & ~3) + (sext(raw >>> 6, 18) << 2) + 4) >>> 0);
          storeRegStart(0).i32Const(nextPc | 0); storeRegEnd(0);
          emitExit(target, count + 1);
          count++; terminated = true; break;
        } else if (op0 === 6) {
          const n = t & 3, m = t >>> 2;
          if (n === 0) { // J
            const target = (pc + 4 + sext(raw >>> 6, 18)) >>> 0;
            emitExit(target, count + 1);
            count++; terminated = true; break;
          } else if (n === 1) { // BEQZ/BNEZ/BLTZ/BGEZ
            const target = (pc + 4 + sext(raw >>> 12, 12)) >>> 0;
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s);
            if (m === 0) w.b(OP.I32_EQZ);
            else if (m === 2) w.i32Const(0).b(OP.I32_LT_S);
            else if (m === 3) w.i32Const(0).b(OP.I32_GE_S);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (n === 2) { // BEQI/BNEI/BLTI/BGEI
            const target = (pc + 4 + sext(raw >>> 16, 8)) >>> 0;
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s).i32Const(B4CONST[r]);
            w.b(m === 0 ? OP.I32_EQ : m === 1 ? OP.I32_NE : m === 2 ? OP.I32_LT_S : OP.I32_GE_S);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (n === 3 && m >= 2) { // BLTUI/BGEUI
            const target = (pc + 4 + sext(raw >>> 16, 8)) >>> 0;
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s).i32Const(B4CONSTU[r] | 0);
            w.b(m === 2 ? OP.I32_LT_U : OP.I32_GE_U);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else {
            handled = false;
          }
        } else if (op0 === 7) {
          const target = (pc + 4 + sext(raw >>> 16, 8)) >>> 0;
          if (r === 1 || r === 2 || r === 3 || r === 9 || r === 10 || r === 11) {
            const cmp = r === 1 ? OP.I32_EQ : r === 2 ? OP.I32_LT_S : r === 3 ? OP.I32_LT_U
                      : r === 9 ? OP.I32_NE : r === 10 ? OP.I32_GE_S : OP.I32_GE_U;
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s); loadReg(t); w.b(cmp);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (r === 0 || r === 8) { // BNONE (r=0) / BANY (r=8): (a[s] & a[t]) ==/!= 0
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s); loadReg(t); w.b(OP.I32_AND);
            if (r === 0) w.b(OP.I32_EQZ);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (r === 4 || r === 12) { // BALL (r=4) / BNALL (r=12): (~a[s] & a[t]) ==/!= 0
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s).i32Const(-1).b(OP.I32_XOR); loadReg(t); w.b(OP.I32_AND);
            if (r === 4) w.b(OP.I32_EQZ);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (r === 5 || r === 13) { // BBC (r=5) / BBS (r=13): (a[s] & (1 << (a[t] & 31))) ==/!= 0
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s).i32Const(1); loadReg(t).i32Const(31).b(OP.I32_AND).b(OP.I32_SHL).b(OP.I32_AND);
            if (r === 5) w.b(OP.I32_EQZ);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else if (r === 6 || r === 7 || r === 14 || r === 15) { // BBCI / BBSI
            const bit = ((r & 1) << 4) | t;
            const isSet = r >= 14;
            w.localGet(L_PC).i32Const(target | 0).i32Const(nextPc | 0);
            loadReg(s).i32Const((1 << bit) | 0).b(OP.I32_AND);
            if (!isSet) w.b(OP.I32_EQZ);
            w.b(OP.I32_SELECT).store32(2, 0);
            w.i32Const(count + 1).b(OP.RETURN);
            count++; terminated = true; break;
          } else {
            handled = false;
          }
        } else {
          handled = false;
        }

        if (!handled) break;
        count++;
        pc = nextPc;
      }

      if (count === 0) return null;
      if (!terminated) emitExit(pc, count);

      const minPages = Math.max(1, Math.ceil(this.memory.buffer.byteLength / 65536));
      const wasmBytes = w.build(minPages);
      const mod = new WebAssembly.Module(wasmBytes);
      const inst = new WebAssembly.Instance(mod, { e: { m: this.memory } });

      const t1 = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      this.stats.blocksCompiled++;
      this.stats.compileMs += (t1 - t0);
      return { fn: inst.exports.run, maxInsns: count, byteSize: wasmBytes.length };
    }


    // ---- Mode 3: Multi-Block / Loop Superblock Compiler (in-WASM call_indirect) ----
    _scanBlockInsns(startPc, u8, u32, maxInsns) {
      let pc = startPc >>> 0;
      const insns = [];
      let term = null;
      while (insns.length < maxInsns) {
        const raw = this._readInsn24(pc, u8, u32);
        if (raw < 0) break;
        const op0 = raw & 0xF;
        const t = (raw >>> 4) & 0xF;
        const s = (raw >>> 8) & 0xF;
        const r = (raw >>> 12) & 0xF;
        const op1 = (raw >>> 16) & 0xF;
        const op2 = (raw >>> 20) & 0xF;
        const isNarrow = op0 >= 8;
        const nextPc = (pc + (isNarrow ? 2 : 3)) >>> 0;
        const rec = { pc, nextPc, raw, op0, t, s, r, op1, op2, isNarrow };

        if (isNarrow) {
          if (op0 === 8 || op0 === 9 || op0 === 10 || op0 === 11 ||
              (op0 === 12 && (t & 8) === 0) || (op0 === 13 && r === 0) || (op0 === 13 && r === 15 && t === 3)) {
            insns.push(rec); pc = nextPc; continue;
          }
          if (op0 === 12 && (t & 8) !== 0) { // BEQZ.N / BNEZ.N
            rec.kind = 'cond';
            rec.target = (pc + 4 + ((t & 3) << 4) + r) >>> 0;
            insns.push(rec); term = rec; break;
          }
          if (op0 === 13 && r === 15 && t === 0) { // RET.N
            rec.kind = 'ret';
            insns.push(rec); term = rec; break;
          }
          break;
        }
        // 24-bit
        if (op0 === 0) {
          if (op1 === 0) {
            if (op2 === 0 && r === 0 && (t === 8 || t === 10 || t === 12)) {
              rec.kind = t === 8 ? 'ret' : t === 10 ? 'jx' : 'callx0';
              insns.push(rec); term = rec; break;
            }
            if ((op2 === 0 && r === 2) || (op2 >= 1 && op2 <= 3) ||
                (op2 === 4 && r <= 4) || (op2 === 6 && s <= 1) || (op2 >= 8 && op2 <= 15)) {
              insns.push(rec); pc = nextPc; continue;
            }
          } else if (op1 === 1 && (op2 <= 4 || (op2 >= 9 && op2 <= 13))) {
            insns.push(rec); pc = nextPc; continue;
          } else if ((op1 === 2 && op2 === 8) || (op1 === 3 && (op2 === 2 || (op2 >= 8 && op2 <= 11))) || op1 === 4 || op1 === 5) {
            insns.push(rec); pc = nextPc; continue;
          }
          break;
        } else if (op0 === 1) { // L32R
          const litAddr = (((pc + 3) & ~3) + (((0xFFFF0000 | (raw >>> 8)) << 2) | 0)) >>> 0;
          const litVal = this._readLit32(litAddr, u8, u32);
          if (litVal === null) break;
          rec.litVal = litVal;
          insns.push(rec); pc = nextPc; continue;
        } else if (op0 === 2) {
          if (r === 0 || r === 1 || r === 2 || r === 4 || r === 5 || r === 6 || r === 7 ||
              r === 9 || r === 10 || r === 11 || r === 12 || r === 13 || r === 15) {
            insns.push(rec); pc = nextPc; continue;
          }
          break;
        } else if (op0 === 5 && (t & 3) === 0) { // CALL0
          rec.kind = 'call0';
          rec.target = (((pc & ~3) + (sext(raw >>> 6, 18) << 2) + 4) >>> 0);
          insns.push(rec); term = rec; break;
        } else if (op0 === 6) {
          const n = t & 3, m = t >>> 2;
          if (n === 0) {
            rec.kind = 'j';
            rec.target = (pc + 4 + sext(raw >>> 6, 18)) >>> 0;
            insns.push(rec); term = rec; break;
          } else if (n === 1 || n === 2 || (n === 3 && m >= 2)) {
            rec.kind = 'cond';
            rec.target = (pc + 4 + sext(raw >>> (n === 1 ? 12 : 16), n === 1 ? 12 : 8)) >>> 0;
            insns.push(rec); term = rec; break;
          }
          break;
        } else if (op0 === 7) {
          if (r === 0 || r === 1 || r === 2 || r === 3 || r === 4 || r === 5 || r === 6 || r === 7 ||
              r === 8 || r === 9 || r === 10 || r === 11 || r === 12 || r === 13 || r === 14 || r === 15) {
            rec.kind = 'cond';
            rec.target = (pc + 4 + sext(raw >>> 16, 8)) >>> 0;
            insns.push(rec); term = rec; break;
          }
          break;
        } else {
          break;
        }
      }
      return { pc: startPc >>> 0, endPc: pc, insns, term };
    }

    _insnWritesA0(rec) {
      const { op0, t, s, r, op1, op2, isNarrow } = rec;
      if (isNarrow) {
        if (op0 === 8) return t === 0;
        if (op0 === 10 || op0 === 11) return r === 0;
        if (op0 === 12) return s === 0;
        if (op0 === 13 && r === 0) return t === 0;
        return false;
      }
      if (op0 === 0) {
        if (op1 === 0) {
          if (op2 === 1 || op2 === 2 || op2 === 3 || op2 === 6 || (op2 >= 8 && op2 <= 15)) return r === 0;
          return false;
        }
        if (op1 === 1 || op1 === 2 || op1 === 3 || op1 === 4 || op1 === 5) return r === 0;
        return false;
      }
      if (op0 === 1) return t === 0;
      if (op0 === 2) return (r === 0 || r === 1 || r === 2 || r === 9 || r === 10 || r === 11 || r === 12 || r === 13) && t === 0;
      return false;
    }

    _scanLeafCallee(targetPc, u8, u32, isFlashStart, maxBlocks = 8, maxInsns = 64) {
      targetPc >>>= 0;
      const targetFlash = (targetPc >= FLASHMAP_BASE && targetPc < FLASHMAP_BASE + FLASHMAP_SIZE);
      if (targetFlash !== isFlashStart) return null;
      const winLo = (targetPc >= 64) ? (targetPc - 64) >>> 0 : 0;
      const winHi = (targetPc + 256) >>> 0;
      const leafBlocks = [];
      const seen = new Set([targetPc]);
      const q = [targetPc];
      let totalInsns = 0, hasRet = false;

      while (q.length > 0) {
        if (leafBlocks.length >= maxBlocks) return null;
        const bpc = q.shift();
        const blk = this._scanBlockInsns(bpc, u8, u32, 32);
        if (blk.insns.length === 0 || !blk.term) return null;
        totalInsns += blk.insns.length;
        if (totalInsns > maxInsns) return null;
        const bodyLen = blk.insns.length - 1;
        for (let i = 0; i < bodyLen; i++) {
          if (this._insnWritesA0(blk.insns[i])) return null;
        }
        const kind = blk.term.kind;
        if (kind === 'call0' || kind === 'callx0' || kind === 'jx') return null;
        if (kind === 'ret') {
          hasRet = true;
        } else if (kind === 'j') {
          const tgt = blk.term.target >>> 0;
          if (tgt < winLo || tgt >= winHi) return null;
          if (!seen.has(tgt)) { seen.add(tgt); q.push(tgt); }
        } else if (kind === 'cond') {
          const t1 = blk.term.target >>> 0, t2 = blk.term.nextPc >>> 0;
          if (t1 < winLo || t1 >= winHi || t2 < winLo || t2 >= winHi) return null;
          if (!seen.has(t1)) { seen.add(t1); q.push(t1); }
          if (!seen.has(t2)) { seen.add(t2); q.push(t2); }
        }
        blk.isLeaf = true;
        leafBlocks.push(blk);
      }
      return hasRet ? leafBlocks : null;
    }

    compileSuperblock(startPc) {
      const t0 = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      const u32 = this._u32();
      const u8 = this._u8();
      const base = this.infoPtr >>> 2;
      const flashPtr = u32[base + WJIT_FLASH_PTR];
      const flashSize = u32[base + WJIT_FLASH_SIZE];
      const mapOff = u32[base + WJIT_FLASH_MAP_OFF];
      const flashHostBase = (flashPtr && mapOff < flashSize) ? ((flashPtr + mapOff) >>> 0) : 0;
      const flashAvail = (flashPtr && mapOff < flashSize) ? Math.min(FLASHMAP_SIZE, flashSize - mapOff) : 0;

      startPc >>>= 0;
      const isFlashStart = (startPc >= FLASHMAP_BASE && startPc < FLASHMAP_BASE + FLASHMAP_SIZE);
      const winLo = (startPc >= 128) ? (startPc - 128) >>> 0 : 0;
      const winHi = (startPc + 512) >>> 0;
      const MAX_BLOCKS = 48;

      // Discover reachable CFG blocks within [winLo, winHi], inlining small leaf CALL0 callees
      const blocks = [];
      const pcToIdx = new Map();
      const inlinedLeaves = new Set(); // leaf entry PCs already spliced into blocks[]
      const queue = [startPc];
      pcToIdx.set(startPc, 0);

      const tryAdd = (addr) => {
        addr >>>= 0;
        if (pcToIdx.has(addr) || blocks.length + queue.length >= MAX_BLOCKS) return;
        if (addr < winLo || addr >= winHi) return;
        const addrFlash = (addr >= FLASHMAP_BASE && addr < FLASHMAP_BASE + FLASHMAP_SIZE);
        if (addrFlash !== isFlashStart) return;
        pcToIdx.set(addr, -1); // reserved
        queue.push(addr);
      };

      while (queue.length > 0 && blocks.length < MAX_BLOCKS) {
        const bpc = queue.shift();
        if (pcToIdx.get(bpc) >= 0 && blocks[pcToIdx.get(bpc)]) continue;
        const blk = this._scanBlockInsns(bpc, u8, u32, 32);
        if (blk.insns.length === 0) {
          if (blocks.length === 0) return null; // entry PC unsupported
          pcToIdx.delete(bpc);
          continue;
        }
        const myIdx = blocks.length;
        pcToIdx.set(bpc, myIdx);
        blocks.push(blk);

        if (blk.term) {
          if (blk.term.kind === 'j') {
            tryAdd(blk.term.target);
          } else if (blk.term.kind === 'cond') {
            tryAdd(blk.term.target);
            tryAdd(blk.term.nextPc);
          } else if (blk.term.kind === 'call0') {
            const tgt = blk.term.target >>> 0;
            if (inlinedLeaves.has(tgt)) {
              blk.term.inlinedLeaf = true;
              tryAdd(blk.term.nextPc);
            } else if (!pcToIdx.has(tgt) && blocks.length + queue.length + 2 <= MAX_BLOCKS) {
              const leaf = this._scanLeafCallee(tgt, u8, u32, isFlashStart, Math.min(8, MAX_BLOCKS - blocks.length - queue.length), 64);
              if (leaf && leaf.every(lb => !pcToIdx.has(lb.pc))) {
                for (const lb of leaf) {
                  pcToIdx.set(lb.pc, blocks.length);
                  blocks.push(lb);
                }
                inlinedLeaves.add(tgt);
                blk.term.inlinedLeaf = true;
                tryAdd(blk.term.nextPc);
              }
            }
          }
        }
      }

      if (blocks.length === 0) return null;

      // Collect which Xtensa registers a0..a15 are read/written across the superblock
      // so we can cache them in WASM locals (native CPU registers) for the whole loop!
      let regReadMask = 0, regWriteMask = 0;
      const rd = (i) => { regReadMask |= (1 << (i & 15)); };
      const wr = (i) => { regWriteMask |= (1 << (i & 15)); };
      for (const blk of blocks) {
        const bodyLen = blk.term ? (blk.insns.length - 1) : blk.insns.length;
        for (let i = 0; i < bodyLen; i++) {
          const rec = blk.insns[i];
          const { op0, t, s, r, op1, op2, isNarrow } = rec;
          if (isNarrow) {
            if (op0 === 8) { rd(s); wr(t); }
            else if (op0 === 9) { rd(s); rd(t); }
            else if (op0 === 10) { rd(s); rd(t); wr(r); }
            else if (op0 === 11) { rd(s); wr(r); }
            else if (op0 === 12) { wr(s); }
            else if (op0 === 13 && r === 0 && t !== s) { rd(s); wr(t); }
          } else if (op0 === 0) {
            if (op1 === 0) {
              if (op2 === 1 || op2 === 2 || op2 === 3 || (op2 >= 8 && op2 <= 15)) { rd(s); rd(t); wr(r); }
              else if (op2 === 4 && r <= 3) { rd(s); }
              else if (op2 === 6 && (s === 0 || s === 1)) { rd(t); wr(r); }
            } else if (op1 === 1) {
              if (op2 === 0 || op2 === 1 || op2 === 10) { rd(s); wr(r); }
              else if (op2 === 2 || op2 === 3 || op2 === 4 || op2 === 9 || op2 === 11) { rd(t); wr(r); }
              else if (op2 === 12 || op2 === 13) { rd(s); rd(t); wr(r); }
            } else if (op1 === 2 && op2 === 8) { rd(s); rd(t); wr(r); }
            else if (op1 === 3 && op2 === 2) { rd(s); wr(r); }
            else if (op1 === 3 && op2 === 2) {
              const sh = 24 - t;
              storeRegStart(r); loadReg(s); if (sh > 0) w.i32Const(sh).b(OP.I32_SHL).i32Const(sh).b(OP.I32_SHR_S); storeRegEnd(r);
            } else if (op1 === 3 && op2 >= 8 && op2 <= 11) { rd(s); rd(t); rd(r); wr(r); }
            else if (op1 === 4 || op1 === 5) { rd(t); wr(r); }
          } else if (op0 === 1) {
            wr(t);
          } else if (op0 === 2) {
            if (r === 0 || r === 1 || r === 2 || r === 9 || r === 11) { rd(s); wr(t); }
            else if (r === 4 || r === 5 || r === 6 || r === 15) { rd(s); rd(t); }
            else if (r === 10) { wr(t); }
            else if (r === 12 || r === 13) { rd(s); wr(t); }
          }
        }
        const term = blk.term;
        if (term) {
          if (term.kind === 'cond') {
            rd(term.s);
            if (!term.isNarrow && term.op0 === 7 && (term.r <= 5 || (term.r >= 8 && term.r <= 13))) rd(term.t);
          } else if (term.kind === 'call0') {
            wr(0);
          } else if (term.kind === 'callx0') {
            rd(term.s); wr(0);
          } else if (term.kind === 'ret') {
            rd(0);
          } else if (term.kind === 'jx') {
            rd(term.s);
          }
        }
      }
      const regUsedMask = regReadMask | regWriteMask;

      // Params: 0=regsPtr, 1=pcPtr, 2=sarPtr, 3=dramPtr, 4=budget
      // Locals: 5=addr, 6=val, 7=tmp, 8=totalRan, 9=curBlk, 10=nextPc, 11=retBlk, 12..=cached a[r]
      const L_REGS = 0, L_PC = 1, L_SAR = 2, L_DRAM = 3, L_BUDGET = 4;
      const L_ADDR = 5, L_VAL = 6, L_TMP = 7, L_RAN = 8, L_BLK = 9, L_NEXT_PC = 10, L_RET_BLK = 11;
      const hasInlinedLeaves = inlinedLeaves.size > 0;
      const regLocal = new Int32Array(16).fill(-1);
      let nextLocal = hasInlinedLeaves ? 12 : 11;
      for (let i = 0; i < 16; i++) {
        if (regUsedMask & (1 << i)) regLocal[i] = nextLocal++;
      }

      const w = new WasmBuilder();
      w.nLocals = nextLocal - 5;

      // Prologue: load all used guest registers into WASM locals once
      if (hasInlinedLeaves) w.i32Const(-1).localSet(L_RET_BLK);
      for (let i = 0; i < 16; i++) {
        if (regLocal[i] >= 0) {
          w.localGet(L_REGS).load32(2, i * 4).localSet(regLocal[i]);
        }
      }

      const loadReg = (idx) => w.localGet(regLocal[idx & 15]);
      const storeRegStart = () => w;
      const storeRegEnd = (idx) => w.localSet(regLocal[idx & 15]);

      let curExitDepth = 0;
      const emitSideExit = (nextPc, addCount, extraDepth) => {
        w.i32Const(nextPc | 0).localSet(L_NEXT_PC);
        if (addCount) w.localGet(L_RAN).i32Const(addCount).b(OP.I32_ADD).localSet(L_RAN);
        w.br(curExitDepth + extraDepth);
      };

      // Emit inline DRAM-or-FlashMap read address check into L_ADDR (host byte ptr).
      // Side-exits cleanly to shared epilogue if MMIO/IRAM/unaligned.
      const emitLoadAddr = (pc, insnIdx, baseReg, immOff, alignMask, width) => {
        loadReg(baseReg);
        if (immOff !== 0) w.i32Const(immOff).b(OP.I32_ADD);
        w.localTee(L_VAL);
        w.i32Const(DRAM_BASE | 0).b(OP.I32_SUB).localTee(L_TMP);
        w.i32Const((DRAM_SIZE - (width - 1)) | 0).b(OP.I32_LT_U);
        if (alignMask !== 0) {
          w.localGet(L_TMP).i32Const(alignMask).b(OP.I32_AND).b(OP.I32_EQZ).b(OP.I32_AND);
        }
        w.b(OP.IF, 0x40);
          w.localGet(L_DRAM).localGet(L_TMP).b(OP.I32_ADD).localSet(L_ADDR);
        w.b(OP.ELSE);
          if (flashHostBase && flashAvail >= width) {
            w.localGet(L_VAL).i32Const(FLASHMAP_BASE | 0).b(OP.I32_SUB).localTee(L_TMP);
            w.i32Const((flashAvail - (width - 1)) | 0).b(OP.I32_LT_U);
            if (alignMask !== 0) {
              w.localGet(L_TMP).i32Const(alignMask).b(OP.I32_AND).b(OP.I32_EQZ).b(OP.I32_AND);
            }
            w.b(OP.IF, 0x40);
              w.i32Const(flashHostBase | 0).localGet(L_TMP).b(OP.I32_ADD).localSet(L_ADDR);
            w.b(OP.ELSE);
              emitSideExit(pc, insnIdx, 2);
            w.b(OP.END);
          } else {
            emitSideExit(pc, insnIdx, 1);
          }
        w.b(OP.END);
      };

      // Emit inline DRAM-only store check into L_ADDR (host byte ptr).
      const emitStoreAddr = (pc, insnIdx, baseReg, immOff, alignMask, width) => {
        loadReg(baseReg);
        if (immOff !== 0) w.i32Const(immOff).b(OP.I32_ADD);
        w.i32Const(DRAM_BASE | 0).b(OP.I32_SUB).localTee(L_TMP);
        w.i32Const((DRAM_SIZE - (width - 1)) | 0).b(OP.I32_GE_U);
        if (alignMask !== 0) {
          w.localGet(L_TMP).i32Const(alignMask).b(OP.I32_AND).b(OP.I32_OR);
        }
        w.b(OP.IF, 0x40);
          emitSideExit(pc, insnIdx, 1);
        w.b(OP.END);
        w.localGet(L_DRAM).localGet(L_TMP).b(OP.I32_ADD).localSet(L_ADDR);
      };

      const emitCond = (rec) => {
        const { op0, s, t, r, isNarrow } = rec;
        if (isNarrow) {
          loadReg(s);
          if ((t & 4) === 0) w.b(OP.I32_EQZ);
          else { w.i32Const(0).b(OP.I32_NE); }
          return;
        }
        if (op0 === 6) {
          const n = t & 3, m = t >>> 2;
          if (n === 1) {
            loadReg(s);
            if (m === 0) w.b(OP.I32_EQZ);
            else if (m === 1) w.i32Const(0).b(OP.I32_NE);
            else if (m === 2) w.i32Const(0).b(OP.I32_LT_S);
            else w.i32Const(0).b(OP.I32_GE_S);
          } else if (n === 2) {
            loadReg(s).i32Const(B4CONST[r]);
            w.b(m === 0 ? OP.I32_EQ : m === 1 ? OP.I32_NE : m === 2 ? OP.I32_LT_S : OP.I32_GE_S);
          } else {
            loadReg(s).i32Const(B4CONSTU[r] | 0);
            w.b(m === 2 ? OP.I32_LT_U : OP.I32_GE_U);
          }
          return;
        }
        // op0 === 7
        if (r === 0 || r === 8) {
          loadReg(s); loadReg(t); w.b(OP.I32_AND);
          if (r === 0) w.b(OP.I32_EQZ); else w.i32Const(0).b(OP.I32_NE);
        } else if (r === 4 || r === 12) {
          loadReg(s).i32Const(-1).b(OP.I32_XOR); loadReg(t); w.b(OP.I32_AND);
          if (r === 4) w.b(OP.I32_EQZ); else w.i32Const(0).b(OP.I32_NE);
        } else if (r === 5 || r === 13) {
          loadReg(s).i32Const(1); loadReg(t).i32Const(31).b(OP.I32_AND).b(OP.I32_SHL).b(OP.I32_AND);
          if (r === 5) w.b(OP.I32_EQZ); else w.i32Const(0).b(OP.I32_NE);
        } else if (r === 6 || r === 7 || r === 14 || r === 15) {
          const bit = ((r & 1) << 4) | t;
          loadReg(s).i32Const((1 << bit) | 0).b(OP.I32_AND);
          if (r < 14) w.b(OP.I32_EQZ); else w.i32Const(0).b(OP.I32_NE);
        } else {
          const cmp = r === 1 ? OP.I32_EQ : r === 2 ? OP.I32_LT_S : r === 3 ? OP.I32_LT_U
                    : r === 9 ? OP.I32_NE : r === 10 ? OP.I32_GE_S : OP.I32_GE_U;
          loadReg(s); loadReg(t); w.b(cmp);
        }
      };

      const N = blocks.length;
      // Outer exit block $exit wrapping loop $L (shared epilogue after $exit!)
      w.b(OP.BLOCK, 0x40);
      w.b(OP.LOOP, 0x40);
      for (let i = 0; i < N; i++) w.b(OP.BLOCK, 0x40);
      const targets = [];
      for (let i = 0; i < N; i++) targets.push(i);
      w.localGet(L_BLK).brTable(targets, 0);

      for (let k = 0; k < N; k++) {
        w.b(OP.END); // close block $b{k} -> body of block k begins
        const blk = blocks[k];
        const loopDepth = N - 1 - k; // depth from top of block k body to $L
        curExitDepth = loopDepth + 1; // depth from top of block k body to $exit

        // Emit all non-terminator instructions in block k
        const bodyLen = blk.term ? (blk.insns.length - 1) : blk.insns.length;
        for (let i = 0; i < bodyLen; i++) {
          const rec = blk.insns[i];
          const { pc, raw, op0, t, s, r, op1, op2, isNarrow } = rec;
          if (isNarrow) {
            if (op0 === 8) { emitLoadAddr(pc, i, s, r << 2, 3, 4); storeRegStart(t).localGet(L_ADDR).load32(2, 0); storeRegEnd(t); }
            else if (op0 === 9) { emitStoreAddr(pc, i, s, r << 2, 3, 4); w.localGet(L_ADDR); loadReg(t).store32(2, 0); }
            else if (op0 === 10) { storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_ADD); storeRegEnd(r); }
            else if (op0 === 11) { storeRegStart(r); loadReg(s).i32Const(t ? t : -1).b(OP.I32_ADD); storeRegEnd(r); }
            else if (op0 === 12) { let imm = ((t & 7) << 4) | r; if ((imm & 0x60) === 0x60) imm -= 128; storeRegStart(s).i32Const(imm); storeRegEnd(s); }
            else if (op0 === 13 && r === 0 && t !== s) { storeRegStart(t); loadReg(s); storeRegEnd(t); }
            continue;
          }
          if (op0 === 0) {
            if (op1 === 0) {
              if (op2 === 1) { storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_AND); storeRegEnd(r); }
              else if (op2 === 2) { storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_OR); storeRegEnd(r); }
              else if (op2 === 3) { storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_XOR); storeRegEnd(r); }
              else if (op2 === 4 && r === 0) { w.localGet(L_SAR); loadReg(s).i32Const(31).b(OP.I32_AND).store32(2, 0); }
              else if (op2 === 4 && r === 1) { w.localGet(L_SAR).i32Const(32); loadReg(s).i32Const(31).b(OP.I32_AND).b(OP.I32_SUB).store32(2, 0); }
              else if (op2 === 4 && r === 2) { w.localGet(L_SAR); loadReg(s).i32Const(3).b(OP.I32_AND).i32Const(3).b(OP.I32_SHL).store32(2, 0); }
              else if (op2 === 4 && r === 3) { w.localGet(L_SAR).i32Const(32); loadReg(s).i32Const(3).b(OP.I32_AND).i32Const(3).b(OP.I32_SHL).b(OP.I32_SUB).store32(2, 0); }
              else if (op2 === 4 && r === 4) { w.localGet(L_SAR).i32Const(s | ((t & 1) << 4)).store32(2, 0); }
              else if (op2 === 6 && s === 0) { storeRegStart(r).i32Const(0); loadReg(t); w.b(OP.I32_SUB); storeRegEnd(r); }
              else if (op2 === 6 && s === 1) {
                loadReg(t).localTee(L_VAL); w.i32Const(0).localGet(L_VAL).b(OP.I32_SUB);
                w.localGet(L_VAL).i32Const(0).b(OP.I32_GE_S).b(OP.I32_SELECT).localSet(L_TMP);
                storeRegStart(r).localGet(L_TMP); storeRegEnd(r);
              } else if (op2 >= 8 && op2 <= 15) {
                const sh = (op2 - 8) & 3;
                storeRegStart(r); loadReg(s); if (sh) w.i32Const(sh).b(OP.I32_SHL);
                loadReg(t); w.b(op2 >= 12 ? OP.I32_SUB : OP.I32_ADD); storeRegEnd(r);
              }
            } else if (op1 === 1) {
              if (op2 === 0 || op2 === 1) { const sa = 32 - (((op2 & 1) << 4) | t); storeRegStart(r); loadReg(s).i32Const(sa & 31).b(OP.I32_SHL); storeRegEnd(r); }
              else if (op2 === 2 || op2 === 3) { const sa = ((op2 & 1) << 4) | s; storeRegStart(r); loadReg(t).i32Const(sa & 31).b(OP.I32_SHR_S); storeRegEnd(r); }
              else if (op2 === 4) { storeRegStart(r); loadReg(t).i32Const(s & 15).b(OP.I32_SHR_U); storeRegEnd(r); }
              else if (op2 === 9) {
                w.localGet(L_SAR).load32(2, 0).localTee(L_TMP).i32Const(32).b(OP.I32_GE_U).b(OP.IF, 0x40);
                storeRegStart(r).i32Const(0); storeRegEnd(r);
                w.b(OP.ELSE); storeRegStart(r); loadReg(t).localGet(L_TMP).b(OP.I32_SHR_U); storeRegEnd(r); w.b(OP.END);
              } else if (op2 === 10) {
                w.localGet(L_SAR).load32(2, 0).localTee(L_TMP).i32Const(32).b(OP.I32_GE_U).b(OP.IF, 0x40);
                storeRegStart(r).i32Const(0); storeRegEnd(r);
                w.b(OP.ELSE); storeRegStart(r); loadReg(s).i32Const(32).localGet(L_TMP).b(OP.I32_SUB).b(OP.I32_SHL); storeRegEnd(r); w.b(OP.END);
              } else if (op2 === 11) {
                w.localGet(L_SAR).load32(2, 0).localTee(L_TMP).i32Const(31).localGet(L_TMP).i32Const(31).b(OP.I32_GT_U).b(OP.I32_SELECT).localSet(L_TMP);
                storeRegStart(r); loadReg(t).localGet(L_TMP).b(OP.I32_SHR_S); storeRegEnd(r);
              } else if (op2 === 12) {
                storeRegStart(r); loadReg(s).i32Const(0xFFFF).b(OP.I32_AND); loadReg(t).i32Const(0xFFFF).b(OP.I32_AND); w.b(OP.I32_MUL); storeRegEnd(r);
              } else if (op2 === 13) {
                storeRegStart(r); loadReg(s).i32Const(16).b(OP.I32_SHL).i32Const(16).b(OP.I32_SHR_S); loadReg(t).i32Const(16).b(OP.I32_SHL).i32Const(16).b(OP.I32_SHR_S); w.b(OP.I32_MUL); storeRegEnd(r);
              }
            } else if (op1 === 2 && op2 === 8) { storeRegStart(r); loadReg(s); loadReg(t); w.b(OP.I32_MUL); storeRegEnd(r); }
            else if (op1 === 3 && op2 === 2) {
              const sh = 24 - t;
              storeRegStart(r); loadReg(s); if (sh > 0) w.i32Const(sh).b(OP.I32_SHL).i32Const(sh).b(OP.I32_SHR_S); storeRegEnd(r);
            } else if (op1 === 3 && op2 >= 8 && op2 <= 11) {
              storeRegStart(r); loadReg(s); loadReg(r); loadReg(t);
              if (op2 === 8) w.b(OP.I32_EQZ); else if (op2 === 10) w.i32Const(0).b(OP.I32_LT_S); else if (op2 === 11) w.i32Const(0).b(OP.I32_GE_S);
              w.b(OP.I32_SELECT); storeRegEnd(r);
            } else if (op1 === 4 || op1 === 5) {
              const sh = ((op1 & 1) << 4) | s, mask = ((1 << (op2 + 1)) - 1) >>> 0;
              storeRegStart(r); loadReg(t); if (sh) w.i32Const(sh).b(OP.I32_SHR_U); w.i32Const(mask | 0).b(OP.I32_AND); storeRegEnd(r);
            }
          } else if (op0 === 1) {
            storeRegStart(t).i32Const(rec.litVal); storeRegEnd(t);
          } else if (op0 === 2) {
            const imm8 = (raw >>> 16) & 0xFF;
            if (r === 0) { emitLoadAddr(pc, i, s, imm8, 0, 1); storeRegStart(t).localGet(L_ADDR).load8u(0, 0); storeRegEnd(t); }
            else if (r === 1) { emitLoadAddr(pc, i, s, imm8 << 1, 1, 2); storeRegStart(t).localGet(L_ADDR).load16u(1, 0); storeRegEnd(t); }
            else if (r === 2 || r === 11) { emitLoadAddr(pc, i, s, imm8 << 2, 3, 4); storeRegStart(t).localGet(L_ADDR).load32(2, 0); storeRegEnd(t); }
            else if (r === 4) { emitStoreAddr(pc, i, s, imm8, 0, 1); w.localGet(L_ADDR); loadReg(t).store8(0, 0); }
            else if (r === 5) { emitStoreAddr(pc, i, s, imm8 << 1, 1, 2); w.localGet(L_ADDR); loadReg(t).store16(1, 0); }
            else if (r === 6 || r === 15) { emitStoreAddr(pc, i, s, imm8 << 2, 3, 4); w.localGet(L_ADDR); loadReg(t).store32(2, 0); }
            else if (r === 9) { emitLoadAddr(pc, i, s, imm8 << 1, 1, 2); storeRegStart(t).localGet(L_ADDR).load16s(1, 0); storeRegEnd(t); }
            else if (r === 10) { storeRegStart(t).i32Const(sext((s << 8) | imm8, 12)); storeRegEnd(t); }
            else if (r === 12) { storeRegStart(t); loadReg(s).i32Const(sext(imm8, 8)).b(OP.I32_ADD); storeRegEnd(t); }
            else if (r === 13) { storeRegStart(t); loadReg(s).i32Const(sext(imm8, 8) << 8).b(OP.I32_ADD); storeRegEnd(t); }
          }
        }

        // Advance totalRan by blk.insns.length
        w.localGet(L_RAN).i32Const(blk.insns.length).b(OP.I32_ADD).localSet(L_RAN);

        // Emit jump/branch/return at end of block k
        const emitDispatchTo = (targetPc, extraIfDepth) => {
          const tIdx = pcToIdx.has(targetPc) ? pcToIdx.get(targetPc) : -1;
          if (tIdx >= 0) {
            // Stay inside superblock loop while L_RAN < L_BUDGET!
            w.localGet(L_RAN).localGet(L_BUDGET).b(OP.I32_LT_S).b(OP.IF, 0x40);
              w.i32Const(tIdx).localSet(L_BLK).br(loopDepth + extraIfDepth + 1);
            w.b(OP.END);
          }
          w.i32Const(targetPc | 0).localSet(L_NEXT_PC).br(curExitDepth + extraIfDepth);
        };

        const term = blk.term;
        if (!term) {
          emitDispatchTo(blk.endPc, 0);
        } else if (term.kind === 'j') {
          emitDispatchTo(term.target, 0);
        } else if (term.kind === 'cond') {
          emitCond(term);
          w.b(OP.IF, 0x40);
            emitDispatchTo(term.target, 1);
          w.b(OP.ELSE);
            emitDispatchTo(term.nextPc, 1);
          w.b(OP.END);
        } else if (term.kind === 'call0') {
          storeRegStart(0).i32Const(term.nextPc | 0); storeRegEnd(0);
          if (hasInlinedLeaves && term.inlinedLeaf && pcToIdx.has(term.target)) {
            const retIdx = pcToIdx.has(term.nextPc) ? pcToIdx.get(term.nextPc) : -1;
            w.i32Const(retIdx).localSet(L_RET_BLK);
          }
          emitDispatchTo(term.target, 0);
        } else if (term.kind === 'callx0') {
          loadReg(term.s).localSet(L_NEXT_PC);
          storeRegStart(0).i32Const(term.nextPc | 0); storeRegEnd(0);
          w.br(curExitDepth);
        } else if (term.kind === 'ret') {
          if (hasInlinedLeaves && blk.isLeaf) {
            // Fast in-WASM return to caller block inside the same superblock!
            w.localGet(L_RET_BLK).i32Const(0).b(OP.I32_GE_S)
             .localGet(L_RAN).localGet(L_BUDGET).b(OP.I32_LT_S).b(OP.I32_AND).b(OP.IF, 0x40);
              w.localGet(L_RET_BLK).localSet(L_BLK);
              w.i32Const(-1).localSet(L_RET_BLK);
              w.br(loopDepth + 1);
            w.b(OP.END);
          }
          loadReg(0).localSet(L_NEXT_PC);
          w.br(curExitDepth);
        } else if (term.kind === 'jx') {
          loadReg(term.s).localSet(L_NEXT_PC);
          w.br(curExitDepth);
        }
      }

      w.b(OP.END); // end $L
      w.b(OP.END); // end $exit -> shared epilogue (emitted once!)
      for (let i = 0; i < 16; i++) {
        if (regWriteMask & (1 << i)) {
          w.localGet(L_REGS).localGet(regLocal[i]).store32(2, i * 4);
        }
      }
      w.localGet(L_PC).localGet(L_NEXT_PC).store32(2, 0);
      w.localGet(L_RAN);

      const minPages = Math.max(1, Math.ceil(this.memory.buffer.byteLength / 65536));
      const wasmBytes = w.build(minPages, 5);
      const mod = new WebAssembly.Module(wasmBytes);
      const inst = new WebAssembly.Instance(mod, { e: { m: this.memory } });

      const t1 = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      this.stats.blocksCompiled++;
      this.stats.compileMs += (t1 - t0);
      return { fn: inst.exports.run, blocks: N, byteSize: wasmBytes.length };
    }

    _installInTable(pc, fn) {
      const u32 = this._u32();
      const base = this.infoPtr >>> 2;
      const tagPtr = u32[base + WJIT_TAG_PTR];
      const fnPtr  = u32[base + WJIT_FN_PTR];
      const mask   = u32[base + WJIT_CACHE_MASK];
      if (!tagPtr || !fnPtr || !mask) return 0;
      const idx = (pc >>> 1) & mask;
      if (!fn) {
        // Mark blacklisted in C dispatch table so C never crosses to JS for this PC again!
        u32[(tagPtr >>> 2) + idx] = pc >>> 0;
        u32[(fnPtr  >>> 2) + idx] = 0;
        return 0;
      }
      if (!this.table) return 0;
      let slot = this.tableSlots.get(pc);
      if (slot == null) {
        try {
          slot = this.table.grow(1);
          this.table.set(slot, fn);
          this.tableSlots.set(pc, slot);
        } catch (_) {
          return 0;
        }
      } else {
        this.table.set(slot, fn);
      }
      u32[(tagPtr >>> 2) + idx] = pc >>> 0;
      u32[(fnPtr  >>> 2) + idx] = slot >>> 0;
      return slot;
    }

    // Main hot-path entry called from C (wasm_jit_try_exec).
    // Chains consecutive compiled blocks up to `budget` before returning to C.
    // Returns total instructions executed (>0), or 0 to fall back to C interpreter.
    exec(pc, budget) {
      if (!this.enabled || budget < 2) return 0;
      pc >>>= 0;

      const u32 = this._u32();
      const base = this.infoPtr >>> 2;

      if (this.mode === 3) {
        // Mode 3: Called ONLY on C-side direct-mapped table miss!
        // Compile a multi-block/loop superblock, install in WebAssembly.Table, and run once.
        if (this.blacklist.has(pc)) {
          this._installInTable(pc, null);
          return 0;
        }
        const hits = (this.hotCounts.get(pc) || 0) + 1;
        if (hits < this.opts.hotThreshold) {
          this.hotCounts.set(pc, hits);
          return 0;
        }
        this.hotCounts.delete(pc);
        let sb = null;
        try { sb = this.compileSuperblock(pc); } catch (_) { sb = null; }
        if (!sb) {
          this.blacklist.add(pc);
          this._installInTable(pc, null);
          return 0;
        }
        this._installInTable(pc, sb.fn);
        const ran = sb.fn(
          u32[base + WJIT_REGS_PTR],
          u32[base + WJIT_PC_PTR],
          u32[base + WJIT_SAR_PTR],
          u32[base + WJIT_DRAM_PTR],
          budget | 0
        ) | 0;
        if (ran > 0) {
          this.stats.blocksExecuted++;
          this.stats.insnsExecuted += ran;
        }
        return ran;
      }
      const fastFlash = (this.mode === 2);
      const flashMapOff = u32[base + WJIT_FLASH_MAP_OFF];
      if (flashMapOff !== this.lastFlashMapOff) {
        this.lastFlashMapOff = flashMapOff;
        this.flashBlocks.clear();
        this._lastPc = -1;
        this._lastBlk = null;
      }
      const epoch = u32[base + WJIT_EPOCH];
      if (epoch !== this.lastEpoch) {
        this.lastEpoch = epoch;
        // In Fast-Flash mode (immutable ROM guarantee), keep compiled FlashMap blocks across IRAM epochs!
        this.flush(fastFlash);
      }

      const icacheOn = !fastFlash && (u32[base + WJIT_ICACHE_MODEL] !== 0);
      const regsPtr = u32[base + WJIT_REGS_PTR];
      const pcPtr   = u32[base + WJIT_PC_PTR];
      const sarPtr  = u32[base + WJIT_SAR_PTR];
      const dramPtr = u32[base + WJIT_DRAM_PTR];
      const pcWord  = pcPtr >>> 2;

      let totalRan = 0;
      let rem = budget | 0;

      while (rem >= 2) {
        let isFlash = false;
        if (pc >= FLASHMAP_BASE && pc < FLASHMAP_BASE + FLASHMAP_SIZE) {
          if (icacheOn) break;
          isFlash = true;
        } else if (!(pc >= IRAM_BASE && pc < IRAM_BASE + IRAM_SIZE)) {
          break;
        }

        const cache = isFlash ? this.flashBlocks : this.blocks;
        let blk = (pc === this._lastPc) ? this._lastBlk : cache.get(pc);
        if (!blk) {
          if (this.blacklist.has(pc)) break;
          const hits = (this.hotCounts.get(pc) || 0) + 1;
          if (hits < this.opts.hotThreshold) {
            this.hotCounts.set(pc, hits);
            break;
          }
          this.hotCounts.delete(pc);
          if (cache.size >= this.opts.maxCachedBlocks) {
            cache.clear();
            this._lastPc = -1;
            this._lastBlk = null;
            this.stats.invalidations++;
          }
          try {
            blk = this.compileBlock(pc);
          } catch (_) {
            blk = null;
          }
          if (!blk) {
            this.blacklist.add(pc);
            break;
          }
          cache.set(pc, blk);
        }
        this._lastPc = pc;
        this._lastBlk = blk;

        // Don't overshoot the timer/event budget
        if (blk.maxInsns > rem) break;

        const ran = blk.fn(regsPtr, pcPtr, sarPtr, dramPtr) | 0;
        if (ran <= 0) break;

        totalRan += ran;
        rem -= ran;
        this.stats.blocksExecuted++;
        this.stats.insnsExecuted += ran;
        if (ran < blk.maxInsns) {
          // Side-exit (e.g. MMIO load/store): return to C so interpreter handles it
          this.stats.sideExits++;
          break;
        }
        pc = u32[pcWord] >>> 0;
      }

      return totalRan;
    }
  }

  if (typeof module !== 'undefined' && module.exports) {
    module.exports = { XtensaWasmJit, WasmBuilder };
  }
  if (root) {
    root.XtensaWasmJit = XtensaWasmJit;
    root.WasmBuilder = WasmBuilder;
  }
})(typeof self !== 'undefined' ? self : typeof globalThis !== 'undefined' ? globalThis : this);
