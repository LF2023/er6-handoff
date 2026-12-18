// Windows USB bench only. No audio, input control, playback or media files.
// node scripts/Test-Mate30Video.cjs [fit|crop|virtual|calculator]
// Only calculator opens an app, on a fresh virtual display with destroy-on-close.
'use strict';
const net = require('node:net');
const { randomUUID } = require('node:crypto');
const { spawn, spawnSync } = require('node:child_process');
const { once } = require('node:events');
const assert = require('node:assert/strict');
const seconds = 10;
const maxBytes = 24 * 1024 * 1024;
const encoder = 'OMX.hisi.video.encoder.avc';
const modes = {
  fit: ['--max-size=1280'],
  crop: ['--crop=1176:1568:0:416', '--max-size=1280'],
  virtual: ['--new-display=960x1280/240'],
  calculator: ['--new-display=960x1280/240'],
};

function run(cmd, args, input) {
  const r = spawnSync(cmd, args, { input, windowsHide: true, timeout: 15000, maxBuffer: maxBytes });
  if (r.error || r.status !== 0) throw new Error(cmd + ' failed: ' + (r.error?.code || r.status));
  return r.stdout;
}
const phone = cmd => run('adb', ['-d', 'shell', cmd]).toString().trim();
function checkPhone() {
  assert.equal(phone('getprop ro.product.model'), 'LIO-AN00', 'Expected a single USB Mate 30 Pro 5G');
  assert.equal(phone('wm size'), 'Physical size: 1176x2400', 'Unexpected phone resolution');
  assert.match(phone('dumpsys power | grep mWakefulness='), /mWakefulness=Awake/);
  assert.match(phone('dumpsys window policy | grep showing='), /^showing=false$/);
  assert.equal(phone('if test -e /data/local/tmp/scrcpy-server.jar; then echo busy; else echo free; fi'), 'free');
  assert.equal(phone('ps -A | grep -i scrcpy || true'), '', 'Existing scrcpy session');
}

function startCalculator(name) {
  const displays = phone('dumpsys display').split('\n').filter(line =>
    line.includes('mBaseDisplayInfo=DisplayInfo{"' + name + '",') &&
    line.includes('real 960 x 1280') && line.includes('type VIRTUAL') &&
    line.includes('owner com.android.shell'));
  assert.equal(displays.length, 1, 'Missing dedicated virtual display');
  const id = displays[0].match(/displayId ([1-9]\d*)\b/)?.[1];
  assert.ok(id, 'Missing secondary display ID');
  const result = phone('am start --display ' + id + ' -n com.huawei.calculator/.Calculator');
  assert.ok(!/Error|Exception|Warning/.test(result), 'Unable to open calculator on the test display');
  return id;
}

