// Checks that a game shader is recognised by what it does when an update has changed its bytes.
//
//   node wuwa_shape.cjs <work folder> <dxc.exe> [another dxc.exe]
//
// The game's shaders are not ours to keep, so they are rebuilt from the decompiled sources with every edit of the
// replacement's author turned into nothing. Each is built as it is, with a longer View buffer as an update leaves
// it, and with a second compiler. Other games' shaders from this tree must not be taken for one of them.
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const { spawn, spawnSync } = require('node:child_process');
const { collect, header } = require('../wuwa/shapes.cjs');
const root = path.resolve(__dirname, '../..');
const games = path.join(root, 'src/games'), game = path.join(games, 'wutheringwaves');

const NOTHING = `
#define APPLY_BLOOM(c)
#define CAPTURE_UNTONEMAPPED(c)
#define CAPTURE_UNGRADED(a, b, c) const float3 ungraded = 0
#define APPLY_EXTENDED_TONEMAP(a, b, c)
#define CLAMP_IF_SDR(c)
#define GENERATE_INVERSION(a, b, c)
#define WUWA_PEAK_SCALING 1.f
#define HUD_OPACITY 1.f
#define TEXT_OPACITY 1.f
#define STATUS_TEXT_OPACITY 1.f
#define RENODX_WUWA_HDR_SUN 0.f
#define RENODX_TONE_MAP_TYPE 0.f
namespace wuwa {
float3 ApplyDisplayMap(float3 c, float2 p = 0.f) { return c; }
float3 InvertAndApplyDisplayMap(float3 c, float2 p = 0.f) { return c; }
namespace lut {
float PrepareLinearInput(inout float r, inout float g, inout float b) { return 1.f; }
float NormalizeEncodedInput(inout float r, inout float g, inout float b) { return 1.f; }
void ApplySampleMaxChannel(inout float r, inout float g, inout float b, float s) {}
void ApplyInverseSamplingScale(inout float r, inout float g, inout float b, float s) {}
void PreserveReferenceLightness(inout float r, inout float g, inout float b, float3 c) {}
void ApplyLutStrength(inout float r, inout float g, inout float b, float3 c) {}
}
}
namespace renodx { namespace math { float Max(float a, float b, float c, float d) { return 1.f; } }
namespace tonemap { namespace neutwo { float ComputeMaxChannelScale(float3 c) { return 1.f; } } } }
`;

