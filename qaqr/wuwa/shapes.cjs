// Describes every replaced shader of the Wuthering Waves add-on by what it reads, for shape.hpp to compare
// the game's own shaders with. A game update that only grows a uniform buffer changes the bytes of every
// shader declaring it, so the hash in the file name stops matching while the code stays the same.
//
// All of it is in the text of the decompiled sources. A buffer without a known layout is declared with exactly the
// constants the game's shader reads (cb0_037y), whatever the replacement still does with them. One with a known
// layout (View_2176) is declared whole, and what the body mentions counts.
const fs = require('node:fs');
const path = require('node:path');
const ROLES = { lutbuilder: 'LUT', output: 'OUTPUT', ui: 'UI' };
const WIDTH = { float: 1, int: 1, uint: 1, bool: 1 };
// Too common to tell two shaders apart, and the first ones a compiler folds away.
const PLAIN = new Set([0, 1, 2, 0.5]);
const bits = value => { const view = new DataView(new ArrayBuffer(4)); view.setFloat32(0, value); return view.getUint32(0); };

function describe(text) {
  text = text.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/.*$/gm, '').replace(/^\s*#.*$/gm, '');
  const textures = new Set, samplers = new Set, constants = new Set, literals = new Set, whole = new Map;
  for (const [, slot] of text.matchAll(/^Texture\w+<[^>]*>\s+\w+\s*:\s*register\(t(\d+)\)/gm)) textures.add(+slot);
  for (const [, slot] of text.matchAll(/^Sampler\w*\s+\w+\s*:\s*register\(s(\d+)\)/gm)) samplers.add(+slot);
  const buffers = [...text.matchAll(/^cbuffer\s+\w+\s*:\s*register\(b(\d+)\)\s*\{([\s\S]*?)^\}/gm)];
  const start = text.search(/^(?:float\d?|void)\s+main\s*\(/m);
  if (start < 0) return null;
  const body = text.slice(start);
  for (const [, buffer, members] of buffers) {
    for (const [, type, columns, name, arrays, row, component] of members.matchAll(/^\s*(float|int|uint|bool)(\d?)\s+([$\w]+)((?:\[\d+\])*)\s*:\s*packoffset\(c(\d+)\.([xyzw])\)/gm)) {
      if (/^cb\d+_\d+[xyzw]$/.test(name)) constants.add(buffer * 65536 + row * 4 + 'xyzw'.indexOf(component));
      else whole.set(name, { buffer: +buffer, row: +row, component: 'xyzw'.indexOf(component), columns: +columns || WIDTH[type], sizes: [...arrays.matchAll(/\d+/g)].map(Number) });
    }
  }
  for (const use of body.matchAll(/([$\w]+)((?:\[[^\]]*\])*)(?:\.([xyzw]+))?/g)) {
    const member = whole.get(use[1]);
    if (!member) continue;
    const indexes = [...use[2].matchAll(/\[([^\]]*)\]/g)].map(match => match[1].trim());
    // Where the row is computed by the shader, every row of the array counts as read.
    let rows = [0];
    member.sizes.forEach((size, level) => {
      const index = indexes[level], picked = /^\d+$/.test(index ?? '') ? [+index] : Array.from({ length: size }, (_, at) => at);
      rows = rows.flatMap(base => picked.map(at => base * size + at));
    });
    const columns = use[3] ? [...use[3]].map(letter => 'xyzw'.indexOf(letter)) : Array.from({ length: member.columns }, (_, at) => at);
    for (const row of rows) for (const column of columns) constants.add(member.buffer * 65536 + (member.row + row) * 4 + member.component + column);
  }
  for (const [, number] of body.matchAll(/(?<![\w.])(\d+\.\d+(?:e[+-]?\d+)?)f\b/gi)) if (!PLAIN.has(+number)) literals.add(bits(+number));
  // The decompiler numbers its variables. Named ones came with code the game's shader does not have, which matters
  // where the body tells what is read.
  const extended = whole.size > 0 && /\b(?:float|bool|int|uint)[234]?\s+(?!SV_)[A-Za-z]\w*\s*=/.test(body);
  const sorted = set => [...set].sort((a, b) => a - b);
  return { textures: sorted(textures), samplers: sorted(samplers), buffers: buffers.map(([, slot]) => +slot), constants: sorted(constants), literals: sorted(literals), extended };
}

// The newest version of a shader first, so that it wins between equals.
function collect(directory) {
  const shapes = [];
  const newest = (a, b) => b.localeCompare(a, undefined, { numeric: true });
  for (const version of fs.readdirSync(directory).filter(name => /^\d+_\d+$/.test(name)).sort(newest)) {
    for (const folder of fs.readdirSync(path.join(directory, version)).sort()) {
      const inside = path.join(directory, version, folder);
      if (!fs.statSync(inside).isDirectory()) continue;
      for (const name of fs.readdirSync(inside).sort()) {
        const hash = /(0x[0-9A-Fa-f]{8})\.ps_\d_\d\.hlsl$/.exec(name)?.[1];
        const shape = hash && describe(fs.readFileSync(path.join(inside, name), 'utf8'));
        if (shape) shapes.push({ hash, version, name, role: /^video/.test(name) ? 'EFFECT' : ROLES[folder] || 'EFFECT', ...shape });
      }
    }
  }
  return shapes;
}

const mask = slots => slots.reduce((all, slot) => (all | 1 << slot) >>> 0, 0);

// The table shape.hpp compares with. Versions of a shader that read the same share one entry, the newest.
function header(directory) {
  const words = [], entries = [], names = [], seen = new Set;
  const keep = list => { const at = words.length; words.push(...list); return `{WORDS + ${at}, ${list.length}}`; };
  for (const { hash, version, name, role, textures, samplers, buffers, constants, literals, extended } of collect(directory)) {
    names.push(`    {${hash}u, Role::${role}},`);
    if (extended) continue;
    const key = JSON.stringify([role, textures, samplers, buffers, constants, literals]);
    if (seen.has(key)) continue;
    seen.add(key);
    entries.push(`    {${hash}u, Role::${role}, {${mask(textures)}u, ${mask(samplers)}u, ${mask(buffers)}u}, ${keep(constants)}, ${keep(literals)}},  // ${version} ${name}`);
  }
  const rows = [];
  for (let at = 0; at < words.length; at += 16) rows.push('    ' + words.slice(at, at + 16).join(', ') + ',');
  return `// Written by qaqr/wuwa/shapes.cjs from the sources of the replacements.\n#pragma once\n#include "${path.join(__dirname, 'shape.hpp').replaceAll('\\', '/')}"\nnamespace mira::wuwa {\ninline constexpr uint32_t WORDS[] = {\n${rows.join('\n')}\n};\ninline constexpr Named NAMES[] = {\n${names.join('\n')}\n};\ninline constexpr Known KNOWN[] = {\n${entries.join('\n')}\n};\n}\n`;
}

module.exports = { describe, collect, header };
