/*
 * Pure JavaScript asset extractor for zelda3-n64.
 *
 * Extracts and compiles zelda3_assets.dat directly from a verified US 1.0
 * SNES ROM in-browser (zero Pyodide / external dependencies, zero copyrighted
 * data embedded). Produces a 100% bit-exact match with assets/restool.py.
 */
(function (global) {
  'use strict';

  // ---- Pure JS SHA-256 (sync, works in browsers & gjs) ----
  const SHA256_K = new Uint32Array([
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  ]);

  function sha256(bytes) {
    const len = bytes.length;
    const bitLenHi = Math.floor((len * 8) / 0x100000000);
    const bitLenLo = (len * 8) >>> 0;
    const paddedLen = ((len + 9 + 63) & ~63);
    const msg = new Uint8Array(paddedLen);
    msg.set(bytes);
    msg[len] = 0x80;
    const dv = new DataView(msg.buffer);
    dv.setUint32(paddedLen - 8, bitLenHi, false);
    dv.setUint32(paddedLen - 4, bitLenLo, false);

    let h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
    let h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
    const w = new Uint32Array(64);

    for (let off = 0; off < paddedLen; off += 64) {
      for (let i = 0; i < 16; i++) w[i] = dv.getUint32(off + i * 4, false);
      for (let i = 16; i < 64; i++) {
        const s0 = ((w[i - 15] >>> 7) | (w[i - 15] << 25)) ^ ((w[i - 15] >>> 18) | (w[i - 15] << 14)) ^ (w[i - 15] >>> 3);
        const s1 = ((w[i - 2] >>> 17) | (w[i - 2] << 15)) ^ ((w[i - 2] >>> 19) | (w[i - 2] << 13)) ^ (w[i - 2] >>> 10);
        w[i] = (w[i - 16] + s0 + w[i - 7] + s1) >>> 0;
      }
      let a = h0, b = h1, c = h2, d = h3, e = h4, f = h5, g = h6, h = h7;
      for (let i = 0; i < 64; i++) {
        const S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
        const ch = (e & f) ^ (~e & g);
        const temp1 = (h + S1 + ch + SHA256_K[i] + w[i]) >>> 0;
        const S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
        const maj = (a & b) ^ (a & c) ^ (b & c);
        const temp2 = (S0 + maj) >>> 0;
        h = g; g = f; f = e; e = (d + temp1) >>> 0;
        d = c; c = b; b = a; a = (temp1 + temp2) >>> 0;
      }
      h0 = (h0 + a) >>> 0; h1 = (h1 + b) >>> 0; h2 = (h2 + c) >>> 0; h3 = (h3 + d) >>> 0;
      h4 = (h4 + e) >>> 0; h5 = (h5 + f) >>> 0; h6 = (h6 + g) >>> 0; h7 = (h7 + h) >>> 0;
    }

    const out = new Uint8Array(32);
    const odv = new DataView(out.buffer);
    odv.setUint32(0, h0, false); odv.setUint32(4, h1, false);
    odv.setUint32(8, h2, false); odv.setUint32(12, h3, false);
    odv.setUint32(16, h4, false); odv.setUint32(20, h5, false);
    odv.setUint32(24, h6, false); odv.setUint32(28, h7, false);
    return out;
  }

  // ---- LoROM Reader ----
  class RomReader {
    constructor(romBytes) {
      this.rom = romBytes;
    }
    getByte(ea) {
      const off = (((ea >>> 16) & 0x7f) * 0x8000) + (ea & 0x7fff);
      return this.rom[off];
    }
    getInt8(ea) {
      const b = this.getByte(ea);
      return b & 0x80 ? b - 256 : b;
    }
    getWord(ea) {
      return this.getByte(ea) | (this.getByte(ea + 1) << 8);
    }
    getInt16(ea) {
      const w = this.getWord(ea);
      return w & 0x8000 ? w - 65536 : w;
    }
    get24(ea) {
      return this.getByte(ea) | (this.getByte(ea + 1) << 8) | (this.getByte(ea + 2) << 16);
    }
    getBytes(addr, n) {
      const out = new Uint8Array(n);
      let ea = addr;
      for (let i = 0; i < n; i++) {
        out[i] = this.getByte(ea);
        ea += 1;
        if ((ea & 0x8000) === 0) ea += 0x8000;
      }
      return out;
    }
    getWords(addr, n) {
      const out = new Uint16Array(n);
      let ea = addr;
      for (let i = 0; i < n; i++) {
        out[i] = this.getWord(ea);
        ea += 2;
        if ((ea & 0x8000) === 0) ea += 0x8000;
      }
      return out;
    }
  }

  // ---- LZ2 Decompressor (util.decomp) ----
  function decomp(rom, ea, offsetIsBe) {
    const result = [];
    let cur = ea;
    function next() {
      const r = rom.getByte(cur);
      cur += 1;
      if ((cur & 0xffff) === 0) cur += 0x8000;
      return r;
    }
    while (true) {
      const b = next();
      if (b === 0xff) {
        return { data: new Uint8Array(result), compLen: (cur - ea) & 0x7fff };
      }
      let cmd, lx;
      if ((b & 0xe0) !== 0xe0) {
        lx = b & 0x1f;
        cmd = b & 0xe0;
      } else {
        cmd = (b << 3) & 0xe0;
        lx = ((b & 3) << 8) | next();
      }
      lx += 1;
      if (cmd === 0x00) {
        while (lx--) result.push(next());
      } else if (cmd & 0x80) {
        let offs = (next() << 8) | next();
        if (!offsetIsBe) offs = ((offs >> 8) | ((offs & 0xff) << 8)) & 0xffff;
        while (lx--) {
          result.push(result[offs]);
          offs += 1;
        }
      } else if ((cmd & 0x40) === 0) {
        const val = next();
        while (lx--) result.push(val);
      } else if ((cmd & 0x20) === 0) {
        const b1 = next(), b2 = next();
        while (lx > 0) {
          result.push(b1);
          if (lx === 1) break;
          result.push(b2);
          lx -= 2;
        }
      } else {
        let val = next();
        while (lx--) {
          result.push(val);
          val = (val + 1) & 0xff;
        }
      }
    }
  }

  // ---- Pack Arrays (compile_resources.pack_arrays) ----
  function packArrays(arr) {
    if (arr.length === 0) return new Uint8Array(0);
    const offs = new Array(arr.length - 1);
    let total = 0;
    for (let i = 0; i < arr.length - 1; i++) {
      total += arr[i].length;
      offs[i] = total;
    }
    const payloadLen = total + arr[arr.length - 1].length;
    const isShort = total < 65536 && arr.length <= 8192;
    const hdrBytes = (arr.length - 1) * (isShort ? 2 : 4);
    const out = new Uint8Array(hdrBytes + payloadLen + 2);
    const dv = new DataView(out.buffer);
    let pos = 0;
    for (let i = 0; i < offs.length; i++) {
      if (isShort) {
        dv.setUint16(pos, offs[i], true);
        pos += 2;
      } else {
        dv.setUint32(pos, offs[i], true);
        pos += 4;
      }
    }
    for (let i = 0; i < arr.length; i++) {
      out.set(arr[i], pos);
      pos += arr[i].length;
    }
    dv.setUint16(pos, isShort ? (arr.length - 1) : (8192 + arr.length - 1), true);
    return out;
  }

  function u16ToBytes(arr) {
    const out = new Uint8Array(arr.length * 2);
    const dv = new DataView(out.buffer);
    for (let i = 0; i < arr.length; i++) dv.setUint16(i * 2, arr[i] & 0xffff, true);
    return out;
  }

  function i16ToBytes(arr) {
    const out = new Uint8Array(arr.length * 2);
    const dv = new DataView(out.buffer);
    for (let i = 0; i < arr.length; i++) dv.setInt16(i * 2, arr[i], true);
    return out;
  }

  function i8ToBytes(arr) {
    const out = new Uint8Array(arr.length);
    for (let i = 0; i < arr.length; i++) out[i] = arr[i] & 0xff;
    return out;
  }

  function asciiBytes(s) {
    const out = new Uint8Array(s.length);
    for (let i = 0; i < s.length; i++) out[i] = s.charCodeAt(i);
    return out;
  }

  // ---- Text Compression & Modernization (US) ----
  const kTextAlphabet_US = [
    "A","B","C","D","E","F","G","H","I","J","K","L","M","N","O","P",
    "Q","R","S","T","U","V","W","X","Y","Z","a","b","c","d","e","f",
    "g","h","i","j","k","l","m","n","o","p","q","r","s","t","u","v",
    "w","x","y","z","0","1","2","3","4","5","6","7","8","9","!","?",
    "-",".",",",
    "[...]",">","(",")",
    "[Ankh]","[Waves]","[Snake]","[LinkL]","[LinkR]",
    "\"","[Up]","[Down]","[Left]",
    "[Right]","'","[1HeartL]","[1HeartR]","[2HeartL]","[3HeartL]","[3HeartR]",
    "[4HeartL]","[4HeartR]"," ","<","[A]","[B]","[X]","[Y]",
  ];

  const kText_CommandLengths_US = [
    1,1,1,1,2,2,2,2,1,1,1,1,1,1,1,1,2,2,2,2,1,1,1,1,1
  ];
  const kText_CommandNames_US = [
    "NextPic","Choose","Item","Name","Window","Number",
    "Position","ScrollSpd","Selchg","Unused_Crash","Choose3",
    "Choose2","Scroll","1","2","3","Color",
    "Wait","Sound","Speed","Unused_Mark","Unused_Mark2","Unused_Clear",
    "Waitkey"
  ];

  const kTextDictionary_US = [
    '    ','   ','  ',"'s ",'and ',
    'are ','all ','ain','and','at ',
    'ast','an','at','ble','ba',
    'be','bo','can ','che','com',
    'ck','des','di','do','en ',
    'er ','ear','ent','ed ','en',
    'er','ev','for','fro','give ',
    'get','go','have','has','her',
    'hi','ha','ight ','ing ','in',
    'is','it','just','know','ly ',
    'la','lo','man','ma','me',
    'mu',"n't ",'non','not','open',
    'ound','out ','of','on','or',
    'per','ple','pow','pro','re ',
    're','some','se','sh','so',
    'st','ter ','thin','ter','tha',
    'the','thi','to','tr','up',
    'ver','with','wa','we','wh',
    'wi','you','Her','Tha','The',
    'Thi','You',
  ];

  function decodeStringsUS(rom) {
    const romAddrs = [0x9c8000, 0x8edf40];
    let p = romAddrs[0], romIdx = 1;
    const result = [];
    while (true) {
      let s = '';
      while (true) {
        const c = rom.getByte(p);
        const l = (c >= 0x67 && c < 0x80) ? kText_CommandLengths_US[c - 0x67] : 1;
        p += l;
        if (c === 0x7f) break;
        if (c < 0x67) {
          s += kTextAlphabet_US[c];
        } else if (c < 0x80) {
          if (l === 2) {
            const param = rom.getByte(p - 1);
            const pStr = param < 10 ? ('0' + param) : String(param);
            s += '[' + kText_CommandNames_US[c - 0x67] + ' ' + pStr + ']';
          } else {
            s += '[' + kText_CommandNames_US[c - 0x67] + ']';
          }
        } else if (c === 0xff) {
          return result;
        } else if (c === 0x80) {
          p = romAddrs[romIdx++];
          s = '';
        } else if (c >= 0x88) {
          s += kTextDictionary_US[c - 0x88];
        } else {
          throw new Error('Unexpected dialogue byte 0x' + c.toString(16));
        }
      }
      result.push(s);
    }
  }

  function modernizeDialogueLine(s) {
    s = s.replace(/(Pendant\s+[Oo]f\s+)Power\b/g, '$1__TMP_WISDOM__');
    s = s.replace(/(Pendant\s+[Oo]f\s+)Wisdom\b/g, '$1Power');
    s = s.replace(/__TMP_WISDOM__/g, 'Wisdom');

    s = s.replace(/\bFlute\b/g, 'Ocarina');
    s = s.replace(/\bflute\b/g, 'ocarina');
    s = s.replace("looks like I can't play my ocarina", "seems I can't play my ocarina");

    s = s.replace(/\bGood(\s+|(?:\[[^\]]+\])+)Bee\b/g, 'Golden$1Bee');
    s = s.replace(/\bgood(\s+|(?:\[[^\]]+\])+)bee\b/g, 'golden$1bee');

    s = s.replace(/\bFaeries\b/g, 'Fairies');
    s = s.replace(/\bfaeries\b/g, 'fairies');
    s = s.replace(/\bFaerie\b/g, 'Fairy');
    s = s.replace(/\bfaerie\b/g, 'fairy');

    s = s.replace(/\bPegasus(\s+|(?:\[[^\]]+\])+)Shoes\b/g, 'Pegasus$1Boots');

    s = s.replace(/\b[Ww]ise(\s+|(?:\[[^\]]+\])+)[Mm]en's([ \t]*)/g, (_, sep, sp) =>
      sep.includes('[') ? "Sages'" + sep : "Sages'" + sp
    );
    s = s.replace(/\b[Ww]ise(\s+|(?:\[[^\]]+\])+)[Mm]en([.,!?]|\[\.\.\.\])?([ \t]*)/g, (match, sep, punct, sp, offset, full) => {
      const p = punct || '';
      if (sep.includes('[')) {
        if (offset + match.length === full.length) return 'Sages' + p;
        return 'Sages' + p + sep;
      }
      return 'Sages' + p + (sp || '');
    });

    s = s.replace(/\bMedicines\b/g, 'Potions');
    s = s.replace(/\bmedicines\b/g, 'potions');
    s = s.replace(/\bMedicine\b/g, 'Potion');
    s = s.replace(/\bmedicine\b/g, 'potion');
    return s;
  }

  function encodeDictionaryUS() {
    const a2i = new Map();
    for (let i = 0; i < kTextAlphabet_US.length; i++) a2i.set(kTextAlphabet_US[i], i);
    return kTextDictionary_US.map((line) => {
      const b = new Uint8Array(line.length);
      for (let i = 0; i < line.length; i++) b[i] = a2i.get(line[i]);
      return b;
    });
  }

  function compressStringsUS(lines) {
    // Group dict entries by first char in exact kTextDictionary_US insertion order
    const rev = new Map();
    for (let i = 0; i < kTextDictionary_US.length; i++) {
      const w = kTextDictionary_US[i];
      const ch = w[0];
      if (!rev.has(ch)) rev.set(ch, []);
      rev.get(ch).push([w, i]);
    }
    const a2i = new Map();
    for (let i = 0; i < kTextAlphabet_US.length; i++) a2i.set(kTextAlphabet_US[i], i);
    const cmd2i = new Map();
    for (let i = 0; i < kText_CommandNames_US.length; i++) cmd2i.set(kText_CommandNames_US[i], i);

    return lines.map((s) => {
      const out = [];
      let i = 0;
      while (i < s.length) {
        const ch = s[i];
        let matched = false;
        const bucket = rev.get(ch);
        if (bucket) {
          for (let j = 0; j < bucket.length; j++) {
            const [w, idx] = bucket[j];
            if (s.startsWith(w, i)) {
              out.push(idx + 0x88);
              i += w.length;
              matched = true;
              break;
            }
          }
        }
        if (matched) continue;

        if (ch === '[') {
          const close = s.indexOf(']', i + 1);
          const full = s.slice(i, close + 1);
          if (a2i.has(full)) {
            out.push(a2i.get(full));
            i = close + 1;
          } else {
            const inner = s.slice(i + 1, close);
            const sp = inner.indexOf(' ');
            if (sp >= 0) {
              const cmd = inner.slice(0, sp);
              const param = parseInt(inner.slice(sp + 1), 10);
              const ci = cmd2i.get(cmd);
              out.push(ci + 0x67, param);
            } else {
              const ci = cmd2i.get(inner);
              out.push(ci + 0x67);
            }
            i = close + 1;
          }
        } else {
          out.push(a2i.get(ch));
          i += 1;
        }
      }
      return new Uint8Array(out);
    });
  }

  // ---- Sound Bank Loader ----
  function loadSoundBankAram(rom, ea) {
    const mem = new Uint8Array(65536);
    for (let j = 0; j <= 256; j++) {
      const numbytes = rom.getWord(ea);
      const target = rom.getWord(ea + 2);
      if (numbytes === 0) break;
      ea += 4;
      for (let i = 0; i < numbytes; i++) {
        mem[target + i] = rom.getByte(ea);
        ea += 1;
        if ((ea & 0xffff) < 0x8000) ea += 0x8000;
      }
    }
    return mem;
  }

  function packSoundChunks(mem, chunks) {
    let total = 2;
    for (const [, ln] of chunks) total += 4 + ln;
    const out = new Uint8Array(total);
    let pos = 0;
    for (const [addr, ln] of chunks) {
      out[pos++] = ln & 0xff;
      out[pos++] = (ln >> 8) & 0xff;
      out[pos++] = addr & 0xff;
      out[pos++] = (addr >> 8) & 0xff;
      out.set(mem.subarray(addr, addr + ln), pos);
      pos += ln;
    }
    out[pos++] = 0;
    out[pos++] = 0;
    return out;
  }

  // ---- Main Extractor ----
  function buildAssetsDat(romBytes) {
    const rom = new RomReader(romBytes);
    const assetList = []; // [{ name, data: Uint8Array }]
    function addU8(name, data) {
      assetList.push({ name, data: data instanceof Uint8Array ? data : new Uint8Array(data) });
    }
    function addU16(name, data) {
      assetList.push({ name, data: u16ToBytes(data) });
    }
    function addI8(name, data) {
      assetList.push({ name, data: i8ToBytes(data) });
    }
    function addI16(name, data) {
      assetList.push({ name, data: i16ToBytes(data) });
    }
    function addPacked(name, arr) {
      assetList.push({ name, data: packArrays(arr) });
    }

    // 1. print_sound_banks()
    addU8('kSoundBank_intro', packSoundChunks(loadSoundBankAram(rom, 0x998000), [
      [0x17c0, 4240], [0x2880, 523], [0x2b00, 1672], [0x3c00, 112],
      [0x3d00, 174], [0x3e00, 225], [0x4000, 31392], [0xd000, 11694],
    ]));
    addU8('kSoundBank_indoor', packSoundChunks(loadSoundBankAram(rom, 0x9b8000), [
      [0x2b00, 1292], [0xd000, 11454],
    ]));
    addU8('kSoundBank_ending', packSoundChunks(loadSoundBankAram(rom, 0x9ad380), [
      [0x2900, 4152], [0xd000, 4192],
    ]));

    // 2. print_dungeon_rooms()
    {
      function decodeRawLayer(p) {
        const objs = [];
        let doors = null;
        while (true) {
          const p0 = rom.getByte(p), p1 = rom.getByte(p + 1);
          const A = p0 | (p1 << 8);
          if (A === 0xffff) return { next: p + 2, objs, doors: null };
          if (A === 0xfff0) { p += 2; break; }
          const p2 = rom.getByte(p + 2);
          objs.push(p0, p1, p2);
          p += 3;
        }
        doors = [];
        while (true) {
          const d0 = rom.getByte(p), d1 = rom.getByte(p + 1);
          if ((d0 | (d1 << 8)) === 0xffff) return { next: p + 2, objs, doors };
          doors.push((d0 & 3) | (d0 & 0xf0), d1);
          p += 2;
        }
      }

      function appendScanBytes(big, little) {
        for (let n = little.length; n >= 0; n--) {
          let match = true;
          if (n > 0) {
            if (big.length < n) {
              match = false;
            } else {
              const start = big.length - n;
              for (let k = 0; k < n; k++) {
                if (big[start + k] !== little[k]) { match = false; break; }
              }
            }
          }
          if (match) {
            const offset = big.length - n;
            for (let k = n; k < little.length; k++) big.push(little[k]);
            return offset;
          }
        }
        return big.length;
      }

      // Chests grouped by room
      const chestsByRoom = new Array(320);
      for (let i = 0; i < 320; i++) chestsByRoom[i] = [];
      for (let i = 0; i < 168; i++) {
        const ea = 0x81e96e + i * 3;
        const roomWord = rom.getWord(ea);
        const item = rom.getByte(ea + 2);
        chestsByRoom[roomWord & 0x7fff].push([roomWord & 0x7fff, (roomWord & 0x8000) !== 0, item]);
      }

      // Pits hurt player set
      const pitsSet = new Set();
      for (let i = 0; i < 57; i++) pitsSet.add(rom.getWord(0x80990C + i * 2));

      const data = [];
      const offsets = new Uint16Array(320);
      const doorOffsets = new Uint16Array(320);
      const roomHeaders = [];
      const headerOffsets = new Uint16Array(320);
      const chests = [];
      const signTexts = new Uint16Array(320);
      const pitsHurtPlayer = [];

      for (let i = 0; i < 320; i++) {
        if (pitsSet.has(i)) pitsHurtPlayer.push(i);

        const roomAddr = rom.get24(0x1f8000 + i * 3);
        offsets[i] = data.length;
        data.push(rom.getByte(roomAddr), rom.getByte(roomAddr + 1));

        let p = roomAddr + 2;
        for (let layer = 0; layer < 3; layer++) {
          const res = decodeRawLayer(p);
          p = res.next;
          for (let k = 0; k < res.objs.length; k++) data.push(res.objs[k]);
          if (layer < 2) {
            if (res.doors && res.doors.length > 0) {
              data.push(0xf0, 0xff);
              for (let k = 0; k < res.doors.length; k++) data.push(res.doors[k]);
            }
          } else {
            data.push(0xf0, 0xff);
            doorOffsets[i] = data.length;
            if (res.doors) {
              for (let k = 0; k < res.doors.length; k++) data.push(res.doors[k]);
            }
          }
          data.push(0xff, 0xff);
        }

        let hp = 0x40000 | rom.getWord(0x4f502 + i * 2);
        if (hp === 0x4ffef) hp = 0x82edc5;
        const hdr = [
          rom.getByte(hp + 0) & 0xfd,
          rom.getByte(hp + 1),
          rom.getByte(hp + 2),
          rom.getByte(hp + 3),
          rom.getByte(hp + 4),
          rom.getByte(hp + 5),
          rom.getByte(hp + 6),
          rom.getByte(hp + 7),
          rom.getByte(hp + 8) & 3,
          rom.getByte(hp + 9),
          rom.getByte(hp + 10),
          rom.getByte(hp + 11),
          rom.getByte(hp + 12),
          rom.getByte(hp + 13),
        ];
        headerOffsets[i] = appendScanBytes(roomHeaders, hdr);
        signTexts[i] = rom.getWord(0x87F61D + i * 2);

        for (const [rm, big, item] of chestsByRoom[i]) {
          chests.push(rm & 0xff, ((rm >> 8) & 0x7f) | (big ? 0x80 : 0), item);
        }
      }

      addU8('kDungeonRoom', data);
      addU16('kDungeonRoomOffs', offsets);
      addU16('kDungeonRoomDoorOffs', doorOffsets);
      addU8('kDungeonRoomHeaders', roomHeaders);
      addU16('kDungeonRoomHeadersOffs', headerOffsets);
      addU8('kDungeonRoomChests', chests);
      addU16('kDungeonRoomTeleMsg', signTexts);
      addU16('kDungeonPitsHurtPlayer', pitsHurtPlayer);

      function addEntranceInfo(set, count, prefix) {
        addU16(prefix + 'rooms', rom.getWords(set === 0 ? 0x82C813 : 0x82DB6E, count));
        addU8(prefix + 'relativeCoords', rom.getBytes(set === 0 ? 0x82C91D : 0x82DB7C, count * 8));
        addU16(prefix + 'scrollX', rom.getWords(set === 0 ? 0x82CD45 : 0x82DBB4, count));
        addU16(prefix + 'scrollY', rom.getWords(set === 0 ? 0x82CE4F : 0x82DBC2, count));
        addU16(prefix + 'playerX', rom.getWords(set === 0 ? 0x82D063 : 0x82DBDE, count));
        addU16(prefix + 'playerY', rom.getWords(set === 0 ? 0x82CF59 : 0x82DBD0, count));
        addU16(prefix + 'cameraX', rom.getWords(set === 0 ? 0x82D277 : 0x82DBFA, count));
        addU16(prefix + 'cameraY', rom.getWords(set === 0 ? 0x82D16D : 0x82DBEC, count));
        addU8(prefix + 'blockset', rom.getBytes(set === 0 ? 0x82D381 : 0x82DC08, count));
        addI8(prefix + 'floor', rom.getBytes(set === 0 ? 0x82D406 : 0x82DC0F, count));
        addI8(prefix + 'palace', rom.getBytes(set === 0 ? 0x82D48B : 0x82DC16, count));
        if (set === 0) {
          addU8(prefix + 'doorwayOrientation', rom.getBytes(0x82D510, count));
        } else {
          addU8(prefix + 'doorwayOrientation', new Uint8Array(count));
        }
        addU8(prefix + 'startingBg', rom.getBytes(set === 0 ? 0x82D595 : 0x82DC1D, count));
        // quadrant1 is masked to 0x22 during extract->compile
        const q1 = rom.getBytes(set === 0 ? 0x82D61a : 0x82DC24, count);
        for (let i = 0; i < count; i++) q1[i] &= 0x22;
        addU8(prefix + 'quadrant1', q1);
        addU8(prefix + 'quadrant2', rom.getBytes(set === 0 ? 0x82D69F : 0x82DC2B, count));
        addU16(prefix + 'doorSettings', rom.getWords(set === 0 ? 0x82D724 : 0x82DC32, count));
        if (set === 1) {
          const ent = new Uint8Array(count);
          for (let i = 0; i < count; i++) ent[i] = rom.getWord(0x82DC40 + i * 2) & 0xff;
          addU8(prefix + 'entrance', ent);
        }
        addU8(prefix + 'musicTrack', rom.getBytes(set === 0 ? 0x82D82E : 0x82DC4E, count));
      }

      addEntranceInfo(0, 133, 'kEntranceData_');
      addEntranceInfo(1, 7, 'kStartingPoint_');

      // Default rooms (8)
      const defData = [];
      const defOffs = new Uint16Array(8);
      for (let i = 0; i < 8; i++) {
        defOffs[i] = defData.length;
        const res = decodeRawLayer(rom.get24(0x84EF2F + i * 3));
        for (let k = 0; k < res.objs.length; k++) defData.push(res.objs[k]);
        defData.push(0xff, 0xff);
      }
      addU8('kDungeonRoomDefault', defData);
      addU16('kDungeonRoomDefaultOffs', defOffs);

      // Overlay rooms (19)
      const ovlData = [];
      const ovlOffs = new Uint16Array(19);
      for (let i = 0; i < 19; i++) {
        ovlOffs[i] = ovlData.length;
        const res = decodeRawLayer(rom.get24(0x84ECC0 + i * 3));
        for (let k = 0; k < res.objs.length; k++) ovlData.push(res.objs[k]);
        ovlData.push(0xff, 0xff);
      }
      addU8('kDungeonRoomOverlay', ovlData);
      addU16('kDungeonRoomOverlayOffs', ovlOffs);

      // Dungeon secrets
      const sec = new Array(640).fill(-1);
      for (let i = 0; i < 320; i++) {
        let ea = 0x810000 | rom.getWord(0x81db69 + i * 2);
        if (rom.getWord(ea) !== 0xffff) {
          const off = sec.length;
          sec[i * 2] = off & 0xff;
          sec[i * 2 + 1] = (off >> 8) & 0xff;
          while (rom.getWord(ea) !== 0xffff) {
            sec.push(rom.getByte(ea), rom.getByte(ea + 1), rom.getByte(ea + 2));
            ea += 3;
          }
          sec.push(0xff, 0xff);
        }
      }
      const emptySecOff = sec.length - 2;
      for (let i = 0; i < 320; i++) {
        if (sec[i * 2] === -1) {
          sec[i * 2] = emptySecOff & 0xff;
          sec[i * 2 + 1] = (emptySecOff >> 8) & 0xff;
        }
      }
      addU8('kDungeonSecrets', sec);

      addU16('kDungAttrsForTile_Offs', rom.getWords(0x8e9000, 21));
      addU8('kDungAttrsForTile', rom.getBytes(0x8e902a, 1024));
      addU16('kMovableBlockDataInit', rom.getWords(0x84f1de, 198));
      addU16('kTorchDataInit', rom.getWords(0x84F36A, 144));
      addU16('kTorchDataJunk', rom.getWords(0x84F48a, 48));
    }

    // 3. print_enemy_damage_data()
    addU8('kEnemyDamageData', decomp(rom, 0x83e800, true).data);

    // 4. print_link_graphics()
    addU8('kLinkGraphics', rom.getBytes(0x108000, 28672));

    // 5. print_dungeon_sprites()
    {
      const offsets = new Uint16Array(320);
      const data = [0, 0xff];
      for (let i = 0; i < 320; i++) {
        let ea = 0x890000 + rom.getWord(0x89D62E + i * 2);
        const sortmode = rom.getByte(ea++);
        if (rom.getByte(ea) === 0xff && sortmode === 0) continue;
        offsets[i] = data.length;
        data.push(sortmode);
        while (rom.getByte(ea) !== 0xff) {
          const y = rom.getByte(ea), x = rom.getByte(ea + 1), type = rom.getByte(ea + 2);
          if (type === 0xe4 && (y === 0xfe || y === 0xfd)) {
            data.push(y, 0, 0xe4);
          } else if (x >= 0xe0) {
            data.push((y & 0x80) | (y & 0x1f), (x & 0x1f) | 0xe0, type);
          } else {
            data.push(y, x, type);
          }
          ea += 3;
        }
        data.push(0xff);
      }
      addU8('kDungeonSprites', data);
      addU16('kDungeonSpriteOffs', offsets);
    }

    // 6. print_map32_to_map16()
    addU8('kMap32ToMap16_0', rom.getBytes(0x838000, 2218 * 6));
    addU8('kMap32ToMap16_1', rom.getBytes(0x83b400, 2218 * 6));
    addU8('kMap32ToMap16_2', rom.getBytes(0x848000, 2218 * 6));
    addU8('kMap32ToMap16_3', rom.getBytes(0x84b400, 2218 * 6));

    // 7. print_images()
    {
      const ptrs = new Uint32Array(223);
      for (let i = 0; i < 223; i++) {
        ptrs[i] = rom.getByte(0x80d13e + i) | (rom.getByte(0x80d05f + i) << 8) | (rom.getByte(0x80cf80 + i) << 16);
      }
      const sprGfx = [];
      for (let i = 0; i < 108; i++) {
        const ptr = ptrs[115 + i];
        if (i < 12) {
          sprGfx.push(rom.getBytes(ptr, 0x600));
        } else {
          const { compLen } = decomp(rom, ptr, false);
          sprGfx.push(rom.getBytes(ptr, compLen));
        }
      }
      addPacked('kSprGfx', sprGfx);

      const bgGfx = [];
      for (let i = 0; i < 115; i++) {
        const ptr = ptrs[i];
        const { compLen } = decomp(rom, ptr, false);
        bgGfx.push(rom.getBytes(ptr, compLen));
      }
      addPacked('kBgGfx', bgGfx);
    }

    // 8. print_misc()
    addU8('kOverworldMapGfx', rom.getBytes(0x18c000, 0x4000));
    addU8('kLightOverworldTilemap', rom.getBytes(0xac727, 4096));
    addU8('kDarkOverworldTilemap', rom.getBytes(0xad727, 1024));
    addU16('kPredefinedTileData', rom.getWords(0x9b52, 6438));
    addU16('kMap16ToMap8', rom.getWords(0x8f8000, 3752 * 4));
    addU8('kGeneratedWishPondItem', rom.getBytes(0x888450, 256));
    addU8('kGeneratedBombosArr', rom.getBytes(0x8890fc, 256));
    addU8('kGeneratedEndSequence15', rom.getBytes(0x8ead25, 256));
    addU8('kEnding_Credits_Text', rom.getBytes(0x8eb178, 1989));
    addU16('kEnding_Credits_Offs', rom.getWords(0x8eb93d, 394));
    addU16('kEnding_MapData', rom.getWords(0x8eb038, 160));
    addU16('kEnding0_Offs', rom.getWords(0x8ec2e1, 17));
    addU8('kEnding0_Data', rom.getBytes(0x8ebf4c, 917));
    addU16('kPalette_DungBgMain', rom.getWords(0x9bd734, 1800));
    addU16('kPalette_MainSpr', rom.getWords(0x9bd218, 120));
    addU16('kPalette_ArmorAndGloves', rom.getWords(0x9bd308, 75));
    addU16('kPalette_Sword', rom.getWords(0x9bd630, 12));
    addU16('kPalette_Shield', rom.getWords(0x9bd648, 12));
    addU16('kPalette_SpriteAux3', rom.getWords(0x9bd39e, 84));
    addU16('kPalette_MiscSprite_Indoors', rom.getWords(0x9bd446, 77));
    addU16('kPalette_SpriteAux1', rom.getWords(0x9bd4e0, 168));
    addU16('kPalette_OverworldBgMain', rom.getWords(0x9be6c8, 210));
    addU16('kPalette_OverworldBgAux12', rom.getWords(0x9be86c, 420));
    addU16('kPalette_OverworldBgAux3', rom.getWords(0x9be604, 98));
    addU16('kPalette_PalaceMapBg', rom.getWords(0x9be544, 96));
    addU16('kPalette_PalaceMapSpr', rom.getWords(0x9bd70a, 21));
    addU16('kHudPalData', rom.getWords(0x9bd660, 64));
    addU16('kOverworldMapPaletteData', rom.getWords(0x8adb27, 256));

    // 9. print_dialogue()
    {
      const usLines = decodeStringsUS(rom);
      const modernLines = usLines.map(modernizeDialogueLine);
      const dictPacked = packArrays(encodeDictionaryUS());
      const usPacked = packArrays(compressStringsUS(usLines));
      const modernPacked = packArrays(compressStringsUS(modernLines));

      const allLangs = [
        packArrays([dictPacked, usPacked]),
        packArrays([dictPacked, modernPacked]),
      ];
      const allFonts = [
        packArrays([rom.getBytes(0x8e8000, 256 * 16), rom.getBytes(0x8ecadf, 99)]),
      ];
      const mappings = [
        packArrays([asciiBytes('us'), new Uint8Array([0, 0, 0])]),
        packArrays([asciiBytes('modern'), new Uint8Array([1, 0, 0])]),
      ];

      addPacked('kDialogue', allLangs);
      addPacked('kDialogueFont', allFonts);
      addPacked('kDialogueMap', mappings);
    }

    // 10. print_dungeon_map()
    {
      const kSizes = [75, 125, 50, 75, 175, 75, 50, 75, 50, 200, 150, 75, 100, 200];
      const r = [], r2 = [];
      for (let i = 0; i < 14; i++) {
        const addr1 = 0xa0000 + rom.getWord(0x8af605 + i * 2);
        const b1 = rom.getBytes(addr1, kSizes[i]);
        let nonzero = 0;
        for (let k = 0; k < b1.length; k++) if (b1[k] !== 0xf) nonzero++;
        r.push(b1);
        const addr2 = 0xa0000 + rom.getWord(0x8afbe4 + i * 2);
        r2.push(rom.getBytes(addr2, nonzero));
      }
      addPacked('kDungMap_FloorLayout', r);
      addPacked('kDungMap_Tiles', r2);
    }

    // 11. print_tilemaps()
    {
      const kSrcs = [0xcdd6d, 0xce7bf, 0xce2a8, 0xce63c, 0xce456, 0xeda9c];
      for (let i = 0; i < kSrcs.length; i++) {
        const s = kSrcs[i];
        let p = s;
        while ((rom.getByte(p) & 0x80) === 0) {
          const isMemset = (rom.getByte(p + 2) & 0x40) !== 0;
          const ln = (((rom.getByte(p + 2) << 8) | rom.getByte(p + 3)) & 0x3fff) + 1;
          p += 4 + (isMemset ? 2 : ln);
        }
        addU8('kBgTilemap_' + i, rom.getBytes(s, p - s + 1));
      }
    }

    // 12. print_overworld()
    {
      const hi = [], lo = [];
      for (let i = 0; i < 160; i++) {
        const addrHi = rom.get24(0x82f94d + i * 3);
        hi.push(rom.getBytes(addrHi, decomp(rom, addrHi, true).compLen));
        const addrLo = rom.get24(0x82fb2d + i * 3);
        lo.push(rom.getBytes(addrLo, decomp(rom, addrLo, true).compLen));
      }
      addPacked('kOverworld_Hibytes_Comp', hi);
      addPacked('kOverworld_Lobytes_Comp', lo);
    }

    // 13. print_overworld_tables()
    {
      const isAreaHead = (i) => i >= 128 || rom.getByte(0x82a5ec + (i & 63)) === (i & 63);
      const areaHeads = [];
      for (let i = 0; i < 160; i++) if (isAreaHead(i)) areaHeads.push(i);

      const isSmallRom = rom.getBytes(0x82f88d, 192);
      const kOverworldMapIsSmall = new Uint8Array(192);
      const kOverworldAuxTileThemeIndexes = new Uint8Array(128);
      const kOverworldBgPalettes = new Uint8Array(136);
      const kOverworld_SignText = new Uint16Array(128);
      const kOwMusicSets = new Uint8Array(256);
      const kOwMusicSets2 = new Uint8Array(96);

      function awrite(arr, area, key, val) {
        arr[key] = val;
        if (area < 128 && !kOverworldMapIsSmall[area]) {
          arr[key + 1] = val;
          arr[key + 8] = val;
          arr[key + 9] = val;
        }
      }

      for (const i of areaHeads) {
        kOverworldMapIsSmall[i] = isSmallRom[i] ? 1 : 0;
        if (i < 128) awrite(kOverworldAuxTileThemeIndexes, i, i, rom.getByte(0x80fc9c + i));
        if (i < 136) awrite(kOverworldBgPalettes, i, i, rom.getByte(0x80fd1c + i));
        if (i < 128) awrite(kOverworld_SignText, i, i, rom.getWord(0x87f51d + i * 2));
        if (i < 64) {
          awrite(kOwMusicSets, i, i, rom.getByte(0x82c303 + i));
          awrite(kOwMusicSets, i, i + 64, rom.getByte(0x82c303 + i + 64));
          awrite(kOwMusicSets, i, i + 128, rom.getByte(0x82c303 + i + 128));
          awrite(kOwMusicSets, i, i + 192, rom.getByte(0x82c303 + i + 192));
        } else if (i < 160) {
          awrite(kOwMusicSets2, i, i - 64, rom.getByte(0x82c403 + i - 64));
        }
      }

      // Bird travel & whirlpools (whirlpools ordered by ascending area head!)
      const travelByArea = new Map();
      for (let t = 0; t < 17; t++) {
        const scr = rom.getWord(0x82eae5 + t * 2);
        if (!travelByArea.has(scr)) travelByArea.set(scr, []);
        travelByArea.get(scr).push({
          t,
          scr,
          loadOffs: rom.getWord(0x82eb07 + t * 2),
          scrollY: rom.getWord(0x82eb29 + t * 2),
          scrollX: rom.getWord(0x82eb4b + t * 2),
          posY: rom.getWord(0x82eb6d + t * 2),
          posX: rom.getWord(0x82eb8f + t * 2),
          camY: rom.getWord(0x82ebb1 + t * 2),
          camX: rom.getWord(0x82ebd3 + t * 2),
          unk1: rom.getInt8(0x82ebf5 + t * 2),
          unk3: rom.getInt8(0x82ec17 + t * 2),
          whirlSrc: t >= 9 ? rom.getWord(0x82ecf8 + (t - 9) * 2) : -1,
        });
      }

      const kBirdTravel_ScreenIndex = new Uint16Array(17);
      const kBirdTravel_Map16LoadSrcOff = new Uint16Array(17);
      const kBirdTravel_ScrollX = new Uint16Array(17);
      const kBirdTravel_ScrollY = new Uint16Array(17);
      const kBirdTravel_LinkXCoord = new Uint16Array(17);
      const kBirdTravel_LinkYCoord = new Uint16Array(17);
      const kBirdTravel_CameraXScroll = new Uint16Array(17);
      const kBirdTravel_CameraYScroll = new Uint16Array(17);
      const kBirdTravel_Unk1 = new Int8Array(17);
      const kBirdTravel_Unk3 = new Int8Array(17);
      const kWhirlpoolAreas = new Uint16Array(8);

      let nextWhirlpoolId = 0;
      for (const area of areaHeads) {
        const list = travelByArea.get(area);
        if (!list) continue;
        for (const item of list) {
          let j;
          if (item.t < 9) {
            j = item.t;
          } else {
            kWhirlpoolAreas[nextWhirlpoolId] = item.whirlSrc;
            j = nextWhirlpoolId + 9;
            nextWhirlpoolId++;
          }
          kBirdTravel_ScreenIndex[j] = area;
          kBirdTravel_Map16LoadSrcOff[j] = item.loadOffs;
          kBirdTravel_ScrollX[j] = item.scrollX;
          kBirdTravel_ScrollY[j] = item.scrollY;
          kBirdTravel_LinkXCoord[j] = item.posX;
          kBirdTravel_LinkYCoord[j] = item.posY;
          kBirdTravel_CameraXScroll[j] = item.camX;
          kBirdTravel_CameraYScroll[j] = item.camY;
          kBirdTravel_Unk1[j] = item.unk1;
          kBirdTravel_Unk3[j] = item.unk3;
        }
      }

      // Overworld entrances (129)
      const kOverworld_Entrance_Area = rom.getWords(0x9bb96f, 129);
      const kOverworld_Entrance_Pos = rom.getWords(0x9bba71, 129);
      const kOverworld_Entrance_Id = rom.getBytes(0x9bbb73, 129);
      for (let i = 0; i < 129; i++) kOverworld_Entrance_Pos[i] &= 0x1ffe;

      // Fall holes (19), sorted by (entrance, pos, area)
      const holes = [];
      for (let i = 0; i < 19; i++) {
        const rawPos = rom.getWord(0x9bb800 + i * 2) + 0x400;
        const x = (rawPos >> 1) & 0x3f;
        const y = (rawPos >> 7) & 0x3f;
        const pos = (x << 1) | (((y - 8) & 0x3f) << 7);
        const area = rom.getWord(0x9bb826 + i * 2);
        const entrance = rom.getByte(0x9bb84c + i);
        holes.push([entrance, pos, area]);
      }
      holes.sort((a, b) => (a[0] - b[0]) || (a[1] - b[1]) || (a[2] - b[2]));
      const kFallHole_Area = new Uint16Array(19);
      const kFallHole_Pos = new Uint16Array(19);
      const kFallHole_Entrances = new Uint8Array(19);
      for (let i = 0; i < 19; i++) {
        kFallHole_Entrances[i] = holes[i][0];
        kFallHole_Pos[i] = holes[i][1];
        kFallHole_Area[i] = holes[i][2];
      }

      // Exits (79) & Special Exits (16)
      const kExitData_ScreenIndex = rom.getBytes(0x82de28, 79);
      const kExitDataRooms = rom.getWords(0x82dd8a, 79);
      const kExitData_Map16LoadSrcOff = rom.getWords(0x82de77, 79);
      const kExitData_ScrollX = rom.getWords(0x82dfb3, 79);
      const kExitData_ScrollY = rom.getWords(0x82df15, 79);
      const kExitData_XCoord = rom.getWords(0x82e0ef, 79);
      const kExitData_YCoord = rom.getWords(0x82e051, 79);
      const kExitData_CameraXScroll = rom.getWords(0x82e22b, 79);
      const kExitData_CameraYScroll = rom.getWords(0x82e18d, 79);
      const kExitData_NormalDoor = rom.getWords(0x82e367, 79);
      const kExitData_FancyDoor = rom.getWords(0x82e405, 79);
      const kExitData_Unk1 = rom.getBytes(0x82e2c9, 79);
      const kExitData_Unk3 = rom.getBytes(0x82e318, 79);

      const kSpExit_Top = new Uint16Array(16);
      const kSpExit_Bottom = new Uint16Array(16);
      const kSpExit_Left = new Uint16Array(16);
      const kSpExit_Right = new Uint16Array(16);
      const kSpExit_Tab4 = new Int16Array(16);
      const kSpExit_Tab5 = new Int16Array(16);
      const kSpExit_Tab6 = new Int16Array(16);
      const kSpExit_Tab7 = new Int16Array(16);
      const kSpExit_LeftEdgeOfMap = new Uint16Array(16);
      const kSpExit_Dir = new Uint8Array(16);
      const kSpExit_SprGfx = new Uint8Array(16);
      const kSpExit_AuxGfx = new Uint8Array(16);
      const kSpExit_PalBg = new Uint8Array(16);
      const kSpExit_PalSpr = new Uint8Array(16);

      for (let i = 0; i < 79; i++) {
        const room = kExitDataRooms[i];
        if (room >= 0x180 && room < 0x190) {
          const j = room - 0x180;
          kSpExit_Dir[j] = (rom.getByte(0x82e801 + j) >> 1) * 2;
          kSpExit_SprGfx[j] = rom.getByte(0x82e811 + j);
          kSpExit_AuxGfx[j] = rom.getByte(0x82e821 + j);
          kSpExit_PalBg[j] = rom.getByte(0x82e831 + j);
          kSpExit_PalSpr[j] = rom.getByte(0x82e841 + j);
          kSpExit_Top[j] = rom.getWord(0x82e6e1 + j * 2);
          kSpExit_Bottom[j] = rom.getWord(0x82e701 + j * 2);
          kSpExit_Left[j] = rom.getWord(0x82e721 + j * 2);
          kSpExit_Right[j] = rom.getWord(0x82e741 + j * 2);
          kSpExit_LeftEdgeOfMap[j] = rom.getWord(0x82e7e1 + j * 2);
          kSpExit_Tab4[j] = rom.getInt16(0x82e761 + j * 2);
          kSpExit_Tab6[j] = rom.getInt16(0x82e781 + j * 2);
          kSpExit_Tab5[j] = rom.getInt16(0x82e7a1 + j * 2);
          kSpExit_Tab7[j] = rom.getInt16(0x82e7c1 + j * 2);
        }
      }

      // Overworld Secrets
      const kOverworldSecrets_Offs = new Int32Array(128).fill(-1);
      const kOverworldSecrets = [];
      for (const i of areaHeads) {
        if (i >= 128) continue;
        let ea = 0x9b0000 | rom.getWord(0x9bc2f9 + i * 2);
        if (rom.getWord(ea) !== 0xffff) {
          awrite(kOverworldSecrets_Offs, i, i, kOverworldSecrets.length);
          while (rom.getWord(ea) !== 0xffff) {
            kOverworldSecrets.push(rom.getByte(ea), rom.getByte(ea + 1), rom.getByte(ea + 2));
            ea += 3;
          }
          kOverworldSecrets.push(0xff, 0xff);
        }
      }
      const emptyOwSec = kOverworldSecrets.length - 2;
      for (let i = 0; i < 128; i++) {
        if (kOverworldSecrets_Offs[i] === -1) kOverworldSecrets_Offs[i] = emptyOwSec;
      }

      // Overworld Sprites
      const kOverworldSpriteOffs = new Uint16Array(144 * 3);
      const kOverworldSprites = [0xff];
      const kOverworldSpriteGfx = new Uint8Array(256);
      const kOverworldSpritePalettes = new Uint8Array(256);

      function doSpriteRange(start, end, baseAddr, spriteStages, infoStage) {
        for (const i of areaHeads) {
          if (i < start || i >= end) continue;
          if (i < 128) {
            const st = i >= 64 ? 3 : infoStage;
            awrite(kOverworldSpriteGfx, i, (i & 63) + infoStage * 64, rom.getByte(0x80fa41 + (i & 63) + st * 64));
            awrite(kOverworldSpritePalettes, i, (i & 63) + infoStage * 64, rom.getByte(0x80fb41 + (i & 63) + st * 64));
          }
          let ea = 0x890000 + rom.getWord(baseAddr + i * 2);
          if (rom.getByte(ea) !== 0xff) {
            const off = kOverworldSprites.length;
            for (const s of spriteStages) kOverworldSpriteOffs[s * 144 + i] = off;
            while (rom.getByte(ea) !== 0xff) {
              kOverworldSprites.push(rom.getByte(ea), rom.getByte(ea + 1), rom.getByte(ea + 2));
              ea += 3;
            }
            kOverworldSprites.push(0xff);
          }
        }
      }
      doSpriteRange(0, 64, 0x89c881, [0], 0);
      doSpriteRange(0, 64, 0x89c901, [1], 1);
      doSpriteRange(0, 64, 0x89ca21, [2], 2);
      doSpriteRange(64, 144, 0x89ca21, [1, 2], 3);

      // Emit in exact OutArrays insertion order
      addU8('kOverworldMapIsSmall', kOverworldMapIsSmall);
      addU8('kOverworldAuxTileThemeIndexes', kOverworldAuxTileThemeIndexes);
      addU8('kOverworldBgPalettes', kOverworldBgPalettes);
      addU16('kOverworld_SignText', kOverworld_SignText);
      addU8('kOwMusicSets', kOwMusicSets);
      addU8('kOwMusicSets2', kOwMusicSets2);
      addU16('kBirdTravel_ScreenIndex', kBirdTravel_ScreenIndex);
      addU16('kBirdTravel_Map16LoadSrcOff', kBirdTravel_Map16LoadSrcOff);
      addU16('kBirdTravel_ScrollX', kBirdTravel_ScrollX);
      addU16('kBirdTravel_ScrollY', kBirdTravel_ScrollY);
      addU16('kBirdTravel_LinkXCoord', kBirdTravel_LinkXCoord);
      addU16('kBirdTravel_LinkYCoord', kBirdTravel_LinkYCoord);
      addU16('kBirdTravel_CameraXScroll', kBirdTravel_CameraXScroll);
      addU16('kBirdTravel_CameraYScroll', kBirdTravel_CameraYScroll);
      addI8('kBirdTravel_Unk1', kBirdTravel_Unk1);
      addI8('kBirdTravel_Unk3', kBirdTravel_Unk3);
      addU16('kWhirlpoolAreas', kWhirlpoolAreas);
      addU16('kOverworld_Entrance_Area', kOverworld_Entrance_Area);
      addU16('kOverworld_Entrance_Pos', kOverworld_Entrance_Pos);
      addU8('kOverworld_Entrance_Id', kOverworld_Entrance_Id);
      addU16('kFallHole_Area', kFallHole_Area);
      addU16('kFallHole_Pos', kFallHole_Pos);
      addU8('kFallHole_Entrances', kFallHole_Entrances);
      addU8('kExitData_ScreenIndex', kExitData_ScreenIndex);
      addU16('kExitDataRooms', kExitDataRooms);
      addU16('kExitData_Map16LoadSrcOff', kExitData_Map16LoadSrcOff);
      addU16('kExitData_ScrollX', kExitData_ScrollX);
      addU16('kExitData_ScrollY', kExitData_ScrollY);
      addU16('kExitData_XCoord', kExitData_XCoord);
      addU16('kExitData_YCoord', kExitData_YCoord);
      addU16('kExitData_CameraXScroll', kExitData_CameraXScroll);
      addU16('kExitData_CameraYScroll', kExitData_CameraYScroll);
      addU16('kExitData_NormalDoor', kExitData_NormalDoor);
      addU16('kExitData_FancyDoor', kExitData_FancyDoor);
      addI8('kExitData_Unk1', kExitData_Unk1);
      addI8('kExitData_Unk3', kExitData_Unk3);
      addU16('kSpExit_Top', kSpExit_Top);
      addU16('kSpExit_Bottom', kSpExit_Bottom);
      addU16('kSpExit_Left', kSpExit_Left);
      addU16('kSpExit_Right', kSpExit_Right);
      addI16('kSpExit_Tab4', kSpExit_Tab4);
      addI16('kSpExit_Tab5', kSpExit_Tab5);
      addI16('kSpExit_Tab6', kSpExit_Tab6);
      addI16('kSpExit_Tab7', kSpExit_Tab7);
      addU16('kSpExit_LeftEdgeOfMap', kSpExit_LeftEdgeOfMap);
      addU8('kSpExit_Dir', kSpExit_Dir);
      addU8('kSpExit_SprGfx', kSpExit_SprGfx);
      addU8('kSpExit_AuxGfx', kSpExit_AuxGfx);
      addU8('kSpExit_PalBg', kSpExit_PalBg);
      addU8('kSpExit_PalSpr', kSpExit_PalSpr);
      addU16('kOverworldSecrets_Offs', kOverworldSecrets_Offs);
      addU8('kOverworldSecrets', kOverworldSecrets);
      addU16('kOverworldSpriteOffs', kOverworldSpriteOffs);
      addU8('kOverworldSprites', kOverworldSprites);
      addU8('kOverworldSpriteGfx', kOverworldSpriteGfx);
      addU8('kOverworldSpritePalettes', kOverworldSpritePalettes);
      addU8('kMap8DataToTileAttr', rom.getBytes(0x8e9459, 512));
      addU8('kSomeTileAttr', rom.getBytes(0x9bf110, 3824));
    }

    // ---- Assemble zelda3_assets.dat ----
    let keySigStr = '';
    for (const a of assetList) keySigStr += a.name + '\0';
    const keySig = asciiBytes(keySigStr);
    const sigHash = sha256(keySig);

    const headerLen = 16 + 32 + 32 + 8 + assetList.length * 4 + keySig.length;
    let totalLen = headerLen;
    for (const a of assetList) {
      while (totalLen & 3) totalLen++;
      totalLen += a.data.length;
    }

    const out = new Uint8Array(totalLen);
    const dv = new DataView(out.buffer);
    out.set(asciiBytes('Zelda3_v0     \n\0'), 0);
    out.set(sigHash, 16);
    // bytes 48..79 are zero
    dv.setUint32(80, assetList.length, true);
    dv.setUint32(84, keySig.length, true);
    for (let i = 0; i < assetList.length; i++) {
      dv.setUint32(88 + i * 4, assetList[i].data.length, true);
    }
    let pos = 88 + assetList.length * 4;
    out.set(keySig, pos);
    pos += keySig.length;

    for (const a of assetList) {
      while (pos & 3) pos++;
      out.set(a.data, pos);
      pos += a.data.length;
    }

    return out;
  }

  global.Zelda3Extractor = { buildAssetsDat };
})(typeof window !== 'undefined' ? window : globalThis);