// Puts back what the replacements dropped: the game's own choice of tone mapper, a line kept as a comment, and the
// output code behind the early return of the LUT builders.
function original(text, role) {
  const flags = role === 'LUT' ? ['cb0_046y', 'cb0_046z', 'cb0_046w'] : ['cb0_107x', 'cb0_107y', 'cb0_107z'];
  return text.replace(/^#include .*$/gm, '#include "nothing.hlsli"')
    .replace(/(WUWA_TM_IS\(|RENODX_WUWA_TM == )([123])\b(\)?)/g, (all, call, flag, close) => call.endsWith('(') ? `(${flags[flag - 1]} != 0)` : `${flags[flag - 1]} != 0` + close)
    .replace(/^\s*\/\/ ((float _\d+ = ).*)\n\s*\2.*$/gm, '$1')
    .replace(/^  SV_Target\.rgb = GenerateLUTOutput\([\s\S]*?return SV_Target;/m, '');
}

async function compile(jobs) {
  const failed = [];
  const next = async () => {
    for (let job; (job = jobs.pop());) {
      const { tool, source, output } = job;
      const code = await new Promise(resolve => {
        let text = '';
        const child = spawn(tool, [source, '-T', 'ps_6_0', '/HV', '2021', '/nologo', '/O3', '/Qstrip_reflect', '-E', 'main', '-Fo', output], { windowsHide: true });
        for (const stream of [child.stdout, child.stderr]) stream.on('data', part => (text += part));
        child.on('close', status => resolve(status === 0 ? '' : text || 'exit ' + status));
      });
      if (code) failed.push([path.basename(source), code.split('\n').find(line => /error/.test(line)) || code.slice(0, 200)]);
    }
  };
  await Promise.all(Array.from({ length: Math.min(4, os.cpus().length) }, next));
  return failed;
}

async function main(work, dxc, second) {
  fs.rmSync(work, { recursive: true, force: true });
  const folders = Object.fromEntries(['source', 'same', 'other'].map(name => [name, path.join(work, name)]));
  for (const folder of Object.values(folders)) fs.mkdirSync(folder, { recursive: true });
  fs.writeFileSync(path.join(work, 'shapes.h'), header(game));
  const exe = path.join(work, 'wuwa_shape.exe');
  const built = spawnSync('cl.exe', ['/nologo', '/std:c++20', '/EHsc', '/O2', '/W3', '/I' + work, '/Fo' + work + '\\', '/Fe' + exe, path.join(__dirname, 'wuwa_shape.cpp')], { encoding: 'utf8' });
  if (built.status !== 0) throw Error((built.stdout || '') + (built.stderr || '') + (built.error?.message || ''));

  // Every known shader under the name of the entry it has to be found as.
  const jobs = [], kept = new Map;
  const nothing = path.join(folders.source, 'nothing.hlsli');
  fs.writeFileSync(nothing, NOTHING);
  for (const shape of collect(game)) {
    if (shape.extended) { console.log('known by its hash alone: ' + shape.version + ' ' + shape.name); continue; }
    const key = JSON.stringify([shape.role, shape.textures, shape.samplers, shape.constants, shape.literals]);
    if (!kept.has(key)) kept.set(key, shape.hash);
    const folder = fs.readdirSync(path.join(game, shape.version)).find(name => fs.existsSync(path.join(game, shape.version, name, shape.name)));
    const source = fs.readFileSync(path.join(game, shape.version, folder, shape.name), 'utf8').replace(/\r\n/g, '\n');
    const text = original(source, shape.role);
    const longer = text.replace(/^(\s*\w+ (View|TranslucentBasePass)_\d+ : packoffset\(c)\d+(\.x\);)/m, (line, before, name, after) => line + `\n  float4 ${name}_added[3] : packoffset(c900.x);`);
    for (const [kind, body, tool] of [['asis', text, dxc], ['update', longer, dxc], ...(second ? [['second', text, second]] : [])]) {
      if (kind === 'update' && longer === text) continue;
      const file = path.join(folders.source, `${shape.hash}-${kind}.hlsl`);
      fs.writeFileSync(file, body);
      jobs.push({ tool, source: file, output: path.join(folders.same, `${kept.get(key)}-${shape.hash}-${kind}.cso`) });
    }
  }
  const total = jobs.length;
  const failed = await compile(jobs);
  for (const [name, reason] of failed) console.log('not built: ' + name + ' ' + reason);

  const others = [];
  for (const other of fs.readdirSync(games).sort()) {
    if (other === 'wutheringwaves') continue;
    const inside = path.join(games, other);
    const sources = fs.statSync(inside).isDirectory() ? fs.readdirSync(inside, { recursive: true }).filter(name => /0x[0-9a-f]{8}\.ps_6_\d\.hlsl$/i.test(name)).sort() : [];
    for (const name of sources.slice(0, 3)) others.push({ tool: dxc, source: path.join(inside, name), output: path.join(folders.other, `${/0x[0-9a-f]{8}/i.exec(name)[0]}-${other}.cso`) });
  }
  const tried = others.length, broken = await compile(others);
  console.log(`${total - failed.length} of ${total} rebuilt, ${tried - broken.length} of ${tried} from other games`);

  const results = ['same', 'other'].map(kind => {
    const run = spawnSync(exe, [folders[kind], kind], { encoding: 'utf8' });
    console.log(`${kind}: ${run.stdout.trim()}${run.stderr ? '\n' + run.stderr.slice(0, 2000) : ''}`);
    return run.status === 0;
  });
  if (failed.length || !results.every(Boolean)) process.exitCode = 1;
}

main(...process.argv.slice(2)).catch(error => { console.error(error.message); process.exitCode = 1; });