async function capture(mode) {
  const pipe = '\\\\.\\pipe\\er6-' + randomUUID();
  const name = 'er6-' + randomUUID().slice(0,8);
  const extra = mode === 'calculator' ? ['--vd-name=' + name] : [];
  const server = net.createServer();
  server.listen(pipe);
  await once(server, 'listening');
  let socket, bytes = 0, failed = false, warnings = 0, forcedServerStop = false;
  const chunks = [];
  server.once('connection', c => {
    socket = c;
    server.close();
    c.on('error', () => { failed = true; });
    c.on('data', buf => {
      bytes += buf.length;
      if (bytes <= maxBytes) chunks.push(buf);
      else { failed = true; c.destroy(); }
    });
  });
  const child = spawn('scrcpy', ['-d', '--no-control', '--no-audio', '--no-power-on',
    '--no-clipboard-autosync', '--no-window', '--no-playback', '--no-downsize-on-error',
    '--video-codec=h264', '--video-encoder=' + encoder, '--max-fps=30', '--video-bit-rate=4M',
    '--record-format=mkv', '--record=' + pipe, '--time-limit=' + seconds, ...modes[mode], ...extra],
    { windowsHide: true, timeout: 25000, stdio: ['ignore', 'pipe', 'pipe'] });
  for (const stream of [child.stdout, child.stderr]) stream.on('data', buf => {
    warnings += (buf.toString().match(/WARN:/g) || []).length;
    if (buf.includes('Killing the server')) forcedServerStop = true;
  });
  try {
    const closed = once(child, 'close');
    let appError;
    if (mode === 'calculator') {
      try {
        await new Promise(resolve => setTimeout(resolve, 3500));
        const id = startCalculator(name);
        await new Promise(resolve => setTimeout(resolve, 1500));
        const section = phone('dumpsys activity activities').split(/(?=Display #\d+)/)
          .find(s => s.match(/^Display #(\d+)/)?.[1] === id);
        assert.ok(section?.includes('com.huawei.calculator/.Calculator'), 'App on secondary display unconfirmed');
      } catch (err) { appError = err; }
    }
    const [exit] = await closed;
    if (appError) throw appError;
    if (socket && !socket.readableEnded) {
      socket.setTimeout(2000, () => socket.destroy(new Error('Pipe timeout')));
      await once(socket, 'end');
    }
    assert.ok(exit === 0 && !failed && bytes, 'scrcpy capture failed, exit=' + exit);
    return { mkv: Buffer.concat(chunks), warnings, forcedServerStop };
  } finally {
    socket?.destroy();
    if (server.listening) server.close();
  }
}

function analyze(mkv) {
  const probe = JSON.parse(run('ffprobe', ['-v','error','-select_streams','v:0',
    '-show_entries','stream=codec_name,width,height,profile,level:packet=pts_time,size',
    '-of','json','-i','pipe:0'], mkv));
  const [video] = probe.streams;
  const packets = probe.packets;
  assert.equal(video.codec_name, 'h264');
  const raw = run('ffmpeg', ['-v','error','-xerror','-i','pipe:0','-map','0:v:0','-c','copy',
    '-bsf:v','h264_mp4toannexb','-f','h264','pipe:1'], mkv);
  const nals = new Set();
  for (let i = 0; i + 3 < raw.length; ++i) {
    if (raw[i] === 0 && raw[i+1] === 0 && raw[i+2] === 1) nals.add(raw[i+3] & 31);
  }
  assert.ok([7,8,5].every(n => nals.has(n)), 'Missing SPS, PPS or IDR');
  // Downsample in memory. Count visible contrast and changes, never emit pixel data.
  const pixels = run('ffmpeg', ['-v','error','-xerror','-f','h264','-i','pipe:0',
    '-vf','scale=32:40:flags=area,format=gray','-fps_mode','passthrough','-f','rawvideo','pipe:1'], raw);
  const stride = 32*40, frames = pixels.length / stride;
  assert.ok(frames > 0 && frames === packets.length, 'Incomplete decode');
  let contrastFrames = 0, changedFrames = 0;
  for (let pos = 0; pos < pixels.length; pos += stride) {
    const tile = pixels.subarray(pos, pos + stride);
    if (Math.max(...tile) - Math.min(...tile) >= 20) contrastFrames++;
    if (pos && tile.some((v, i) => Math.abs(v - pixels[pos-stride+i]) >= 12)) changedFrames++;
  }
  return { ...video, frames, contrastFrames, changedFrames,
    annexBBytes: raw.length, framesPerTestSecond: frames / seconds,
    firstToLastPtsMs: Math.round((packets.at(-1).pts_time - packets[0].pts_time) * 1000) };
}

async function main() {
  const mode = process.argv[2] || 'fit';
  assert.ok(process.platform === 'win32' && Object.hasOwn(modes, mode), 'Windows: fit | crop | virtual | calculator');
  for (const tool of ['ffmpeg','ffprobe']) run(tool, ['-version']);
  run('scrcpy', ['--version']);
  checkPhone();
  if (mode === 'calculator') {
    assert.ok(!phone('dumpsys activity activities | grep com.huawei.calculator/.Calculator || true'), 'Calculator task already exists');
  }
  const start = new Date().toISOString();
  try {
    const { mkv, warnings, forcedServerStop } = await capture(mode);
    const result = analyze(mkv);
    console.log(JSON.stringify({ start, model: 'LIO-AN00', mode, seconds, encoder, warnings, forcedServerStop, ...result }));
    assert.equal(result.width, mode === 'fit' ? 624 : 960);
    assert.equal(result.height, 1280);
    assert.ok(result.contrastFrames > 0, 'No visible detail detected');
    if (mode === 'calculator') assert.ok(result.changedFrames > 0, 'No app transition detected');
  } finally {
    await new Promise(resolve => setTimeout(resolve, 800));
    const clean = phone('if test -e /data/local/tmp/scrcpy-server.jar; then echo busy; else echo free; fi') === 'free'
      && phone('ps -A | grep -i scrcpy || true') === '';
    assert.ok(clean, 'Check temporary scrcpy service cleanup');
    if (mode === 'calculator') {
      assert.ok(!phone('dumpsys display | grep -F "mBaseDisplayInfo=DisplayInfo{\\"er6-" || true'), 'Test display still present');
      assert.ok(!phone('dumpsys activity activities | grep com.huawei.calculator/.Calculator || true'), 'Calculator activity still present');
    }
    console.log('USB service cleanup verified');
  }
}
main().catch(e => { console.error(e.message); process.exitCode = 1; });
