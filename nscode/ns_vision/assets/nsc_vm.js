// Compact browser ns_cpu v1 bytecode runner for WASM ns_vision.
// Supports core language ops, ns_rt_* helpers, os/view/gpu/ui (Canvas 2D) FFI.

const OP = {};
const OP_NAMES = [
  'NOP','MOV','ZERO','ADD','SUB','MUL','DIVS','DIVU','MODS','MODU','AND','OR','XOR','SHL','SHRS','SHRU',
  'NEG','NOT','ADDW','SUBW','MULW','SHLW','NEGW','ADDI',
  'FADD64','FSUB64','FMUL64','FDIV64','FADD32','FSUB32','FMUL32','FDIV32','FNEG64','FNEG32',
  'EQ','NE','LTS','LES','LTU','LEU','FEQ64','FNE64','FLT64','FLE64','FEQ32','FNE32','FLT32','FLE32',
  'JMP','BNZ','BEQ','BNE','BLTS','BLES','BLTU','BLEU','BFEQ64','BFNE64','BFLT64','BFLE64','BFEQ32','BFNE32','BFLT32','BFLE32',
  'SEXT8','ZEXT8','SEXT16','ZEXT16','SEXT32','ZEXT32','I2F64','I2F32','F64TOI','F32TOI','F32TO64','F64TO32',
  'LD8S','LD8U','LD16S','LD16U','LD32','LD32U','LD64','LDX64',
  'ST8','ST16','ST32','ST64','STCOPY',
  'AIDX8S','AIDX8U','AIDX16S','AIDX16U','AIDX32','AIDX32U','AIDX64','ASLOT',
  'AST8','AST16','AST32','AST64','ASTCOPY',
  'GGET','GSET','CALL','CALLI','RT','FFI','FNADDR','RET','ASSERT','TRAP','DEBUG',
];
for (let i = 0; i < OP_NAMES.length; i++) OP[OP_NAMES[i]] = i;

const td = new TextDecoder();
const te = new TextEncoder();
const fbuf = new ArrayBuffer(8);
const fdv = new DataView(fbuf);
const b64 = f => { fdv.setFloat64(0, f, true); return fdv.getBigUint64(0, true); };
const f64 = b => { fdv.setBigUint64(0, b, true); return fdv.getFloat64(0, true); };
const b32 = f => { fdv.setFloat32(0, f, true); return BigInt(fdv.getUint32(0, true)); };
const f32 = b => { fdv.setUint32(0, Number(b & 0xffffffffn), true); return fdv.getFloat32(0, true); };
const s64 = v => BigInt.asIntN(64, v);
const u64 = v => BigInt.asUintN(64, v);
const s32 = v => Number(BigInt.asIntN(32, v));
const u32 = v => Number(v & 0xffffffffn);
const ftoi = f => (!Number.isFinite(f) || f >= 9223372036854775808.0 || f < -9223372036854775808.0) ? 0x8000000000000000n : u64(BigInt(Math.trunc(f)));

const MAX_STEPS = 8_000_000;
const HEAP_MAX = 32 * 1024 * 1024;
const PERSIST_BASE = 64;
const SCRATCH_BASE = 4 * 1024 * 1024;
const MAP_STRKEY = 2;
const MAP_SLOT = 24;
const VIEW_SIZE = 200;

export function isNscBytes(input) {
  const b = input instanceof Uint8Array ? input : new Uint8Array(input || 0);
  return b.length >= 8 && b[0] === 0x4e && b[1] === 0x53 && b[2] === 0x43 && b[3] === 0x50 && b[4] === 0x55 && b[5] === 0;
}

function parseNsc(raw) {
  const bytes = raw instanceof Uint8Array ? raw : new Uint8Array(raw);
  if (!isNscBytes(bytes)) throw new Error('Not a valid ns_cpu (.nsc) image');
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let off = 6;
  const need = n => { if (off + n > bytes.length) throw new Error('Truncated .nsc image'); };
  const r8 = () => { need(1); return bytes[off++]; };
  const r16 = () => { need(2); const v = dv.getUint16(off, true); off += 2; return v; };
  const r32 = () => { need(4); const v = dv.getUint32(off, true); off += 4; return v; };
  const r64 = () => { need(8); const v = dv.getBigUint64(off, true); off += 8; return v; };

  if (r16() !== 1) throw new Error('Unsupported ns_cpu image version');

  const nstr = r32();
  const strings = new Array(nstr);
  for (let i = 0; i < nstr; i++) {
    const len = r32();
    need(len);
    strings[i] = td.decode(bytes.subarray(off, off + len));
    off += len;
  }

  const nglob = r32();
  const globals = new BigUint64Array(nglob + 1);
  off += nglob * 8; // skip global name/type indices

  const nrt = r32();
  const rtNames = new Array(nrt);
  for (let i = 0; i < nrt; i++) rtNames[i] = strings[r32()] || '';

  const nffi = r32();
  const ffi = new Array(nffi);
  for (let i = 0; i < nffi; i++) {
    const mod = strings[r32()] || '';
    const name = strings[r32()] || '';
    const ret = r8();
    const np = r8();
    const params = new Uint8Array(np);
    for (let j = 0; j < np; j++) params[j] = r8();
    ffi[i] = { mod, name, ret, params };
  }

  const ncache = r32();
  const nlocs = r32();
  const locs = new Uint32Array(nlocs * 2);
  for (let i = 0; i < nlocs * 2; i++) locs[i] = r32();

  const nfn = r32();
  const fns = new Array(nfn);
  for (let i = 0; i < nfn; i++) {
    const name = strings[r32()] || '';
    const nparams = r16();
    const nregs = r16();
    const nconst = r16();
    const ncode = r32();
    const constKinds = new Uint8Array(nconst);
    const constVals = new BigUint64Array(nconst);
    for (let k = 0; k < nconst; k++) {
      constKinds[k] = r8();
      constVals[k] = r64();
    }
    need(ncode * 2);
    const code = new Uint16Array(ncode);
    for (let k = 0; k < ncode; k++) code[k] = r16();
    fns[i] = { id: i, name, nparams, nregs, nconst, frame: nregs + nconst, constKinds, constVals, code, constsReady: false, consts: new BigUint64Array(nconst) };
  }
  const mainFn = r32();
  const initFn = r32();
  return { strings, globals, rtNames, ffi, ncache, locs, fns, mainFn, initFn };
}

function cssColor(rgba) {
  const v = Number(rgba) >>> 0;
  return `rgba(${v & 255},${(v >>> 8) & 255},${(v >>> 16) & 255},${(((v >>> 24) & 255) / 255).toFixed(3)})`;
}

function packHexColor(s) {
  if (!s || s[0] !== '#') return 0xff000000n;
  const r = parseInt(s.slice(1, 3), 16) || 0;
  const g = parseInt(s.slice(3, 5), 16) || 0;
  const b = parseInt(s.slice(5, 7), 16) || 0;
  const a = s.length >= 9 ? (parseInt(s.slice(7, 9), 16) & 255) : 255;
  return BigInt(((a << 24) | (b << 16) | (g << 8) | r) >>> 0);
}

