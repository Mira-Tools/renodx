// Runs the built Wuthering Waves add-on inside ReShade in a small DirectX program and compares what is presented.
//
//   node wuwa_smoke.cjs <work folder> <ReShade dll> <renodx-wutheringwaves.addon64> <dxc.exe> <folder "same" of wuwa_shape.cjs> [card]
//
// Needs cl.exe on the path. The program draws on a desktop of its own, on the software adapter; with `card` on the
// graphics card. DirectX 11 always takes the card, because ReShade stays out of a software device there.
const fs = require('node:fs');
const path = require('node:path');
const { spawn, spawnSync } = require('node:child_process');
const root = path.resolve(__dirname, '../..');
const INTERPOLANTS = ['float2 a : TEXCOORD0', 'float2 b : TEXCOORD3', 'float4 c : TEXCOORD1', 'float4 d : TEXCOORD2', 'float2 e : TEXCOORD4'];
const vertex = (outputs, extra = '', set = '') => `void main(uint id : SV_VertexID, ${outputs.map(name => 'out noperspective ' + name).join(', ')}, out noperspective float4 position : SV_Position${extra}) {
  float2 uv = float2((id << 1) & 2, id & 2);
  ${outputs.map(name => name.split(' ')[1] + ' = ' + (name.startsWith('float2') ? 'uv' : 'uv.xyxy') + ';').join(' ')} ${set}
  position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}`;

function command(file, args, options) {
  const run = spawnSync(file, args, { encoding: 'utf8', windowsHide: true, ...options });
  if (run.status !== 0) throw Error(path.basename(file) + ': ' + (run.error?.message || (run.stdout + run.stderr).slice(-3000)));
  return run.stdout;
}

