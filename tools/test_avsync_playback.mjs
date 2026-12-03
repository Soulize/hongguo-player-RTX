// Exercise the packaged player's actual video/audio graphs through local CDP.
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
import { connect } from './cdp_client.mjs';

const port = Number(process.argv[2] || 9344);
const output = process.argv[3] || 'build/v1_2_33/rtx_avsync/playback-avsync-check.json';
const c = await connect(port);
const saved = await c.evaluate(`JSON.parse(localStorage.getItem('hgplayer.player.prefs'))`);
const report = { cases: [], passed: false };
const state = () => c.evaluate('window.__hgVsr.state()');
const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
async function waitFor(predicate, message, timeout = 15000) {
  const deadline = Date.now() + timeout;
  do {
    const s = await state();
    if (predicate(s)) return s;
    await delay(150);
  } while (Date.now() < deadline);
  throw new Error(message + ': ' + JSON.stringify(await state()));
}
async function sample(name, setup, predicate) {
  if (setup) await c.evaluate(setup);
  const start = await waitFor(predicate, name + ' did not become active');
  await delay(2500);
  const end = await state();
  assert.equal(end.audioSync.state, 'active', name + ' lost audio compensation');
  assert.equal(end.audioSync.contextState, 'running');
  assert.equal(end.audioSync.error, '');
  assert.equal(end.audioSync.mode, 'fixed-delay');
  if (end.native.historyEpoch === start.native.historyEpoch) {
    assert.equal(end.audioSync.delayAdjustments, start.audioSync.delayAdjustments, name + ' retuned during continuous playback');
    assert.equal(end.audioSync.audioDelayMs, start.audioSync.audioDelayMs, name + ' modulated the delay');
  }
  assert(end.presentedFrames > start.presentedFrames + 5, name + ' stopped presenting');
  assert(end.audioSync.videoDelayMs >= 0 && end.audioSync.videoDelayMs <= 750);
  assert(end.audioSync.audioDelayMs >= 0 && end.audioSync.audioDelayMs <= 750);
  assert.equal(end.native.dlssApiFailed, start.native.dlssApiFailed);
  assert.equal(end.native.xessFgFailures, start.native.xessFgFailures);
  assert.equal(end.native.nvfgFailures, start.native.nvfgFailures);
  report.cases.push({ name, start, end });
  console.log('PASS', name, JSON.stringify(end.audioSync), 'presentedFps', end.presentedFps);
}
try {
  await sample('VSR + DLSSNR + NVFG', `window.__hgVsr.setEnabled(true);window.__hgVsr.setDlssEnabled(true);
    window.__hgVsr.setFrameGenerationParameters({backend:1});window.__hgVsr.setXessFgEnabled(true);true`,
    s => s.effects === 13 && s.audioSync.state === 'active' && s.native.fgBackend === 1);
  await sample('VSR + DLSSNR + XeSS', 'window.__hgVsr.setFrameGenerationParameters({backend:0});true',
    s => s.effects === 13 && s.audioSync.state === 'active' && s.native.fgBackend === 0 && s.native.xessFgInitialized);
  await c.evaluate(`document.querySelector('.stage video').pause();true`);
  const paused = await waitFor(s => s.video?.paused && s.audioSync.state === 'bypass', 'Pause did not bypass delay');
  assert.equal(paused.audioSync.audioDelayMs, 0);
  report.cases.push({ name: 'pause bypass', state: paused.audioSync });
  await c.evaluate(`document.querySelector('.stage video').play()`);
  await sample('VSR + DLSSNR without FG', 'window.__hgVsr.setXessFgEnabled(false);true',
    s => s.effects === 5 && s.audioSync.state === 'active');
  await c.evaluate(`window.__hgVsr.setEnabled(false);window.__hgVsr.setDlssEnabled(false);true`);
  const disabled = await waitFor(s => !s.sdkRenderer && s.audioSync.state === 'bypass', 'Effects-off retained audio compensation');
  assert.equal(disabled.audioSync.audioDelayMs, 0);
  report.cases.push({ name: 'all effects off bypass', state: disabled.audioSync });
  report.passed = true;
} catch (error) {
  report.error = String(error.stack || error);
  console.error(report.error);
  process.exitCode = 1;
} finally {
  await c.evaluate(`window.__hgVsr.setEnabled(${!!saved.rtxVsr});window.__hgVsr.setDlssEnabled(${!!saved.rtxDlss});
    window.__hgVsr.setFrameGenerationParameters(${JSON.stringify({ backend: saved.rtxFgBackend, multiplier: saved.rtxNvFgMultiplier,
      quality: saved.rtxNvFgQuality, sceneDetection: saved.rtxNvFgSceneDetection, xessMultiplier: saved.rtxXessFgMultiplier })});
    window.__hgVsr.setXessFgEnabled(${!!saved.xessFg});true`);
  await fs.writeFile(output, JSON.stringify(report, null, 2));
  c.close();
}