export function createNscRunner(bytes, opts = {}) {
  const mod = parseNsc(bytes);
  const canvas = opts.canvas || null;
  const ctx = canvas ? canvas.getContext('2d') : null;
  let width = opts.width || canvas?.width || 800;
  let height = opts.height || canvas?.height || 520;
  let memBuf = new ArrayBuffer(8 * 1024 * 1024);
  let u8 = new Uint8Array(memBuf);
  let dv = new DataView(memBuf);
  let persistTop = PERSIST_BASE;
  let scratchTop = SCRATCH_BASE;
  let pinnedFloor = SCRATCH_BASE;
  let literals = new BigUint64Array(mod.strings.length);
  let regStack = new BigUint64Array(262144);
  let rtop = 0;
  let thunks = new Map(); // thunkAddr -> fnId
  let nextThunk = 0x70000000n;
  let cbTable = new Map(); // cbAddr -> { code, env }
  let nextCb = 0x71000000n;

  let consoleBuf = '';
  let state = 'idle';
  let title = opts.title || 'NS App';
  let exitStatus = 0;
  let error = '';
  let closeRequested = false;
  let viewPtr = 0;
  let hasFrameFn = false;
  let frameFnId = -1;
  let startSec = 0;
  let frameCount = 0;
  let pressedKeys = new Set();
  let keyQueue = [];
  let textBuf = '';
  let textEnabled = false;
  let ptrX = -1, ptrY = -1, scrollX = 0, scrollY = 0;
  let mDown = false, mPress = false, mRel = false;
  let mrDown = false, mrPress = false, mrRel = false;
  let uiFontBase = 'system-ui,-apple-system,sans-serif';
  let uiFontMono = 'ui-monospace,SFMono-Regular,Menlo,monospace';
  let clearCss = '#121212';

  const ensureMem = need => {
    if (need <= memBuf.byteLength) return;
    let cap = memBuf.byteLength;
    while (cap < need) cap *= 2;
    if (cap > HEAP_MAX) throw new Error('Out of memory in ns_cpu VM');
    const next = new ArrayBuffer(cap);
    new Uint8Array(next).set(u8);
    memBuf = next;
    u8 = new Uint8Array(memBuf);
    dv = new DataView(memBuf);
  };

  const allocPersist = n => {
    const sz = Math.max(8, (Number(n) + 7) & ~7);
    const a = persistTop;
    persistTop += sz;
    if (persistTop > SCRATCH_BASE) throw new Error('Persistent heap exhausted');
    u8.fill(0, a, a + sz);
    return a;
  };

  const allocScratch = n => {
    const sz = Math.max(8, (Number(n) + 7) & ~7);
    const a = scratchTop;
    scratchTop += sz;
    ensureMem(scratchTop);
    u8.fill(0, a, a + sz);
    return a;
  };

  const alloc = (n, persist) => persist ? allocPersist(n) : allocScratch(n);

  const checkAddr = a => {
    const n = Number(a);
    if (!Number.isFinite(n) || n < 0 || n >= memBuf.byteLength) throw new Error(`Bad address ${a}`);
    return n;
  };

  const fromBytes = (b, persist = false) => {
    const len = b.length;
    const data = alloc(len + 1, persist);
    u8.set(b, data);
    u8[data + len] = 0;
    const h = alloc(16, persist);
    dv.setUint32(h, data, true);
    dv.setInt32(h + 4, len, true);
    return BigInt(h);
  };

  const fromStr = (s, persist = false) => fromBytes(te.encode(String(s)), persist);

  const readStr = addr => {
    const h = Number(addr);
    if (h <= 0 || h + 8 > memBuf.byteLength) return '';
    const data = dv.getUint32(h, true);
    const len = dv.getInt32(h + 4, true);
    if (len <= 0 || data + len > memBuf.byteLength) return '';
    return td.decode(u8.subarray(data, data + len));
  };

  const readCStr = addr => {
    const p = Number(addr);
    if (p <= 0 || p >= memBuf.byteLength) return '';
    let end = p;
    while (end < memBuf.byteLength && u8[end] !== 0) end++;
    return td.decode(u8.subarray(p, end));
  };

  const writeCStr = (s, persist = false) => {
    const b = te.encode(String(s));
    const p = alloc(b.length + 1, persist);
    u8.set(b, p);
    u8[p + b.length] = 0;
    return BigInt(p);
  };

  const literal = idx => {
    if (literals[idx] === 0n) literals[idx] = fromStr(mod.strings[idx] || '', true);
    return literals[idx];
  };

  const ensureConsts = fn => {
    if (fn.constsReady) return;
    for (let k = 0; k < fn.nconst; k++) {
      fn.consts[k] = fn.constKinds[k] === 1 ? literal(Number(fn.constVals[k])) : fn.constVals[k];
    }
    fn.constsReady = true;
  };

  const fnAddr = fnId => {
    for (const [k, v] of thunks) if (v === fnId) return k;
    const t = nextThunk++;
    thunks.set(t, fnId);
    return t;
  };

  const log = s => {
    consoleBuf += s;
    if (consoleBuf.length > 65536) consoleBuf = consoleBuf.slice(-65536);
    opts.onPrint?.(s);
  };

  const mapHash = (flags, key) => {
    let h = 14695981039346656037n;
    if (flags & MAP_STRKEY) {
      const p = Number(key);
      const data = p > 0 ? dv.getUint32(p, true) : 0;
      const len = p > 0 ? dv.getInt32(p + 4, true) : 0;
      for (let i = 0; i < len; i++) { h ^= BigInt(u8[data + i]); h = u64(h * 1099511628211n); }
    } else {
      h ^= u64(key); h = u64(h * 1099511628211n);
    }
    return h;
  };

  const mapEq = (flags, a, b) => {
    if (!(flags & MAP_STRKEY)) return a === b;
    return readStr(a) === readStr(b);
  };

  const mapProbe = (map, key, forInsert) => {
    const m = Number(map);
    const cap = dv.getInt32(m + 8, true);
    const flags = dv.getInt32(m + 12, true);
    if (cap <= 0) return { slot: 0, insert: 0 };
    const start = Number(mapHash(flags, key) % BigInt(cap));
    let reuse = 0;
    for (let step = 0; step < cap; step++) {
      const slot = m + 16 + ((start + step) % cap) * MAP_SLOT;
      const st = u8[slot];
      if (st === 0) { if (!reuse) reuse = slot; break; }
      if (st === 2) { if (!reuse) reuse = slot; continue; }
      if (mapEq(flags, dv.getBigUint64(slot + 8, true), key)) return { slot, insert: slot };
    }
    return { slot: 0, insert: forInsert ? reuse : 0 };
  };

  const rtCall = (name, a) => {
    switch (name) {
      case 'ns_rt_alloc': return BigInt(allocScratch(Number(a[0])));
      case 'ns_rt_alloc_persist': return BigInt(allocPersist(Number(a[0])));
      case 'ns_rt_clone':
      case 'ns_rt_clone_persist': {
        const src = Number(a[0]), sz = Number(a[1]);
        const dst = alloc(sz, name === 'ns_rt_clone_persist');
        if (src > 0 && sz > 0) u8.copyWithin(dst, src, src + sz);
        return BigInt(dst);
      }
      case 'ns_rt_scope_enter': return BigInt(scratchTop);
      case 'ns_rt_scope_leave': {
        const mark = Number(a[0]), val = a[1], vn = Number(val);
        if (mark >= SCRATCH_BASE && (vn < mark || vn >= scratchTop)) scratchTop = Math.max(mark, pinnedFloor);
        return val;
      }
      case 'ns_rt_promote_str': {
        const p = Number(a[0]);
        return (p > 0 && p < SCRATCH_BASE) ? a[0] : fromStr(readStr(a[0]), true);
      }
      case 'ns_rt_promote_str_in': {
        const p = Number(a[1]);
        return (p > 0 && p < SCRATCH_BASE) ? a[1] : fromStr(readStr(a[1]), true);
      }
      case 'ns_rt_promote_block': {
        const src = Number(a[0]), sz = Number(a[1]);
        if (src > 0 && src < SCRATCH_BASE) return a[0];
        const dst = allocPersist(sz);
        if (src > 0 && sz > 0) u8.set(u8.subarray(src, src + sz), dst);
        return BigInt(dst);
      }
      case 'ns_rt_pin': case 'ns_rt_pin_str': case 'ns_rt_pin_array': case 'ns_rt_pin_all':
      case 'ns_rt_pin_ref': case 'ns_rt_pin_in':
        if (scratchTop > pinnedFloor) pinnedFloor = scratchTop;
        return 0n;
      case 'ns_rt_load': {
        const p = checkAddr(Number(a[0]) + Number(s64(a[1]))), sz = Number(s64(a[2]));
        if (sz === 1) return u64(BigInt((u8[p] << 24) >> 24));
        if (sz === -1) return BigInt(u8[p]);
        if (sz === 2) return u64(BigInt(dv.getInt16(p, true)));
        if (sz === -2) return BigInt(dv.getUint16(p, true));
        if (sz === 4) return u64(BigInt(dv.getInt32(p, true)));
        if (sz === -4) return BigInt(dv.getUint32(p, true));
        return dv.getBigUint64(p, true);
      }
      case 'ns_rt_store': {
        const p = checkAddr(Number(a[0]) + Number(s64(a[1]))), v = a[2], sz = Number(s64(a[3]));
        if (Math.abs(sz) === 1) u8[p] = Number(v & 0xffn);
        else if (Math.abs(sz) === 2) dv.setUint16(p, Number(v & 0xffffn), true);
        else if (Math.abs(sz) === 4) dv.setUint32(p, u32(v), true);
        else dv.setBigUint64(p, u64(v), true);
        return 0n;
      }
      case 'ns_rt_copy': {
        const d = checkAddr(a[0]), s = checkAddr(a[1]), sz = Number(a[2]);
        if (sz > 0) u8.copyWithin(d, s, s + sz);
        return 0n;
      }
      case 'ns_rt_array_new':
      case 'ns_rt_array_new_persist': {
        const cnt = Math.max(0, Number(s64(a[0]))), stride = Math.max(1, Number(s64(a[1])));
        const persist = name === 'ns_rt_array_new_persist';
        const data = alloc(Math.max(8, cnt * stride), persist);
        const h = alloc(16, persist);
        dv.setUint32(h, data, true);
        dv.setInt32(h + 4, cnt, true);
        return BigInt(h);
      }
      case 'ns_rt_array_slot':
      case 'ns_rt_array_index': {
        const h = checkAddr(a[0]), idx = Number(s64(a[1])), stride = Number(s64(a[2]));
        const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
        if (idx < 0 || idx >= len) throw new Error(`Array index out of bounds ${idx} / ${len}`);
        const p = data + idx * stride;
        if (name === 'ns_rt_array_slot') return BigInt(p);
        if (stride === 1) return BigInt(u8[p]);
        if (stride === 2) return BigInt(dv.getUint16(p, true));
        if (stride === 4) return BigInt(dv.getUint32(p, true));
        return dv.getBigUint64(p, true);
      }
      case 'ns_rt_array_store': {
        const h = checkAddr(a[0]), idx = Number(s64(a[1])), v = a[2], stride = Number(s64(a[3]));
        const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
        if (idx < 0 || idx >= len) throw new Error(`Array store out of bounds ${idx} / ${len}`);
        const p = data + idx * stride;
        if (stride === 1) u8[p] = Number(v & 0xffn);
        else if (stride === 2) dv.setUint16(p, Number(v & 0xffffn), true);
        else if (stride === 4) dv.setUint32(p, u32(v), true);
        else dv.setBigUint64(p, u64(v), true);
        return 0n;
      }
      case 'ns_rt_print': log(readStr(a[0])); return 0n;
      case 'ns_rt_strcat': return fromStr(readStr(a[0]) + readStr(a[1]), false);
      case 'ns_rt_strcmp': {
        const x = readStr(a[0]), y = readStr(a[1]);
        return x === y ? 0n : x < y ? u64(-1n) : 1n;
      }
      case 'ns_rt_substr': {
        const b = te.encode(readStr(a[0]));
        const start = Math.max(0, Math.min(b.length, Number(s64(a[1]))));
        const len = Math.max(0, Math.min(b.length - start, Number(s64(a[2]))));
        return fromBytes(b.subarray(start, start + len), false);
      }
      case 'ns_rt_unescape': {
        const s = readStr(a[0]).replace(/\\([nrt\\'"0])/g, (_, c) => ({ n: '\n', r: '\r', t: '\t', '\\': '\\', "'": "'", '"': '"', '0': '\0' })[c]);
        return fromStr(s, false);
      }
      case 'ns_rt_utf8_len': return BigInt([...readStr(a[0])].length);
      case 'ns_rt_itos': return fromStr(s64(a[0]).toString(), false);
      case 'ns_rt_utos': return fromStr(u64(a[0]).toString(), false);
      case 'ns_rt_btos': return fromStr(a[0] !== 0n ? 'true' : 'false', false);
      case 'ns_rt_ftos':
      case 'ns_rt_fmtf': return fromStr(String(f64(a[0])), false);
      case 'ns_rt_stof': return b64(parseFloat(readStr(a[0])) || 0);
      case 'ns_rt_fmod': return b64(f64(a[0]) % f64(a[1]));
      case 'ns_rt_fmodf': return b32(f32(a[0]) % f32(a[1]));
      case 'ns_rt_sqrt': return b64(Math.sqrt(f64(a[0])));
      case 'ns_rt_sin': return b64(Math.sin(f64(a[0])));
      case 'ns_rt_cos': return b64(Math.cos(f64(a[0])));
      case 'ns_rt_tan': return b64(Math.tan(f64(a[0])));
      case 'ns_rt_asin': return b64(Math.asin(f64(a[0])));
      case 'ns_rt_acos': return b64(Math.acos(f64(a[0])));
      case 'ns_rt_atan2': return b64(Math.atan2(f64(a[0]), f64(a[1])));
      case 'ns_rt_math_floor': return b64(Math.floor(f64(a[0])));
      case 'ns_rt_ceil': return b64(Math.ceil(f64(a[0])));
      case 'ns_rt_exp': return b64(Math.exp(f64(a[0])));
      case 'ns_rt_exp2': return b64(Math.pow(2, f64(a[0])));
      case 'ns_rt_log2': return b64(Math.log2(f64(a[0])));
      case 'ns_rt_pow': return b64(Math.pow(f64(a[0]), f64(a[1])));
      case 'ns_rt_f32_bits': return BigInt(u32(a[0]));
      case 'ns_rt_f32_from_bits': return BigInt(u32(a[0]));
      case 'ns_rt_map_new':
      case 'ns_rt_map_new_persist': {
        const cap = Math.max(1, Number(s64(a[0]))), flags = Number(s64(a[1]));
        const m = alloc(16 + cap * MAP_SLOT, name === 'ns_rt_map_new_persist');
        dv.setInt32(m + 8, cap, true);
        dv.setInt32(m + 12, flags, true);
        return BigInt(m);
      }
      case 'ns_rt_map_get': {
        const { slot } = mapProbe(a[0], a[1], false);
        if (!slot) throw new Error('Dict key not found');
        return dv.getBigUint64(slot + 16, true);
      }
      case 'ns_rt_map_set': {
        const m = Number(a[0]);
        const { slot, insert } = mapProbe(a[0], a[1], true);
        if (slot) { dv.setBigUint64(slot + 16, u64(a[2]), true); return 0n; }
        if (!insert) throw new Error('Dict capacity exceeded');
        u8[insert] = 1;
        dv.setBigUint64(insert + 8, u64(a[1]), true);
        dv.setBigUint64(insert + 16, u64(a[2]), true);
        dv.setInt32(m + 4, dv.getInt32(m + 4, true) + 1, true);
        return 0n;
      }
      case 'ns_rt_map_has': return mapProbe(a[0], a[1], false).slot ? 1n : 0n;
      case 'ns_rt_map_insert': {
        const m = Number(a[0]);
        const { slot, insert } = mapProbe(a[0], a[1], true);
        if (slot) return 0n;
        if (!insert) throw new Error('Set capacity exceeded');
        u8[insert] = 1;
        dv.setBigUint64(insert + 8, u64(a[1]), true);
        dv.setInt32(m + 4, dv.getInt32(m + 4, true) + 1, true);
        return 1n;
      }
      case 'ns_rt_map_remove': {
        const { slot } = mapProbe(a[0], a[1], false);
        if (!slot) return 0n;
        u8[slot] = 2;
        const m = Number(a[0]), live = dv.getInt32(m + 4, true);
        if (live > 0) dv.setInt32(m + 4, live - 1, true);
        return 1n;
      }
      case 'ns_rt_map_slot_live': {
        const m = Number(a[0]), idx = Number(s64(a[1])), cap = dv.getInt32(m + 8, true);
        return (idx >= 0 && idx < cap && u8[m + 16 + idx * MAP_SLOT] === 1) ? 1n : 0n;
      }
      case 'ns_rt_map_slot_key': {
        const m = Number(a[0]), idx = Number(s64(a[1]));
        return dv.getBigUint64(m + 16 + idx * MAP_SLOT + 8, true);
      }
      case 'ns_rt_union_new':
      case 'ns_rt_union_new_persist': {
        const u = alloc(16, name === 'ns_rt_union_new_persist');
        dv.setInt32(u, Number(s64(a[0])), true);
        dv.setBigUint64(u + 8, u64(a[1]), true);
        return BigInt(u);
      }
      case 'ns_rt_union_as': {
        const u = checkAddr(a[0]);
        return dv.getBigUint64(u + 8, true);
      }
      case 'ns_rt_to_cstr': return a[0] > 0n ? BigInt(dv.getUint32(Number(a[0]), true)) : writeCStr('', false);
      case 'ns_rt_from_cstr': return fromStr(readCStr(a[0]), false);
      case 'ns_rt_from_bytes_persist': {
        const p = Number(a[0]), len = Math.max(0, Number(s64(a[1])));
        return fromBytes(u8.subarray(p, p + len), true);
      }
      case 'ns_rt_native_ptr': return a[0];
      case 'ns_rt_array_ptr': return a[0] > 0n ? BigInt(dv.getUint32(Number(a[0]), true)) : 0n;
      case 'ns_rt_callback': {
        const fnv = Number(a[0]);
        if (fnv <= 0) return 0n;
        const code = dv.getBigUint64(fnv, true);
        const cb = nextCb++;
        cbTable.set(cb, { code, env: a[0] });
        return cb;
      }
      default:
        return 0n;
    }
  };

  const syncViewMem = () => {
    if (!viewPtr) return;
    const p = viewPtr;
    dv.setInt32(p + 16, width, true);
    dv.setInt32(p + 20, height, true);
    dv.setInt32(p + 24, width, true);
    dv.setInt32(p + 28, height, true);
    dv.setFloat64(p + 32, ptrX, true);
    dv.setFloat64(p + 40, ptrY, true);
    dv.setFloat64(p + 48, scrollX, true);
    dv.setFloat64(p + 56, scrollY, true);
    dv.setInt32(p + 64, mDown ? 1 : 0, true);
    dv.setInt32(p + 68, mPress ? 1 : 0, true);
    dv.setInt32(p + 72, mRel ? 1 : 0, true);
    dv.setInt32(p + 76, mrDown ? 1 : 0, true);
    dv.setInt32(p + 80, mrPress ? 1 : 0, true);
    dv.setInt32(p + 84, mrRel ? 1 : 0, true);
    dv.setFloat64(p + 104, 1.0, true);
    dv.setFloat64(p + 112, 1.0, true);
  };

  const setFont = (px, fontType) => {
    if (!ctx) return;
    ctx.font = `${Math.max(1, px)}px ${fontType === 1 ? uiFontMono : uiFontBase}`;
  };

  const roundRectPath = (x, y, w, h, r) => {
    const rad = Math.max(0, Math.min(r, w * 0.5, h * 0.5));
    ctx.beginPath();
    if (ctx.roundRect) ctx.roundRect(x, y, w, h, rad);
    else {
      ctx.moveTo(x + rad, y);
      ctx.lineTo(x + w - rad, y);
      ctx.quadraticCurveTo(x + w, y, x + w, y + rad);
      ctx.lineTo(x + w, y + h - rad);
      ctx.quadraticCurveTo(x + w, y + h, x + w - rad, y + h);
      ctx.lineTo(x + rad, y + h);
      ctx.quadraticCurveTo(x, y + h, x, y + h - rad);
      ctx.lineTo(x, y + rad);
      ctx.quadraticCurveTo(x, y, x + rad, y);
    }
  };

  const ffiStr = (site, a, i) => (site.params[i] === 10 ? readStr(a[i]) : readCStr(a[i]));
  const ffiRetStr = (site, s) => (site.ret === 10 ? fromStr(s, false) : writeCStr(s, false));

  const ffiCall = (site, a) => {
    const n = site.name;
    // os
    if (n === 'os_time') return b64(performance.now() * 0.001);
    if (n === 'os_time_us') return BigInt(Math.floor(performance.now() * 1000));
    if (n === 'os_time_ms') return BigInt(Math.floor(Date.now()));
    if (n === 'os_date_now') return BigInt(Math.floor(Date.now()));
    if (n === 'os_platform' || n === 'os_path_kind') return 0n;
    if (n === 'os_env' || n === 'os_app_data_dir') return ffiRetStr(site, '');
    if (n === 'os_cwd') return ffiRetStr(site, '/');
    if (n === 'os_time_string') return ffiRetStr(site, new Date().toTimeString().slice(0, 8));
    if (n === 'os_locale_date_string') return ffiRetStr(site, new Date().toDateString());
    if (n === 'os_text_hash') {
      const s = ffiStr(site, a, 0);
      let h = 14695981039346656037n;
      for (const ch of te.encode(s)) { h ^= BigInt(ch); h = u64(h * 1099511628211n); }
      return ffiRetStr(site, h.toString(16).padStart(16, '0'));
    }
    // view
    if (n === 'view_create' || n === 'view_create_no_title') {
      title = ffiStr(site, a, 0) || title;
      if (!viewPtr) viewPtr = allocPersist(VIEW_SIZE);
      syncViewMem();
      opts.onTitle?.(title);
      return BigInt(viewPtr);
    }
    if (n === 'view_run') {
      if (viewPtr) {
        const launchCb = dv.getBigUint64(viewPtr + 176, true);
        if (launchCb) invokeCallback(launchCb, BigInt(viewPtr));
      }
      return 0n;
    }
    if (n === 'view_close') { closeRequested = true; return 0n; }
    if (n === 'view_set_title') { title = ffiStr(site, a, 1) || title; opts.onTitle?.(title); return 0n; }
    if (n === 'view_is_active') return 1n;
    if (n === 'view_is_key_pressed') return pressedKeys.has(s32(a[1])) ? 1n : 0n;
    if (n === 'view_take_key_press') {
      const k = s32(a[1]), i = keyQueue.findIndex(e => e.code === k);
      if (i < 0) return u64(-1n);
      const ev = keyQueue.splice(i, 1)[0];
      return BigInt(ev.mods);
    }
    if (n === 'view_clear_key_presses') { keyQueue.length = 0; return 0n; }
    if (n === 'view_take_text') { const s = textBuf; textBuf = ''; return ffiRetStr(site, s); }
    if (n === 'view_set_text_input') { textEnabled = a[1] !== 0n; return 0n; }
    if (n === 'view_input_reset') {
      mPress = mRel = mrPress = mrRel = false;
      scrollX = scrollY = 0;
      keyQueue.length = 0;
      textBuf = '';
      syncViewMem();
      return 0n;
    }
    if (n === 'view_set_cursor' || n === 'view_set_app_name' || n === 'view_set_frame_per_second' ||
        n === 'view_request_frame' || n === 'view_request_frame_after' || n === 'view_set_fullscreen' ||
        n === 'view_set_titlebar_height' || n === 'view_titlebar_clear_rects' || n === 'view_titlebar_add_no_drag' ||
        n === 'view_set_dock_menu' || n === 'view_set_safe_area' || n === 'view_window_minimize' ||
        n === 'view_window_toggle_maximize' || n === 'view_set_clipboard') return 0n;
    if (n === 'view_take_dock_menu') return u64(-1n);
    if (n === 'view_titlebar_height' || n === 'view_titlebar_inset_left' || n === 'view_titlebar_inset_right') return b64(0);
    if (n === 'view_titlebar_hovered_button' || n === 'view_titlebar_pressed_button' ||
        n === 'view_window_is_maximized' || n === 'view_window_is_fullscreen') return 0n;
    if (n === 'view_get_clipboard') return ffiRetStr(site, '');
    // gpu
    if (n === 'gpu_request_device' || n === 'gpu_request_default_device') return 1n;
    if (n === 'gpu_screen_pass_begin' || n === 'gpu_screen_pass_begin_depth') {
      if (ctx) {
        const r = Math.round(Math.max(0, Math.min(1, f64(a[1]))) * 255);
        const g = Math.round(Math.max(0, Math.min(1, f64(a[2]))) * 255);
        const b = Math.round(Math.max(0, Math.min(1, f64(a[3]))) * 255);
        const al = Math.max(0, Math.min(1, f64(a[4])));
        ctx.fillStyle = `rgba(${r},${g},${b},${al})`;
        ctx.fillRect(0, 0, width, height);
      }
      return 0n;
    }
    if (n === 'gpu_commit' || n === 'gpu_pass_end' || n === 'gpu_set_viewport' || n === 'gpu_set_scissor' || n === 'gpu_destroy_device') return 0n;
    // ui (Canvas 2D)
    if (n === 'ui_renderer_create') return BigInt(allocPersist(16));
    if (n === 'ui_renderer_destroy' || n === 'ui_resize' || n === 'ui_resize_to' || n === 'ui_begin_overlay' ||
        n === 'ui_set_safe_area_enabled' || n === 'ui_set_safe_area_insets' || n === 'ui_reset_safe_area_insets') return 0n;
    if (n === 'ui_load_font' || n === 'ui_load_font_file' || n === 'ui_load_builtin_font' || n === 'ui_load_builtin_chinese_font') return 1n;
    if (n === 'ui_set_font_path') return 0n;
    if (n === 'ui_canvas_width') return BigInt(width);
    if (n === 'ui_canvas_height') return BigInt(height);
    if (n === 'ui_content_x' || n === 'ui_surface_x' || n === 'ui_content_y' || n === 'ui_surface_y') return a[1];
    if (n === 'ui_pack_color') return packHexColor(ffiStr(site, a, 0));
    if (n === 'ui_pack_rgba_floats') {
      const ch = v => Math.round(Math.max(0, Math.min(1, f64(v))) * 255);
      return BigInt(((ch(a[3]) << 24) | (ch(a[2]) << 16) | (ch(a[1]) << 8) | ch(a[0])) >>> 0);
    }
    if (n === 'ui_begin_frame') {
      if (ctx) { ctx.save(); ctx.setTransform(1, 0, 0, 1, 0, 0); ctx.fillStyle = clearCss; ctx.fillRect(0, 0, width, height); }
      return 0n;
    }
    if (n === 'ui_flush' || n === 'ui_flush_overlay') {
      if (a[1] > 0n) {
        const cp = Number(a[1]);
        const c = o => Math.round(Math.max(0, Math.min(1, dv.getFloat32(cp + o, true))) * 255);
        clearCss = `rgba(${c(0)},${c(4)},${c(8)},${Math.max(0, Math.min(1, dv.getFloat32(cp + 12, true))).toFixed(3)})`;
      }
      if (ctx) ctx.restore();
      return 0n;
    }
    if (n === 'ui_fill_rect' && ctx) {
      ctx.fillStyle = cssColor(a[5]);
      ctx.fillRect(f64(a[1]), f64(a[2]), f64(a[3]), f64(a[4]));
      return 0n;
    }
    if (n === 'ui_stroke_rect' && ctx) {
      ctx.strokeStyle = cssColor(a[6]);
      ctx.lineWidth = Math.max(0.5, f64(a[5]));
      ctx.strokeRect(f64(a[1]) + 0.5, f64(a[2]) + 0.5, Math.max(0, f64(a[3]) - 1), Math.max(0, f64(a[4]) - 1));
      return 0n;
    }
    if (n === 'ui_fill_round_rect' && ctx) {
      ctx.fillStyle = cssColor(a[6]);
      roundRectPath(f64(a[1]), f64(a[2]), f64(a[3]), f64(a[4]), f64(a[5]));
      ctx.fill();
      return 0n;
    }
    if (n === 'ui_stroke_round_rect' && ctx) {
      ctx.strokeStyle = cssColor(a[7]);
      ctx.lineWidth = Math.max(0.5, f64(a[6]));
      roundRectPath(f64(a[1]) + 0.5, f64(a[2]) + 0.5, Math.max(0, f64(a[3]) - 1), Math.max(0, f64(a[4]) - 1), f64(a[5]));
      ctx.stroke();
      return 0n;
    }
    if (n === 'ui_fill_circle' && ctx) {
      ctx.fillStyle = cssColor(a[4]);
      ctx.beginPath();
      ctx.arc(f64(a[1]), f64(a[2]), Math.max(0, f64(a[3])), 0, Math.PI * 2);
      ctx.fill();
      return 0n;
    }
    if (n === 'ui_stroke_circle' && ctx) {
      ctx.strokeStyle = cssColor(a[5]);
      ctx.lineWidth = Math.max(0.5, f64(a[4]));
      ctx.beginPath();
      ctx.arc(f64(a[1]), f64(a[2]), Math.max(0, f64(a[3])), 0, Math.PI * 2);
      ctx.stroke();
      return 0n;
    }
    if (n === 'ui_stroke_line' && ctx) {
      ctx.strokeStyle = cssColor(a[6]);
      ctx.lineWidth = Math.max(0.5, f64(a[5]));
      ctx.beginPath();
      ctx.moveTo(f64(a[1]), f64(a[2]));
      ctx.lineTo(f64(a[3]), f64(a[4]));
      ctx.stroke();
      return 0n;
    }
    if (n === 'ui_stroke_polyline' && ctx) {
      const cnt = s32(a[2]);
      if (cnt > 1 && a[1] > 0n) {
        const ptr = Number(a[1]);
        const data = site.params[1] === 12 ? dv.getUint32(ptr, true) : ptr;
        ctx.strokeStyle = cssColor(a[4]);
        ctx.lineWidth = Math.max(0.5, f64(a[3]));
        ctx.beginPath();
        ctx.moveTo(dv.getFloat64(data, true), dv.getFloat64(data + 8, true));
        for (let i = 1; i < cnt; i++) {
          ctx.lineTo(dv.getFloat64(data + i * 16, true), dv.getFloat64(data + i * 16 + 8, true));
        }
        ctx.stroke();
      }
      return 0n;
    }
    if (n === 'ui_push_clip' && ctx) {
      ctx.save();
      ctx.beginPath();
      ctx.rect(f64(a[1]), f64(a[2]), f64(a[3]), f64(a[4]));
      ctx.clip();
      return 0n;
    }
    if (n === 'ui_push_clip_round' && ctx) {
      ctx.save();
      roundRectPath(f64(a[1]), f64(a[2]), f64(a[3]), f64(a[4]), f64(a[5]));
      ctx.clip();
      return 0n;
    }
    if (n === 'ui_pop_clip' && ctx) { ctx.restore(); return 0n; }
    if (n === 'ui_draw_text' && ctx) {
      const px = f64(a[4]);
      setFont(px, s32(a[6]));
      ctx.fillStyle = cssColor(a[5]);
      ctx.textBaseline = 'top';
      ctx.fillText(ffiStr(site, a, 3), f64(a[1]), f64(a[2]));
      return 0n;
    }
    if (n === 'ui_text_v_center_y') {
      const y = f64(a[1]), h = f64(a[2]), px = f64(a[3]);
      return b64(y + (h - px) * 0.5);
    }
    if (n === 'ui_text_width') {
      const text = ffiStr(site, a, 1), px = f64(a[2]);
      let w = text.length * px * 0.6;
      if (ctx) { setFont(px, s32(a[3])); w = ctx.measureText(text).width; }
      return b64(w);
    }
    if (n === 'ui_measure_text') {
      const text = ffiStr(site, a, 1), px = f64(a[2]);
      let w = text.length * px * 0.6;
      if (ctx) { setFont(px, s32(a[3])); w = ctx.measureText(text).width; }
      const p = allocScratch(16);
      dv.setFloat64(p, w, true);
      dv.setFloat64(p + 8, px * 1.2, true);
      return BigInt(p);
    }
    if (n === 'font_resolve_system_cached' || n === 'font_resolve_cached' ||
        n === 'font_system_main_path' || n === 'font_system_serif_path' || n === 'font_system_mono_path') {
      return ffiRetStr(site, '');
    }
    return 0n;
  };

  const exec = (fnId, args) => {
    let fn = mod.fns[fnId];
    if (!fn) throw new Error(`Bad function index ${fnId}`);
    ensureConsts(fn);
    let base = rtop;
    if (base + fn.frame >= regStack.length) throw new Error('Register stack overflow');
    let r = regStack;
    const savedDepth = [];
    for (let i = 0; i < fn.nparams; i++) r[base + i] = args[i] ?? 0n;
    for (let i = fn.nparams; i < fn.nregs; i++) r[base + i] = 0n;
    if (fn.nconst) r.set(fn.consts, base + fn.nregs);
    let pc = 0, code = fn.code, steps = 0;

    while (true) {
      if (++steps > MAX_STEPS) throw new Error(`Execution limit exceeded in ${fn.name}`);
      const op = code[pc];
      switch (op) {
        case OP.NOP: pc++; break;
        case OP.MOV: r[base + code[pc + 1]] = r[base + code[pc + 2]]; pc += 3; break;
        case OP.ZERO: r[base + code[pc + 1]] = 0n; pc += 2; break;
        case OP.ADD: r[base + code[pc + 1]] = u64(r[base + code[pc + 2]] + r[base + code[pc + 3]]); pc += 4; break;
        case OP.SUB: r[base + code[pc + 1]] = u64(r[base + code[pc + 2]] - r[base + code[pc + 3]]); pc += 4; break;
        case OP.MUL: r[base + code[pc + 1]] = u64(r[base + code[pc + 2]] * r[base + code[pc + 3]]); pc += 4; break;
        case OP.DIVS: {
          const b = s64(r[base + code[pc + 3]]);
          if (b === 0n) throw new Error(`Division by zero in ${fn.name}`);
          r[base + code[pc + 1]] = u64(s64(r[base + code[pc + 2]]) / b); pc += 4; break;
        }
        case OP.DIVU: {
          const b = r[base + code[pc + 3]];
          if (b === 0n) throw new Error(`Division by zero in ${fn.name}`);
          r[base + code[pc + 1]] = r[base + code[pc + 2]] / b; pc += 4; break;
        }
        case OP.MODS: {
          const b = s64(r[base + code[pc + 3]]);
          if (b === 0n) throw new Error(`Modulo by zero in ${fn.name}`);
          r[base + code[pc + 1]] = u64(s64(r[base + code[pc + 2]]) % b); pc += 4; break;
        }
        case OP.MODU: {
          const b = r[base + code[pc + 3]];
          if (b === 0n) throw new Error(`Modulo by zero in ${fn.name}`);
          r[base + code[pc + 1]] = r[base + code[pc + 2]] % b; pc += 4; break;
        }
        case OP.AND: r[base + code[pc + 1]] = r[base + code[pc + 2]] & r[base + code[pc + 3]]; pc += 4; break;
        case OP.OR: r[base + code[pc + 1]] = r[base + code[pc + 2]] | r[base + code[pc + 3]]; pc += 4; break;
        case OP.XOR: r[base + code[pc + 1]] = r[base + code[pc + 2]] ^ r[base + code[pc + 3]]; pc += 4; break;
        case OP.SHL: r[base + code[pc + 1]] = u64(r[base + code[pc + 2]] << (r[base + code[pc + 3]] & 63n)); pc += 4; break;
        case OP.SHRS: r[base + code[pc + 1]] = u64(s64(r[base + code[pc + 2]]) >> (r[base + code[pc + 3]] & 63n)); pc += 4; break;
        case OP.SHRU: r[base + code[pc + 1]] = r[base + code[pc + 2]] >> (r[base + code[pc + 3]] & 63n); pc += 4; break;
        case OP.NEG: r[base + code[pc + 1]] = u64(-r[base + code[pc + 2]]); pc += 3; break;
        case OP.NOT: r[base + code[pc + 1]] = r[base + code[pc + 2]] === 0n ? 1n : 0n; pc += 3; break;
        case OP.ADDW: r[base + code[pc + 1]] = BigInt((u32(r[base + code[pc + 2]]) + u32(r[base + code[pc + 3]])) >>> 0); pc += 4; break;
        case OP.SUBW: r[base + code[pc + 1]] = BigInt((u32(r[base + code[pc + 2]]) - u32(r[base + code[pc + 3]])) >>> 0); pc += 4; break;
        case OP.MULW: r[base + code[pc + 1]] = BigInt(Math.imul(u32(r[base + code[pc + 2]]), u32(r[base + code[pc + 3]])) >>> 0); pc += 4; break;
        case OP.SHLW: r[base + code[pc + 1]] = BigInt((u32(r[base + code[pc + 2]]) << (u32(r[base + code[pc + 3]]) & 31)) >>> 0); pc += 4; break;
        case OP.NEGW: r[base + code[pc + 1]] = BigInt((-u32(r[base + code[pc + 2]])) >>> 0); pc += 3; break;
        case OP.ADDI: {
          const imm = (code[pc + 3] | (code[pc + 4] << 16)) | 0;
          r[base + code[pc + 1]] = u64(r[base + code[pc + 2]] + BigInt(imm));
          pc += 5; break;
        }
        case OP.FADD64: r[base + code[pc + 1]] = b64(f64(r[base + code[pc + 2]]) + f64(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FSUB64: r[base + code[pc + 1]] = b64(f64(r[base + code[pc + 2]]) - f64(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FMUL64: r[base + code[pc + 1]] = b64(f64(r[base + code[pc + 2]]) * f64(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FDIV64: r[base + code[pc + 1]] = b64(f64(r[base + code[pc + 2]]) / f64(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FADD32: r[base + code[pc + 1]] = b32(f32(r[base + code[pc + 2]]) + f32(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FSUB32: r[base + code[pc + 1]] = b32(f32(r[base + code[pc + 2]]) - f32(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FMUL32: r[base + code[pc + 1]] = b32(f32(r[base + code[pc + 2]]) * f32(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FDIV32: r[base + code[pc + 1]] = b32(f32(r[base + code[pc + 2]]) / f32(r[base + code[pc + 3]])); pc += 4; break;
        case OP.FNEG64: r[base + code[pc + 1]] = r[base + code[pc + 2]] ^ 0x8000000000000000n; pc += 3; break;
        case OP.FNEG32: r[base + code[pc + 1]] = r[base + code[pc + 2]] ^ 0x80000000n; pc += 3; break;
        case OP.EQ: r[base + code[pc + 1]] = r[base + code[pc + 2]] === r[base + code[pc + 3]] ? 1n : 0n; pc += 4; break;
        case OP.NE: r[base + code[pc + 1]] = r[base + code[pc + 2]] !== r[base + code[pc + 3]] ? 1n : 0n; pc += 4; break;
        case OP.LTS: r[base + code[pc + 1]] = s64(r[base + code[pc + 2]]) < s64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.LES: r[base + code[pc + 1]] = s64(r[base + code[pc + 2]]) <= s64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.LTU: r[base + code[pc + 1]] = r[base + code[pc + 2]] < r[base + code[pc + 3]] ? 1n : 0n; pc += 4; break;
        case OP.LEU: r[base + code[pc + 1]] = r[base + code[pc + 2]] <= r[base + code[pc + 3]] ? 1n : 0n; pc += 4; break;
        case OP.FEQ64: r[base + code[pc + 1]] = f64(r[base + code[pc + 2]]) === f64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FNE64: r[base + code[pc + 1]] = f64(r[base + code[pc + 2]]) !== f64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FLT64: r[base + code[pc + 1]] = f64(r[base + code[pc + 2]]) < f64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FLE64: r[base + code[pc + 1]] = f64(r[base + code[pc + 2]]) <= f64(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FEQ32: r[base + code[pc + 1]] = f32(r[base + code[pc + 2]]) === f32(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FNE32: r[base + code[pc + 1]] = f32(r[base + code[pc + 2]]) !== f32(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FLT32: r[base + code[pc + 1]] = f32(r[base + code[pc + 2]]) < f32(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.FLE32: r[base + code[pc + 1]] = f32(r[base + code[pc + 2]]) <= f32(r[base + code[pc + 3]]) ? 1n : 0n; pc += 4; break;
        case OP.JMP: pc = (code[pc + 1] | (code[pc + 2] << 16)) >>> 0; break;
        case OP.BNZ: pc = (r[base + code[pc + 1]] !== 0n ? (code[pc + 2] | (code[pc + 3] << 16)) : (code[pc + 4] | (code[pc + 5] << 16))) >>> 0; break;
        case OP.BEQ: case OP.BNE: case OP.BLTS: case OP.BLES: case OP.BLTU: case OP.BLEU:
        case OP.BFEQ64: case OP.BFNE64: case OP.BFLT64: case OP.BFLE64:
        case OP.BFEQ32: case OP.BFNE32: case OP.BFLT32: case OP.BFLE32: {
          const av = r[base + code[pc + 1]], bv = r[base + code[pc + 2]];
          let cond = false;
          if (op === OP.BEQ) cond = av === bv;
          else if (op === OP.BNE) cond = av !== bv;
          else if (op === OP.BLTS) cond = s64(av) < s64(bv);
          else if (op === OP.BLES) cond = s64(av) <= s64(bv);
          else if (op === OP.BLTU) cond = av < bv;
          else if (op === OP.BLEU) cond = av <= bv;
          else if (op === OP.BFEQ64) cond = f64(av) === f64(bv);
          else if (op === OP.BFNE64) cond = f64(av) !== f64(bv);
          else if (op === OP.BFLT64) cond = f64(av) < f64(bv);
          else if (op === OP.BFLE64) cond = f64(av) <= f64(bv);
          else if (op === OP.BFEQ32) cond = f32(av) === f32(bv);
          else if (op === OP.BFNE32) cond = f32(av) !== f32(bv);
          else if (op === OP.BFLT32) cond = f32(av) < f32(bv);
          else cond = f32(av) <= f32(bv);
          pc = (cond ? (code[pc + 3] | (code[pc + 4] << 16)) : (code[pc + 5] | (code[pc + 6] << 16))) >>> 0;
          break;
        }
        case OP.SEXT8: r[base + code[pc + 1]] = u64(BigInt((Number(r[base + code[pc + 2]] & 0xffn) << 24) >> 24)); pc += 3; break;
        case OP.ZEXT8: r[base + code[pc + 1]] = r[base + code[pc + 2]] & 0xffn; pc += 3; break;
        case OP.SEXT16: r[base + code[pc + 1]] = u64(BigInt((Number(r[base + code[pc + 2]] & 0xffffn) << 16) >> 16)); pc += 3; break;
        case OP.ZEXT16: r[base + code[pc + 1]] = r[base + code[pc + 2]] & 0xffffn; pc += 3; break;
        case OP.SEXT32: r[base + code[pc + 1]] = u64(BigInt.asIntN(32, r[base + code[pc + 2]])); pc += 3; break;
        case OP.ZEXT32: r[base + code[pc + 1]] = r[base + code[pc + 2]] & 0xffffffffn; pc += 3; break;
        case OP.I2F64: r[base + code[pc + 1]] = b64(Number(s64(r[base + code[pc + 2]]))); pc += 3; break;
        case OP.I2F32: r[base + code[pc + 1]] = b32(Number(s64(r[base + code[pc + 2]]))); pc += 3; break;
        case OP.F64TOI: r[base + code[pc + 1]] = ftoi(f64(r[base + code[pc + 2]])); pc += 3; break;
        case OP.F32TOI: r[base + code[pc + 1]] = ftoi(f32(r[base + code[pc + 2]])); pc += 3; break;
        case OP.F32TO64: r[base + code[pc + 1]] = b64(f32(r[base + code[pc + 2]])); pc += 3; break;
        case OP.F64TO32: r[base + code[pc + 1]] = b32(f64(r[base + code[pc + 2]])); pc += 3; break;
        case OP.LD8S: case OP.LD8U: case OP.LD16S: case OP.LD16U: case OP.LD32: case OP.LD32U: case OP.LD64: {
          const disp = (code[pc + 3] | (code[pc + 4] << 16)) | 0;
          const p = checkAddr(Number(r[base + code[pc + 2]]) + disp);
          if (op === OP.LD8S) r[base + code[pc + 1]] = u64(BigInt((u8[p] << 24) >> 24));
          else if (op === OP.LD8U) r[base + code[pc + 1]] = BigInt(u8[p]);
          else if (op === OP.LD16S) r[base + code[pc + 1]] = u64(BigInt(dv.getInt16(p, true)));
          else if (op === OP.LD16U) r[base + code[pc + 1]] = BigInt(dv.getUint16(p, true));
          else if (op === OP.LD32) r[base + code[pc + 1]] = u64(BigInt(dv.getInt32(p, true)));
          else if (op === OP.LD32U) r[base + code[pc + 1]] = BigInt(dv.getUint32(p, true));
          else r[base + code[pc + 1]] = dv.getBigUint64(p, true);
          pc += 5; break;
        }
        case OP.LDX64: {
          const p = checkAddr(r[base + code[pc + 2]] + r[base + code[pc + 3]]);
          r[base + code[pc + 1]] = dv.getBigUint64(p, true);
          pc += 4; break;
        }
        case OP.ST8: case OP.ST16: case OP.ST32: case OP.ST64: {
          const disp = (code[pc + 2] | (code[pc + 3] << 16)) | 0;
          const p = checkAddr(Number(r[base + code[pc + 1]]) + disp);
          const v = r[base + code[pc + 4]];
          if (op === OP.ST8) u8[p] = Number(v & 0xffn);
          else if (op === OP.ST16) dv.setUint16(p, Number(v & 0xffffn), true);
          else if (op === OP.ST32) dv.setUint32(p, u32(v), true);
          else dv.setBigUint64(p, u64(v), true);
          pc += 5; break;
        }
        case OP.STCOPY: {
          const disp = (code[pc + 2] | (code[pc + 3] << 16)) | 0;
          const sz = (code[pc + 5] | (code[pc + 6] << 16)) >>> 0;
          if (sz > 0) {
            const dst = checkAddr(Number(r[base + code[pc + 1]]) + disp);
            const src = checkAddr(r[base + code[pc + 4]]);
            u8.copyWithin(dst, src, src + sz);
          }
          pc += 7; break;
        }
        case OP.AIDX8S: case OP.AIDX8U: case OP.AIDX16S: case OP.AIDX16U:
        case OP.AIDX32: case OP.AIDX32U: case OP.AIDX64: {
          const h = checkAddr(r[base + code[pc + 2]]);
          const idx = Number(s64(r[base + code[pc + 3]]));
          const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
          if (idx < 0 || idx >= len) throw new Error(`Array index out of bounds ${idx} / ${len}`);
          const step = op <= OP.AIDX8U ? 1 : op <= OP.AIDX16U ? 2 : op <= OP.AIDX32U ? 4 : 8;
          const p = data + idx * step;
          if (op === OP.AIDX8S) r[base + code[pc + 1]] = u64(BigInt((u8[p] << 24) >> 24));
          else if (op === OP.AIDX8U) r[base + code[pc + 1]] = BigInt(u8[p]);
          else if (op === OP.AIDX16S) r[base + code[pc + 1]] = u64(BigInt(dv.getInt16(p, true)));
          else if (op === OP.AIDX16U) r[base + code[pc + 1]] = BigInt(dv.getUint16(p, true));
          else if (op === OP.AIDX32) r[base + code[pc + 1]] = u64(BigInt(dv.getInt32(p, true)));
          else if (op === OP.AIDX32U) r[base + code[pc + 1]] = BigInt(dv.getUint32(p, true));
          else r[base + code[pc + 1]] = dv.getBigUint64(p, true);
          pc += 4; break;
        }
        case OP.ASLOT: {
          const h = checkAddr(r[base + code[pc + 2]]);
          const idx = Number(s64(r[base + code[pc + 3]]));
          const step = (code[pc + 4] | (code[pc + 5] << 16)) >>> 0;
          const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
          if (idx < 0 || idx >= len) throw new Error(`Array index out of bounds ${idx} / ${len}`);
          r[base + code[pc + 1]] = BigInt(data + idx * step);
          pc += 6; break;
        }
        case OP.AST8: case OP.AST16: case OP.AST32: case OP.AST64: {
          const h = checkAddr(r[base + code[pc + 1]]);
          const idx = Number(s64(r[base + code[pc + 2]]));
          const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
          if (idx < 0 || idx >= len) throw new Error(`Array index out of bounds ${idx} / ${len}`);
          const v = r[base + code[pc + 3]];
          if (op === OP.AST8) u8[data + idx] = Number(v & 0xffn);
          else if (op === OP.AST16) dv.setUint16(data + idx * 2, Number(v & 0xffffn), true);
          else if (op === OP.AST32) dv.setUint32(data + idx * 4, u32(v), true);
          else dv.setBigUint64(data + idx * 8, u64(v), true);
          pc += 4; break;
        }
        case OP.ASTCOPY: {
          const h = checkAddr(r[base + code[pc + 1]]);
          const idx = Number(s64(r[base + code[pc + 2]]));
          const stride = (code[pc + 4] | (code[pc + 5] << 16)) >>> 0;
          const data = dv.getUint32(h, true), len = dv.getInt32(h + 4, true);
          if (idx < 0 || idx >= len) throw new Error(`Array index out of bounds ${idx} / ${len}`);
          const src = checkAddr(r[base + code[pc + 3]]);
          u8.copyWithin(data + idx * stride, src, src + stride);
          pc += 6; break;
        }
        case OP.GGET: r[base + code[pc + 1]] = mod.globals[code[pc + 2]]; pc += 3; break;
        case OP.GSET: mod.globals[code[pc + 1]] = r[base + code[pc + 2]]; pc += 3; break;
        case OP.CALL: {
          const callee = mod.fns[code[pc + 2]];
          const n = code[pc + 3];
          ensureConsts(callee);
          const nbase = base + fn.frame;
          if (nbase + callee.frame >= r.length) throw new Error('Register stack overflow');
          const k = Math.min(n, callee.nparams);
          for (let i = 0; i < k; i++) r[nbase + i] = r[base + code[pc + 4 + i]];
          for (let i = k; i < callee.nparams; i++) r[nbase + i] = 0n;
          for (let i = callee.nparams; i < callee.nregs; i++) r[nbase + i] = 0n;
          if (callee.nconst) r.set(callee.consts, nbase + callee.nregs);
          savedDepth.push({ pc: pc + 4 + n, fn, base, dst: code[pc + 1] });
          fn = callee; base = nbase; code = fn.code; pc = 0;
          break;
        }
        case OP.CALLI: {
          const fnv = Number(r[base + code[pc + 2]]);
          const n = code[pc + 4];
          const target = fnv > 0 ? dv.getBigUint64(checkAddr(fnv), true) : 0n;
          const calleeId = thunks.get(target);
          if (calleeId === undefined) throw new Error('Call through invalid function value');
          const callee = mod.fns[calleeId];
          ensureConsts(callee);
          const nbase = base + fn.frame;
          if (nbase + callee.frame >= r.length) throw new Error('Register stack overflow');
          const k = Math.min(n, callee.nparams);
          for (let i = 0; i < k; i++) r[nbase + i] = r[base + code[pc + 5 + i]];
          for (let i = k; i < callee.nparams; i++) r[nbase + i] = 0n;
          for (let i = callee.nparams; i < callee.nregs; i++) r[nbase + i] = 0n;
          if (callee.nconst) r.set(callee.consts, nbase + callee.nregs);
          savedDepth.push({ pc: pc + 5 + n, fn, base, dst: code[pc + 1] });
          fn = callee; base = nbase; code = fn.code; pc = 0;
          break;
        }
        case OP.RT: {
          const n = code[pc + 3];
          const argv = new Array(n);
          for (let i = 0; i < n; i++) argv[i] = r[base + code[pc + 4 + i]];
          rtop = base + fn.frame;
          r[base + code[pc + 1]] = rtCall(mod.rtNames[code[pc + 2]], argv);
          pc += 4 + n;
          break;
        }
        case OP.FFI: {
          const n = code[pc + 3];
          const argv = new Array(n);
          for (let i = 0; i < n; i++) argv[i] = r[base + code[pc + 4 + i]];
          rtop = base + fn.frame;
          r[base + code[pc + 1]] = ffiCall(mod.ffi[code[pc + 2]], argv);
          pc += 4 + n;
          break;
        }
        case OP.FNADDR: r[base + code[pc + 1]] = fnAddr(code[pc + 2]); pc += 3; break;
        case OP.RET: {
          const val = r[base + code[pc + 1]];
          if (savedDepth.length === 0) return val;
          const prev = savedDepth.pop();
          fn = prev.fn; base = prev.base; code = fn.code; pc = prev.pc;
          r[base + prev.dst] = val;
          break;
        }
        case OP.ASSERT: {
          if (r[base + code[pc + 1]] === 0n) {
            const locIdx = (code[pc + 2] | (code[pc + 3] << 16)) >>> 0;
            const file = mod.strings[mod.locs[locIdx * 2]] || '';
            const line = mod.locs[locIdx * 2 + 1] || 0;
            throw new Error(`assertion failed at ${file}:${line} in fn ${fn.name}`);
          }
          pc += 4; break;
        }
        case OP.TRAP: {
          const locIdx = (code[pc + 1] | (code[pc + 2] << 16)) >>> 0;
          const file = mod.strings[mod.locs[locIdx * 2]] || '';
          const line = mod.locs[locIdx * 2 + 1] || 0;
          throw new Error(`trap at ${file}:${line} in fn ${fn.name}`);
        }
        case OP.DEBUG: pc += 3; break;
        default: throw new Error(`Bad opcode ${op} in fn ${fn.name}`);
      }
    }
  };

  const invokeCallback = (cbHandle, arg) => {
    const cb = cbTable.get(cbHandle);
    if (!cb) return;
    const fnId = thunks.get(cb.code);
    if (fnId === undefined) return;
    exec(fnId, [cb.env, arg]);
  };

  const findFn = name => mod.fns.findIndex(f => f.name === name);

  return {
    get state() { return state; },
    get title() { return title; },
    get exitStatus() { return exitStatus; },
    get error() { return error; },
    get consoleText() { return consoleBuf; },
    get frameCount() { return frameCount; },
    get closeRequested() { return closeRequested; },
    start() {
      try {
        if (mod.initFn !== 0xffffffff) exec(mod.initFn, []);
        if (mod.mainFn !== 0xffffffff) {
          exitStatus = Number(s64(exec(mod.mainFn, [])));
        }
        if (viewPtr && dv.getBigUint64(viewPtr + 184, true) !== 0n) {
          state = 'running';
        } else {
          const fid = findFn('frame');
          if (fid >= 0) { hasFrameFn = true; frameFnId = fid; state = 'running'; }
          else state = 'exited';
        }
      } catch (e) {
        error = String(e?.message || e);
        state = 'fault';
      }
      return state;
    },
    stepFrame(nowSec) {
      if (state !== 'running') return false;
      if (startSec <= 0) startSec = nowSec;
      const savedScratch = scratchTop;
      try {
        syncViewMem();
        if (viewPtr) {
          const cb = dv.getBigUint64(viewPtr + 184, true);
          if (cb) invokeCallback(cb, BigInt(viewPtr));
        } else if (hasFrameFn) {
          exec(frameFnId, [b64((nowSec - startSec) * 1000.0), BigInt(width), BigInt(height)]);
        }
        frameCount++;
        return true;
      } catch (e) {
        error = String(e?.message || e);
        state = 'fault';
        return false;
      } finally {
        scratchTop = Math.max(savedScratch, pinnedFloor);
      }
    },
    resize(w, h) {
      width = Math.max(1, Math.round(w));
      height = Math.max(1, Math.round(h));
      if (canvas) { canvas.width = width; canvas.height = height; }
      syncViewMem();
    },
    setPointer(x, y, down, pressed, released, rDown = false, rPress = false, rRel = false) {
      ptrX = x; ptrY = y;
      mDown = down; if (pressed) mPress = true; if (released) mRel = true;
      mrDown = rDown; if (rPress) mrPress = true; if (rRel) mrRel = true;
      syncViewMem();
    },
    onWheel(dx, dy) { scrollX += dx; scrollY += dy; syncViewMem(); },
    onKey(code, down, mods = 0, text = '') {
      if (down) {
        pressedKeys.add(code);
        keyQueue.push({ code, mods });
        if (textEnabled && text) textBuf += text;
      } else {
        pressedKeys.delete(code);
      }
    },
    dispose() {
      if (viewPtr && state === 'running') {
        const term = dv.getBigUint64(viewPtr + 192, true);
        if (term) { try { invokeCallback(term, BigInt(viewPtr)); } catch {} }
      }
      state = 'idle';
    },
  };
}