async function main(work, reshade, addon, dxc, known, card) {
  fs.rmSync(work, { recursive: true, force: true });
  fs.mkdirSync(work, { recursive: true });
  const compile = (name, args) => command('cl.exe', ['/nologo', '/std:c++20', '/EHsc', '/O2', '/W3', '/Fo' + work + '\\', path.join(__dirname, name), ...args]);
  compile('wuwa_smoke.cpp', ['/Fe' + path.join(work, 'wuwa_smoke.exe'), 'd3d11.lib', 'd3d12.lib', 'dxgi.lib', 'd3dcompiler.lib', 'user32.lib']);
  compile('wuwa_companion.cpp', ['/LD', '/I' + path.join(root, 'external/reshade/include'), '/Fe' + path.join(work, 'wwmi_dx12.addon64'), 'user32.lib', 'kernel32.lib']);

  // Shaders of the game as an update would leave them, and a final pass that reads a constant nobody knows.
  const updated = path.join(work, 'updated'), unknown = path.join(work, 'unknown'), source = path.join(work, 'source.hlsl');
  const build = (text, profile, output) => { fs.writeFileSync(source, text); command(dxc, [source, '-T', profile, '/HV', '2021', '/nologo', '-E', 'main', '-Fo', output]); };
  fs.mkdirSync(updated);
  build(vertex(INTERPOLANTS), 'vs_6_0', path.join(updated, 'vs_output.cso'));
  build(vertex(INTERPOLANTS.slice(0, 1), ', out nointerpolation uint slice : SV_RenderTargetArrayIndex', 'slice = 0;'), 'vs_6_0', path.join(updated, 'vs_table.cso'));
  fs.cpSync(updated, unknown, { recursive: true });
  const pick = pattern => path.join(known, fs.readdirSync(known).find(name => pattern.test(name)));
  for (const folder of [updated, unknown]) fs.copyFileSync(pick(/^0x3338FA89-.*-asis/), path.join(folder, 'table_.cso'));
  fs.copyFileSync(pick(/^0x79E3A78A-0x79E3A78A-update/), path.join(updated, 'output_.cso'));
  const sources = path.join(known, '../source'), changed = fs.readFileSync(path.join(sources, '0x79E3A78A-asis.hlsl'), 'utf8').replace(/cb0_093z : packoffset\(c093\.z\)/, 'cb0_093z : packoffset(c094.z)');
  fs.copyFileSync(path.join(sources, 'nothing.hlsli'), path.join(work, 'nothing.hlsli'));
  build(changed, 'ps_6_0', path.join(unknown, 'output_.cso'));

  // A folder is one installation: the program, ReShade, the add-ons and what they wrote down.
  const install = (name, addons) => {
    const folder = path.join(work, name);
    fs.mkdirSync(folder);
    fs.copyFileSync(path.join(work, 'wuwa_smoke.exe'), path.join(folder, 'wuwa_smoke.exe'));
    if (addons) {
      fs.copyFileSync(reshade, path.join(folder, 'ReShade64.dll'));
      fs.writeFileSync(path.join(folder, 'ReShade.ini'), '[OVERLAY]\nTutorialProgress=4\n[GENERAL]\nCheckForUpdates=0\n[INPUT]\nInputProcessing=0\n');
      for (const file of addons) fs.copyFileSync(file, path.join(folder, path.basename(file)));
    }
    return folder;
  };
  const run = (folder, api, shaders) => new Promise((resolve, reject) => {
    const picture = path.join(folder, 'picture.bin');
    fs.rmSync(picture, { force: true });
    const child = spawn(path.join(folder, 'wuwa_smoke.exe'), [api, card || api === 'dx11' ? 'card' : 'software', fs.existsSync(path.join(folder, 'ReShade64.dll')) ? path.join(folder, 'ReShade64.dll') : '-', picture, ...(shaders ? [shaders] : [])], { cwd: folder, windowsHide: true, timeout: 180000 });
    let text = '';
    for (const stream of [child.stdout, child.stderr]) stream.on('data', part => (text += part));
    child.on('close', code => {
      const read = name => { try { return fs.readFileSync(path.join(folder, name), 'utf8'); } catch { return ''; } };
      const log = read('ReShade.log');
      fs.writeFileSync(path.join(folder, `ReShade-${fs.readdirSync(folder).length}.log`), log);
      if (code !== 0 || !fs.existsSync(picture)) return reject(Error(`${path.basename(folder)} ${api}: exit ${code}\n${text}\n${log.split('\n').slice(-25).join('\n')}`));
      const bytes = fs.readFileSync(picture), [format, width, , row] = new Uint32Array(bytes.buffer, bytes.byteOffset, 4);
      const pixel = (x, y) => bytes.subarray(16 + y * row + x * row / width, 16 + y * row + (x + 1) * row / width).toString('hex');
      resolve({ bytes, format, pixel, log, state: /^State=(\d)/m.exec(read('ReShade.ini'))?.[1] });
    });
  });

  const results = [];
  const check = (name, passed, detail = '') => { results.push(passed); console.log(`${passed ? 'ok    ' : 'FAILED'} ${name}${detail && ' (' + detail + ')'}`); };
  const said = (result, text) => result.log.includes('Mira HDR: ') && result.log.includes(text);
  // A desktop nobody sees has no display to ask for its brightness.
  const broken = result => result.log.split(/\r?\n/).filter(line => /\| ERROR \|/.test(line) && !line.includes('containing output')).map(line => ', ' + line).join('');
  const bare = install('bare'), plain = install('plain', []), alone = install('alone', [addon]), beside = install('beside', [addon, path.join(work, 'wwmi_dx12.addon64')]), old = install('dx11', [addon]);

  const chains = [
    async () => {
      const without = { dx12: await run(bare, 'dx12'), dx11: await run(bare, 'dx11') };
      const with12 = await run(plain, 'dx12'), with11 = await run(plain, 'dx11');
      check('ReShade alone leaves both pictures as they are', with12.bytes.equals(without.dx12.bytes) && with11.bytes.equals(without.dx11.bytes));
      return without;
    },
    async () => {
      const nothing = await run(alone, 'dx12'), seen = await run(alone, 'dx12', updated), active = await run(alone, 'dx12', updated), again = await run(alone, 'dx12'), foreign = await run(alone, 'dx12', unknown), after = await run(alone, 'dx12', unknown);
      return { nothing, seen, active, again, foreign, after };
    },
    async () => {
      await run(beside, 'dx12', updated);
      return run(beside, 'dx12', updated);
    },
    async () => {
      const watching = await run(old, 'dx11');
      // As if DirectX 12 had been used before.
      const file = path.join(old, 'ReShade.ini');
      fs.writeFileSync(file, fs.readFileSync(file, 'utf8').replace(/^State=0/m, 'State=1'));
      return { watching, active: await run(old, 'dx11') };
    }
  ];
  const [without, own, shared, eleven] = await Promise.all(chains.map(chain => chain()));

  check('DirectX 12, no known shader: the picture is bit for bit the same', own.nothing.bytes.equals(without.dx12.bytes) && own.nothing.state === '0' && said(own.nothing, 'the picture stays as it is'), 'state ' + own.nothing.state);
  check('DirectX 12, known shaders seen for the first time: still the same, HDR from the next start', own.seen.bytes.equals(without.dx12.bytes) && own.seen.state === '1' && said(own.seen, 'under a new name') && said(own.seen, 'next start'), 'state ' + own.seen.state);
  check('DirectX 12, next start: HDR10, the renamed shader is replaced', own.active.format === 24 && !own.active.bytes.equals(without.dx12.bytes) && said(own.active, 'under a new name') && /Replacing pipeline for/.test(own.active.log) && !broken(own.active), 'format ' + own.active.format + broken(own.active));
  check('DirectX 12, a start without a known shader keeps the answer', own.again.state === '1');
  check('DirectX 12, an unknown final pass is drawn: reported, and off from the next start', own.foreign.state === '2' && said(own.foreign, 'looks like a final pass') && said(own.foreign, 'draws a final pass that is not known') && said(own.foreign, 'no known final pass was drawn'), 'state ' + own.foreign.state);
  check('DirectX 12, that next start: the picture is bit for bit the same', own.after.bytes.equals(without.dx12.bytes) && own.after.state === '2');
  check('Beside wwmi-dx12: scRGB, and white drawn at present equals the game\'s white', shared.format === 10 && said(shared, 'next to wwmi-dx12') && shared.pixel(176, 80) === shared.pixel(80, 80) && !broken(shared), `format ${shared.format}, ${shared.pixel(176, 80)} and ${shared.pixel(80, 80)}` + broken(shared));
  check('DirectX 11: the picture is bit for bit the same', eleven.watching.bytes.equals(without.dx11.bytes) && eleven.watching.state === '0' && said(eleven.watching, 'only the DirectX 12 shaders'));
  check('DirectX 11 after HDR was found to work on DirectX 12: the same', eleven.active.bytes.equals(without.dx11.bytes) && said(eleven.active, 'HDR on'), 'format ' + eleven.active.format);
  if (!results.every(Boolean)) process.exitCode = 1;
}

main(...process.argv.slice(2)).catch(error => { console.error(error.message); process.exitCode = 1; });
