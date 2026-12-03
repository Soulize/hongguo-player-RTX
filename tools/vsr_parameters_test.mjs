// Parameter controls exercised in a DOM stub; does not launch hongguo or the SDK.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';

class Observer { observe() {} disconnect() {} }
const document = {
  hidden: false, documentElement: {},
  querySelectorAll: () => [], querySelector: () => null,
  addEventListener() {}, removeEventListener() {},
};
const window = { addEventListener() {}, removeEventListener() {} };
const requests = [];
const context = vm.createContext({
  document, window, performance, AbortController, setTimeout, clearTimeout,
  setInterval: () => 0, clearInterval() {}, ResizeObserver: Observer, MutationObserver: Observer,
  async fetch(url, request) {
    requests.push({ url, body: request.body });
    const controls = new URLSearchParams(request.body);
    return { ok: true, async json() { return {
      backend: 'host-shared-buffer', enabled: controls.get('enabled') === '1', nvidiaFound: false,
      sdkParameters: { qualityLevel: Number(controls.get('qualityLevel')), modelStrength: Number(controls.get('modelStrength')) },
    }; } };
  },
});
const boot = fs.readFileSync(new URL('../patches/vsr-boot.js', import.meta.url), 'utf8');
vm.runInContext(boot, context);
const api = window.__hgVsr;
const extraControls = '&dlssLocalToneStrength=1&dlssLocalStructureStrength=1&dlssSkinStructureStrength=' + Math.fround(.3) +
  '&dlssUseAutoMask=1&dlssUiCorrection=0&dlssUseMotion=1&motionSource=1&xessFgEnabled=1' +
  '&fgBackend=0&nvfgMultiplier=2&nvfgQuality=0&nvfgSceneDetection=1&xessFgMultiplier=2&nrMaxHeight=1080&nrReuseLevel=0';
const dlssDefaults = '&dlssEnabled=1&dlssIntensity=1&dlssPreset=1&dlssStyle=1&pipelineOrder=3' + extraControls;
const hdrOff = '&hdrEnabled=0&hdrContrast=125&hdrSaturation=75&hdrMiddleGray=44&hdrPeakNits=1000' + dlssDefaults;
async function synchronized(count) {
  for (let i = 0; i < 100; i++) {
    if (requests.length >= count && api.state().nativeConnected) return;
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.fail('Parameter synchronization did not complete');
}
try {
  const prefs = { rtxVsr: true };
  assert.equal(api.bindPrefs(prefs), prefs);
  await synchronized(1);
  assert.equal(prefs.rtxVsrQualityLevel, 19);
  assert.equal(prefs.rtxVsrModelStrength, 1);
  assert.equal(prefs.rtxDlss, true);
  assert.equal(prefs.xessFg, true);
  assert.deepEqual({ ...api.state().dlssParameters }, { intensity: 1, preset: 1, style: 1,
    localToneStrength: 1, localStructureStrength: 1, skinStructureStrength: .3,
    useAutoMask: 1, uiCorrection: 0, useMotion: 1 });
  assert.equal(requests[0].body, 'enabled=1&qualityLevel=19&modelStrength=1' + hdrOff);
  assert.equal(api.setParameters({ qualityLevel: '18', modelStrength: '0.7' }), true);
  await synchronized(2);
  assert.equal(prefs.rtxVsrQualityLevel, 18);
  assert.equal(prefs.rtxVsrModelStrength, 0.7);
  assert.equal(requests[1].body, `enabled=1&qualityLevel=18&modelStrength=${Math.fround(0.7)}` + hdrOff);
  for (const invalid of [
    { qualityLevel: '' }, { qualityLevel: -1 }, { qualityLevel: 1.5 },
    { qualityLevel: 0x100000000 }, { qualityLevel: null },
    { qualityLevel: 19, modelStrength: '' }, { modelStrength: Infinity },
    { modelStrength: NaN }, { modelStrength: -0.1 }, { modelStrength: 1.1 },
  ]) assert.equal(api.setParameters(invalid), false);
  assert.equal(prefs.rtxVsrQualityLevel, 18);
  assert.equal(prefs.rtxVsrModelStrength, 0.7);
  assert.equal(requests.length, 2);
  assert.equal(api.setEnabled(false), false);
  await synchronized(3);
  assert.equal(requests[2].body, `enabled=0&qualityLevel=18&modelStrength=${Math.fround(0.7)}` + hdrOff);
  // Reloading the saved preference object preserves both settings and its identity.
  assert.equal(api.bindPrefs(prefs), prefs);
  assert.equal(api.state().parameters.qualityLevel, 18);
  assert.equal(api.state().parameters.modelStrength, 0.7);
  assert.equal(api.setParameters({ qualityLevel: 19, modelStrength: 1e-50 }), true);
  await synchronized(4);
  assert.equal(requests[3].body, 'enabled=0&qualityLevel=19&modelStrength=0' + hdrOff);
  assert.equal(prefs.rtxHdr, false);
  assert.deepEqual({ ...api.state().hdrParameters }, { contrast: 125, saturation: 75, middleGray: 44, peakNits: 1000 });
  assert.equal(api.setHdrEnabled(true), true);
  assert.equal(api.setHdrParameters({ contrast: '123', saturation: 44, middleGray: '70', peakNits: 1200 }), true);
  assert.equal(api.setHdrParameters({ contrast: 10, middleGray: 9 }), false);
  assert.equal(api.setHdrParameters({ peakNits: '' }), false);
  assert.equal(api.setHdrParameters({ saturation: 19.2 }), false);
  await synchronized(5);
  assert.equal(requests[4].body,
    'enabled=0&qualityLevel=19&modelStrength=0&hdrEnabled=0&hdrContrast=123&hdrSaturation=44&hdrMiddleGray=70&hdrPeakNits=1200' + dlssDefaults);
  assert.equal(prefs.rtxHdr, true);
  assert.equal(prefs.rtxHdrContrast, 123);
  assert.equal(prefs.rtxPipelineOrder, 3);
  assert.equal(api.setDlssEnabled(true), true);
  assert.equal(api.setDlssParameters({ intensity: '0.7', preset: '2', style: 1 }), true);
  assert.equal(api.setPipelineOrder('1'), true);
  for (const removed of [2,4,5,6,7]) assert.equal(api.setPipelineOrder(removed), false);
  assert.equal(api.setDlssParameters({ intensity: 3 }), false);
  assert.equal(api.setDlssParameters({ preset: 3 }), false);
  await synchronized(6);
  assert.equal(prefs.rtxPipelineOrder, 1);
  assert.match(requests.at(-1).body, /&dlssEnabled=1&dlssIntensity=.*&dlssPreset=2&dlssStyle=1&pipelineOrder=1&/);
  assert.equal(prefs.rtxDlssUseMotion, 1);
  assert.equal(prefs.rtxMotionSource, 1);
  assert.equal(api.setDlssParameters({ localToneStrength: .7, localStructureStrength: 1.4,
    skinStructureStrength: .3, useAutoMask: 1, uiCorrection: 1, useMotion: 1, preset: 0 }), true);
  assert.equal(api.setDlssParameters({ useMotion: 2, localToneStrength: 1 }), false);
  assert.equal(api.setDlssParameters({ localToneStrength: NaN }), false);
  assert.equal(api.setMotionSource(2), false);
  assert.equal(api.setMotionSource('0'), true);
  assert.equal(api.setXessFgEnabled(true), true);
  await synchronized(7);
  const expanded = new URLSearchParams(requests.at(-1).body);
  assert.equal(expanded.get('dlssPreset'), '0');
  assert.equal(Number(expanded.get('dlssLocalToneStrength')), Math.fround(.7));
  assert.equal(expanded.get('dlssUseAutoMask'), '1');
  assert.equal(expanded.get('dlssUiCorrection'), '1');
  assert.equal(expanded.get('dlssUseMotion'), '1');
  assert.equal(expanded.get('motionSource'), '0');
  assert.equal(expanded.get('xessFgEnabled'), '1');
  assert.equal(api.bindPrefs(prefs), prefs);
  assert.equal(api.state().pipelineOrder, 1);
  const saved = { ...prefs, rtxDlss: false, xessFg: false, rtxDlssPreset: 0, rtxDlssStyle: 0,
    rtxDlssSkinStructureStrength: 0, rtxDlssUseAutoMask: 0, rtxDlssUseMotion: 0, rtxMotionSource: 0, rtxPipelineOrder: 1 };
  const before = { ...saved };
  assert.equal(api.bindPrefs(saved), saved);
  await synchronized(8);
  assert.deepEqual(saved, before, 'New defaults must preserve existing saved choices, including zero/false');
  assert.equal(new URLSearchParams(requests.at(-1).body).get('xessFgEnabled'), '0');
  assert.equal(api.setFrameGenerationParameters({ xessMultiplier:'4' }),true);
  assert.equal(api.setNrPerformanceParameters({ maxHeight:'720',reuseLevel:'3' }),true);
  await synchronized(9);
  const perfControls=new URLSearchParams(requests.at(-1).body);
  assert.equal(perfControls.get('xessFgMultiplier'),'4');
  assert.equal(perfControls.get('nrMaxHeight'),'720');
  assert.equal(perfControls.get('nrReuseLevel'),'3');
  assert.equal(api.setFrameGenerationParameters({ xessMultiplier:7 }),false);
  assert.equal(api.setNrPerformanceParameters({ maxHeight:480,reuseLevel:0 }),false);
  assert.equal(api.setNrPerformanceParameters({ maxHeight:0,reuseLevel:0 }),true);
  await synchronized(10);
  assert.equal(saved.rtxNrMaxHeight,0);
  assert.equal(api.bindPrefs(saved),saved);
  assert.equal(saved.rtxNrMaxHeight,0,'Full-resolution selection must survive binding');
  for (const [oldOrder, expectedOrder] of [[1,1],[2,1],[3,3],[4,3],[5,1],[6,3]]) {
    const migrated = { ...saved, rtxPipelineOrder: oldOrder };
    api.bindPrefs(migrated);
    assert.equal(migrated.rtxPipelineOrder, expectedOrder, 'Migrate removed orders by the VSR/NR relative order');
    assert.equal(api.state().pipelineOrder, expectedOrder);
  }
  console.log('PASS: screenshot defaults, existing preference preservation, live order and invalid-input preservation');
} finally {
  api.dispose();
}

// Unit fixture for the frontend boundary: no real browser, graphics device, or SDK.
function playback({ hdrDisplay = true, actualConfig = {}, width = 4, transfer = 'bt709',
  format = 'NV12', primaries = null, matrix = null, wrongFormat = false, hdrFailure = false,
  rejectLinear = false, rejectAllColorSpaces = false, linearValidationError = false,
  dlssPresent = true, dlssFailure = false, xessPresent = true, nvfgPresent = true, fgFailure = false,
  overlayFixture = false, fullscreenFixture = false, backdropClass = 'backdrop', gpuInput = false, gpuFailure = false,
  audio = false, audioSuspended = false, latencyUs = 120000, latencyEpoch = 7, historyEpoch = 7, outputLagMs = 0 } = {}) {
  const controls = [], configurations = [], uploads = [], sdrFrames = [], submitted = [], whites = [];
  let presentLatencyUs = latencyUs;
  let audioClockOffset = 0;
  const canvasConfigurations = [], shaders = [];
  const viewports = [];
  const styles = [];
  const documentEvents = {}, windowEvents = {};
  let resets = 0, viewportHeld = false, resumeViewport;
  const classList = (...initial) => {
    const values = new Set(initial);
    return { contains: name => values.has(name), add: name => values.add(name), remove: name => values.delete(name), values };
  };
  const released = new Set();
  const events = {}, media = { matches: hdrDisplay, addEventListener(_, fn) { this.change = fn; },
    removeEventListener() { this.change = null; } };
  let pending, mappings, props = { value: '0.65', priority: 'important' }, currentCanvas, adapterCalls = 0;
  let block, validationError, captureBlocked = false, captureResume, pixelCopies = 0;
  const delayed = [], outstanding = new Map(), acknowledgments = [];
  const info = { objectFit: 'contain', visibility: 'visible', left: '0px', top: '0px', width: width + 'px',
    height: width + 'px', transform: 'none', transformOrigin: '50% 50%', objectPosition: '50% 50%' };
  const rect = { left: 0, top: 0, right: width, bottom: width, width, height: width };
  const video = {
    isConnected: true, parentElement: { getBoundingClientRect: () => rect, classList: classList('stage') }, currentSrc: 'fixture', videoWidth: 4, videoHeight: 4, currentTime: 1,
    readyState: 2, paused: false, ended: false, seeking: false, transfer, format, primaries, matrix,
    getClientRects: () => [{}], getBoundingClientRect: () => rect, matches: () => true,
    style: {
      getPropertyValue: () => props.value, getPropertyPriority: () => props.priority,
      setProperty(_, value, priority) { props = { value, priority }; },
      removeProperty() { props = { value: '', priority: '' }; },
    },
    requestVideoFrameCallback(fn) { pending = fn; return 0; }, cancelVideoFrameCallback() { pending = null; },
    insertAdjacentElement(_, canvas) { currentCanvas = canvas; canvas.isConnected = true; },
  };
  let fullscreenRoot = video.parentElement, fullscreenElements;
  if (overlayFixture || fullscreenFixture) {
    const stage = video.parentElement;
    const page = { children: [], parentElement: null, classList: classList('page') };
    const element = (name, zIndex, box, children = []) => {
      const value = { tagName: 'DIV', children, parentElement: page,
        classList: classList(name), computed: { ...info, zIndex: String(zIndex) },
        getClientRects: () => [box], getBoundingClientRect: () => box };
      for (const child of children) child.parentElement = value;
      return value;
    };
    const backdrop = element(backdropClass, 0, rect);
    if (backdropClass === 'edge-fill') backdrop.tagName = 'CANVAS';
    const overlay = element('unlisted-player-toolbar', 21, { left: 20, top: 40, right: 80, bottom: 60 });
    const comment = element('dm', 0, { left: 30, top: 10, right: 80, bottom: 20 });
    const comments = element('dm-layer', 12, rect, [comment]);
    stage.parentElement = page; stage.children = [video]; stage.computed = { ...info, zIndex: '1' };
    page.children = [backdrop, stage, overlay, comments];
    if (fullscreenFixture) {
      const sidebar = element('app-sidebar', 30, rect);
      const titlebar = element('app-titlebar', 30, rect);
      const shell = element('app-shell', 0, rect, [sidebar, page]);
      const body = element('body', 0, rect, [titlebar, shell]);
      body.parentElement = null;
      fullscreenRoot = page;
      fullscreenElements = { sidebar, titlebar, overlay, comments };
    }
  }
  function texture() { return { createView: () => ({}), destroy() {} }; }
  const doc = { ...document,
    head: { appendChild(element) { element.isConnected = true; styles.push(element); } },
    addEventListener(name, handler) { documentEvents[name] = handler; },
    removeEventListener(name) { delete documentEvents[name]; },
    querySelectorAll: selector => selector === '.stage video' ? [video] : [],
    createElement() {
      return { style: {}, isConnected: false, setAttribute() {}, remove() { this.isConnected = false; },
        getContext(kind) {
          if (kind === '2d') return { putImageData: frame => sdrFrames.push(frame) };
          return { configure(config) {
            canvasConfigurations.push(config);
            if (rejectAllColorSpaces || (rejectLinear && config.colorSpace === 'srgb-linear')) {
              throw new TypeError("Failed to execute 'configure' on 'GPUCanvasContext': The provided value '" +
                config.colorSpace + "' is not a valid enum value of type PredefinedColorSpace.");
            }
            if (linearValidationError && config.colorSpace === 'srgb-linear') validationError = { message: 'unsupported linear canvas' };
            this.config = config;
          },
            getConfiguration() { return { ...this.config, ...actualConfig }; },
            getCurrentTexture: texture, unconfigure() {} };
        } };
    },
  };
  const device = {
    lost: new Promise(() => {}), addEventListener() {}, destroy() {},
    pushErrorScope() { validationError = null; }, popErrorScope: async () => validationError,
    createShaderModule(data) { shaders.push(data.code); return data; },
    async createRenderPipelineAsync(data) {
      assert.equal(data.fragment.targets[0].format, 'rgba16float');
      return { getBindGroupLayout() {} };
    },
    createBuffer: () => ({}), createTexture(data) { assert.equal(data.format, 'rgb10a2unorm'); return texture(); },
    createBindGroup: () => ({}),
    queue: { writeTexture(_destination, bytes, layout, size) {
      assert.equal(released.has(bytes.buffer), false);
      uploads.push({ offset: bytes.byteOffset, length: bytes.byteLength, row: layout.bytesPerRow, size: [...size] });
    }, writeBuffer(_buffer, _offset, data) { whites.push(data[0]); }, submit() {} },
    createCommandEncoder: () => ({ beginRenderPass: () => ({ setPipeline() {}, setBindGroup() {}, draw() {}, end() {} }),
      finish() {} }),
  };
  function emit(info, buffer) {
    events.sharedbufferreceived?.({ additionalData: { bridge: 'hg-vsr-sdk', ...info }, getBuffer: () => buffer });
  }
  const host = {
    async source() { return gpuInput ? 1 : 0; },
    async submitGpu(...args) { return host.submit(...args, true); },
    async configure(generation, w, h, outW, outH, effects, order) {
      configurations.push({ generation, w, h, outW, outH, effects, order });
      mappings = Array.from({ length: 2 }, () => new ArrayBuffer(32 + w * h * 4));
      mappings.forEach((mapping, slot) => queueMicrotask(() => emit({ kind: 'input', generation, slot, slots: 2 }, mapping)));
      return 1;
    },
    async submit(generation, sequence, timestampMs, sourceFrame, slot, mediaMs, rateMilli, gpu = false) {
      assert(Number.isInteger(slot) && slot >= 0 && slot < 2);
      const mapping = mappings[slot];
      const key = `${generation}:${slot}`;
      assert(!outstanding.has(key), 'Output slot was overwritten before release acknowledgment');
      const { w, h, outW, outH, effects, order } = configurations.at(-1);
      assert.deepEqual([...new Uint32Array(mapping, 0, 8)], [0x48564631, 3, w, h, outW, outH, effects, order]);
      if (!gpu) assert.equal(new Uint8Array(mapping)[32], 34);
      const buffer = new ArrayBuffer(24 + ((effects & 8) ? 0 : outW * outH * 4));
      new Uint32Array(buffer, 0, 6).set([0x48564631, 3, outW, outH, (effects & 8) ? 3 : (effects & 2) && !wrongFormat ? 2 : 1, effects]);
      assert(Number.isInteger(timestampMs) && timestampMs >= 0);
      assert(Number.isInteger(sourceFrame) && sourceFrame > 0);
      assert(Number.isInteger(mediaMs) && mediaMs >= timestampMs);
      assert(Number.isInteger(rateMilli) && rateMilli > 0);
      submitted.push({ buffer, generation, sequence, slot, effects, timestampMs, sourceFrame, mediaMs, rateMilli, gpu });
      outstanding.set(key, { sequence, buffer });
      const failedEffect = (effects & 8) && fgFailure ? 8 : (effects & 4) && dlssFailure ? 4 : (effects & 2) && hdrFailure ? 2 : 0;
      const result = failedEffect || (gpu && gpuFailure) ? 0x80004005 : 0;
      const send = () => { video.currentTime += outputLagMs / 1000; emit({ kind: 'frame', generation, sequence, slot, result,
        hdrSdkResult: failedEffect === 2 ? 0xbad00001 : 1,
        dlssSdkResult: failedEffect === 4 ? 0xbad00001 : 1, failedEffect, effectResult: failedEffect ? 0xbad00001 : 1,
        processingMs: 8, inputFallback: gpu && gpuFailure, videoDelayUs: presentLatencyUs,
        latencyEpoch, historyEpoch, latencyAgeMs: 5 }, buffer); };
      if (block) delayed.push(send); else queueMicrotask(send);
      return 1;
    },
    async release(generation, sequence, slot) {
      const key = `${generation}:${slot}`, entry = outstanding.get(key);
      if (entry?.sequence === sequence) {
        assert(released.has(entry.buffer), 'Native output acknowledged before WebView releaseBuffer');
        outstanding.delete(key);
        acknowledgments.push({ generation, sequence, slot });
      }
      return 1;
    },
    async reset() { resets++; viewports.push(''); return 1; },
    async viewport(layout) {
      viewports.push(layout);
      if (viewportHeld) await new Promise(resolve => { resumeViewport = resolve; });
    },
  };
  class MockVideoFrame {
    constructor(source, options) {
      assert.equal(source, video, 'Only the decoded video element may enter capture/FG');
      this.timestamp = options.timestamp;
      this.colorSpace = { transfer: source.transfer, primaries: source.primaries, matrix: source.matrix };
      this.format = source.format;
      this.visibleRect = { width: 4, height: 4 };
    }
    async copyTo(dest, options) {
      pixelCopies++;
      assert.equal(options.format, 'RGBA'); assert.equal(dest.byteOffset, 32);
      if (captureBlocked) await new Promise(resolve => { captureResume = resolve; });
      assert(!released.has(dest.buffer), 'Capture destination was released during copyTo');
      dest.fill(34);
    }
    close() {}
  }
  class MockImageData { constructor(data, w, h) { this.data = data; this.width = w; this.height = h; } }
  const audioSources = [], audioContexts = [];
  const param = () => ({ value: 0, writes: [], cancelScheduledValues() {},
    setValueAtTime(value) { this.value = value; this.writes.push(['set', value]); },
    setTargetAtTime(value) { this.value = value; this.writes.push(['target', value]); },
    linearRampToValueAtTime(value) { this.value = value; this.writes.push(['ramp', value]); } });
  const audioNode = () => ({ connections: [], connect(target) { this.connections.push(target); }, disconnect() { this.connections = []; } });
  class MockAudioContext {
    constructor() { this.state = audioSuspended ? 'suspended' : 'running'; this.currentTime = 100;
      this.baseLatency = .01; this.outputLatency = .02; this.destination = {}; audioContexts.push(this); }
    resume() { return this.state === 'running' ? Promise.resolve() : new Promise(resolve => { this.resumeAudio = () => { this.state = 'running'; resolve(); }; }); }
    createDelay() { return { ...audioNode(), delayTime: param() }; }
    createGain() { return { ...audioNode(), gain: param() }; }
    createMediaElementSource(source) {
      assert.equal(source, video); assert(!audioSources.length, 'Audio element captured twice');
      const node = audioNode(); audioSources.push(node); return node;
    }
  }
  const win = { ...window, innerWidth: 1000, innerHeight: 1000, devicePixelRatio: 1,
    addEventListener(name, fn) { windowEvents[name] = fn; }, removeEventListener(name) { delete windowEvents[name]; },
    matchMedia: () => media, navigator: { gpu: { async requestAdapter() {
    adapterCalls++;
    return { requestDevice: async () => device };
  } } }, chrome: { webview: {
    hostObjects: { hgVsrSdk: host }, releaseBuffer(buffer) { released.add(buffer); },
    addEventListener(name, fn) { events[name] = fn; }, removeEventListener(name) { delete events[name]; },
  } } };
  delete win[Symbol.for('hongguo.rtx.audio-sync')]; // Independent browser fixture, not bridge reinjection.
  if (audio) win.AudioContext = MockAudioContext;
  const sandbox = vm.createContext({
    document: doc, window: win, performance: audio ? { now: () => performance.now() + audioClockOffset } : performance,
    AbortController, setTimeout, clearTimeout,
    setInterval: () => 0, clearInterval() {}, queueMicrotask, ResizeObserver: Observer, MutationObserver: Observer,
    getComputedStyle: element => element.computed || info, VideoFrame: MockVideoFrame, ImageData: MockImageData,
    GPUBufferUsage: { UNIFORM: 64, COPY_DST: 8 }, GPUTextureUsage: { COPY_DST: 2, TEXTURE_BINDING: 4 },
    async fetch(_url, request) {
      const settings = new URLSearchParams(request.body);
      controls.push(settings);
      return { ok: true, async json() { return { backend: 'host-shared-buffer', nvidiaFound: true,
        dlssEnabled: settings.get('dlssEnabled') === '1', dlssRuntimePresent: dlssPresent,
        xessFgEnabled: settings.get('xessFgEnabled') === '1', xessFgRuntimePresent: xessPresent,
        nvfgRuntimePresent: nvfgPresent,
        xessFgEffectiveMultiplier: Number(settings.get('xessFgMultiplier') ?? 2),
        enabled: settings.get('enabled') === '1', hdrEnabled: settings.get('hdrEnabled') === '1', hdrSdrWhiteNits: 180 }; } };
    },
  });
  vm.runInContext(boot, sandbox);
  function videoRect(size, left = 0, top = 0) {
    Object.assign(rect, { width: size, height: size, left, top, right: left + size, bottom: top + size });
    Object.assign(info, { width: size + 'px', height: size + 'px', left: left + 'px', top: top + 'px' });
  }
  return { get api() { return win.__hgVsr; }, controls, configurations, uploads, sdrFrames, submitted, released, whites, video,
    canvasConfigurations, shaders, viewports, acknowledgments, outstanding, styles, fullscreenElements,
    bindPrefs(value) {
      // Effect-specific fixtures explicitly opt out of the product's default-on stages.
      value.rtxDlss ??= false;
      value.xessFg ??= false;
      return win.__hgVsr.bindPrefs(value);
    },
    adapterCalls: () => adapterCalls, opacity: () => props, canvas: () => currentCanvas,
    pixelCopies: () => pixelCopies,
    audioSources, audioContexts,
    setAudioLatency(ms) { presentLatencyUs = ms * 1000; },
    reinject() { vm.runInContext(boot, sandbox); },
    videoEvent(type) { documentEvents[type]?.({ type, target: video }); },
    step() { if (audio) audioClockOffset += 1000 / 30; pending?.(); },
    setHdrDisplay(value) { media.matches = value; media.change(); },
    holdOutput() { block = true; },
    sendOutput(index = 0) { block = false; const [send] = delayed.splice(index, 1); assert(send); send(); },
    holdCapture() { captureBlocked = true; },
    resumeCapture() { captureBlocked = false; captureResume?.(); },
    resets: () => resets,
    holdViewport() { viewportHeld = true; },
    resumeViewport() { viewportHeld = false; resumeViewport?.(); },
    resize(size, left, top) {
      videoRect(size, left, top);
      windowEvents.resize?.();
    },
    setFullscreen(enabled, size = width) {
      doc.fullscreenElement = enabled ? fullscreenRoot : null;
      videoRect(size);
      documentEvents.fullscreenchange?.({ target: doc });
    },
  };
}

async function until(predicate, label, step = () => {}) {
  for (let i = 0; i < 100; i++) {
    if (predicate()) return;
    step();
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.fail(label);
}

const originalOpacity = { value: '0.65', priority: 'important' };
{
  const app = playback();
  try {
    app.bindPrefs({ rtxVsr: false, rtxHdr: true });
    await until(() => app.api.state().hdrPresentedFrames === 1, 'HDR-only frame did not render', app.step);
    const { w, h, outW, outH, effects } = app.configurations[0];
    assert.deepEqual([w, h, outW, outH, effects], [4, 4, 4, 4, 2]);
    assert.equal(app.controls.at(-1).get('hdrEnabled'), '1');
    assert.deepEqual(app.uploads[0], { offset: 24, length: 64, row: 16, size: [4, 4] });
    assert.deepEqual(app.whites, [180]);
    assert.equal(app.api.state().hdrCanvasColorSpace, 'srgb-linear');
    assert.deepEqual(app.canvasConfigurations.map(config => config.colorSpace), ['srgb-linear', 'srgb-linear']);
    assert.doesNotMatch(app.shaders[0], /linearToSrgb/);
    assert.ok(app.released.has(app.submitted[0].buffer));
    assert.equal(app.opacity().value, '0');
    app.video.transfer = 'pq';
    app.step();
    await until(() => app.api.state().sourceTransfer === 'pq', 'PQ source was not detected');
    assert.deepEqual(app.opacity(), originalOpacity);
    assert.equal(app.api.state().sdkRenderer, false);
    assert.equal(app.submitted.length, 1);
  } finally { app.api.dispose(); }
}

for (const options of [{ rejectLinear: true }, { actualConfig: { colorSpace: 'srgb' } },
  { linearValidationError: true }]) {
  const app = playback(options);
  try {
    app.bindPrefs({ rtxVsr: false, rtxHdr: true });
    await until(() => app.api.state().hdrPresentedFrames === 1, 'Legacy sRGB HDR canvas did not render', app.step);
    assert.equal(app.api.state().hdrCanvasColorSpace, 'srgb');
    assert.equal(app.api.state().hdrPresentationSupported, true);
    assert.equal(app.configurations[0].effects, 2);
    assert.equal(app.controls.at(-1).get('hdrEnabled'), '1');
    assert.deepEqual(app.canvasConfigurations.map(config => config.colorSpace), ['srgb-linear', 'srgb', 'srgb']);
    assert(app.canvasConfigurations.every(config => config.format === 'rgba16float' && config.toneMapping.mode === 'extended'));
    assert.match(app.shaders[0], /return vec4\(linearToSrgb\(srgb \/ display.whiteNits\), 1\.0\)/);
    assert.match(app.shaders[0], /return sign\(linear\) \* encoded/);
    assert.doesNotMatch(app.shaders[0], /clamp\(/);
    assert.equal(app.uploads.length, 1);
    assert(app.released.has(app.submitted[0].buffer));
  } finally { app.api.dispose(); }
}
console.log('PASS: linear HDR canvas and legacy sRGB HDR fallback for rejected enums, rewritten color spaces and validation errors');

for (const options of [{ hdrDisplay: false }, { actualConfig: { toneMapping: { mode: 'standard' } } },
  { actualConfig: { colorSpace: 'display-p3' } }, { rejectAllColorSpaces: true },
  { actualConfig: { format: 'rgba8unorm' } }]) {
  const app = playback({ ...options, width: 8 });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.sdrFrames.length === 1, 'VSR did not remain available independently', app.step);
    assert.equal(app.api.state().hdrPresentationSupported, false);
    assert.equal(app.configurations[0].effects, 1);
    assert.equal(app.controls.at(-1).get('hdrEnabled'), '0');
    if (options.hdrDisplay === false) assert.equal(app.adapterCalls(), 0);
    assert.equal(app.uploads.length, 0);
  } finally { app.api.dispose(); }
  assert.deepEqual(app.opacity(), originalOpacity);
}

{
  const app = playback({ width: 8 });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.api.state().hdrPresentedFrames === 1, 'VSR/HDR frame did not render', app.step);
    assert.equal(app.configurations[0].effects, 3);
    assert.equal(app.configurations[0].outW, 8);
    app.holdOutput();
    app.step();
    await until(() => app.submitted.length === 2, 'Expected a delayed HDR frame');
    app.setHdrDisplay(false);
    assert.deepEqual(app.opacity(), originalOpacity);
    app.sendOutput();
    assert.ok(app.released.has(app.submitted[1].buffer));
    assert.equal(app.uploads.length, 1);
    await until(() => app.sdrFrames.length === 1, 'Expected VSR after display capability changed', app.step);
    assert.equal(app.configurations.at(-1).effects, 1);
  } finally { app.api.dispose(); }
}

for (const transfer of ['hlg', null]) {
  const app = playback({ transfer, width: 8 });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.controls.at(-1)?.get('hdrEnabled') === '1' && app.api.state().nativeConnected,
      'HDR capability did not initialize');
    app.step();
    assert.equal(app.configurations.length, 0);
    assert.deepEqual(app.opacity(), originalOpacity);
    assert.match(app.api.state().hdrMessage, transfer ? /原生 HDR/ : /未识别片源/);
  } finally { app.api.dispose(); }
}

{
  const app = playback({ transfer: null, primaries: 'bt709', matrix: 'bt709', width: 8 });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.uploads.length > 0, '8-bit BT.709 with unspecified transfer did not enter HDR', app.step);
    assert.equal(app.api.state().sourceTransfer, 'bt709');
    assert.equal(app.configurations.at(-1).effects, 3);
  } finally { app.api.dispose(); }
}

{
  const app = playback({ transfer: null, primaries: 'bt2020', matrix: 'bt2020-ncl', width: 8 });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.controls.at(-1)?.get('hdrEnabled') === '1' && app.api.state().nativeConnected,
      'HDR capability did not initialize');
    app.step();
    assert.equal(app.configurations.length, 0);
    assert.deepEqual(app.opacity(), originalOpacity);
  } finally { app.api.dispose(); }
}

{
  const app = playback({ wrongFormat: true });
  try {
    app.bindPrefs({ rtxVsr: false, rtxHdr: true });
    await until(() => app.submitted[0] && app.released.has(app.submitted[0].buffer), 'Bad HDR mapping was not released', app.step);
    assert.equal(app.uploads.length, 0);
    assert.deepEqual(app.opacity(), originalOpacity);
  } finally { app.api.dispose(); }
}

{
  const app = playback({ width: 8, hdrFailure: true });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: true });
    await until(() => app.sdrFrames.length === 1, 'VSR did not recover from native HDR error', app.step);
    assert.deepEqual(app.configurations.map(config => config.effects), [3, 1]);
    assert.equal(app.uploads.length, 0);
  } finally { app.api.dispose(); }
}

{
  const app = playback({ hdrDisplay: false });
  try {
    const prefs = { rtxVsr: false, rtxHdr: false, rtxDlss: true, rtxPipelineOrder: 5 };
    app.bindPrefs(prefs);
    await until(() => app.sdrFrames.length === 1, 'Same-resolution DLSS frame did not render', app.step);
    assert.equal(app.configurations[0].effects, 4);
    assert.equal(app.configurations[0].order, 1);
    assert.equal(app.configurations[0].outW, 4);
    app.holdOutput();
    app.step();
    await until(() => app.submitted.length === 2, 'Expected in-flight DLSS frame');
    app.api.setPipelineOrder(3);
    assert.deepEqual(app.opacity(), originalOpacity);
    app.sendOutput();
    assert.ok(app.released.has(app.submitted[1].buffer));
    await until(() => app.configurations.at(-1).order === 3 && app.sdrFrames.length === 2,
      'Live order change did not reconfigure the frame generation', app.step);
    assert.equal(prefs.rtxPipelineOrder, 3);
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, dlssFailure: true });
  try {
    app.bindPrefs({ rtxVsr: true, rtxHdr: false, rtxDlss: true });
    await until(() => app.sdrFrames.length === 1, 'VSR did not recover from native DLSS error', app.step);
    assert.deepEqual(app.configurations.map(config => config.effects), [5, 1]);
    assert.match(app.api.state().dlssMessage, /0xbad00001/);
  } finally { app.api.dispose(); }
}
console.log('PASS: protocol-v3 frames, live pipeline order, same-resolution DLSS, source protection and per-stage fallback');

{
  const app = playback({ width: 8 });
  try {
    const prefs = { rtxVsr: true, rtxHdr: false, xessFg: true };
    app.bindPrefs(prefs);
    await until(() => app.api.state().presentedFrames === 1, 'XeSS FG endpoint did not receive a video frame', app.step);
    assert.equal(app.sdrFrames.length, 0, 'FG video must not be redrawn into a delayed HTML canvas');
    assert.equal(app.configurations[0].effects, 9);
    assert(app.viewports.some(value => value === '0,0,8,8,0,0,8,8'));
    assert.equal(app.submitted[0].timestampMs, 1000);
    assert.match(app.api.state().xessFgMessage, /2×.*AMDOF/);
    app.holdOutput(); app.step();
    await until(() => app.submitted.length === 2, 'Expected in-flight FG output');
    assert.equal(app.api.setMotionSource(0), true);
    app.sendOutput();
    assert(app.released.has(app.submitted[1].buffer));
    await until(() => app.api.state().presentedFrames === 2 && app.controls.at(-1).get('motionSource') === '0',
      'Motion-source change did not reset and reconfigure', app.step);
    assert.equal(prefs.rtxMotionSource, 0);
    assert.match(app.api.state().xessFgMessage, /快速估算/);
    assert.equal(app.api.setXessFgEnabled(false), false);
    await until(() => app.configurations.at(-1).effects === 1 && app.sdrFrames.length === 1,
      'VSR did not remain active after disabling FG', app.step);
    assert.equal(app.viewports.at(-1), '');
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, fgFailure: true });
  try {
    app.bindPrefs({ rtxVsr: true, xessFg: true });
    await until(() => app.sdrFrames.length === 1, 'VSR did not recover from FG failure', app.step);
    assert.deepEqual(app.configurations.map(value => value.effects), [9, 1]);
    assert.match(app.api.state().xessFgMessage, /XeSS FG.*0xbad00001/);
    assert.equal(app.viewports.at(-1), '');
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, xessPresent: false });
  try {
    app.bindPrefs({ rtxVsr: true, xessFg: true });
    await until(() => app.sdrFrames.length === 1, 'Missing FG runtime blocked the image pipeline', app.step);
    assert.equal(app.configurations[0].effects, 1);
    assert.match(app.api.state().xessFgMessage, /缺少 libxess_fg/);
  } finally { app.api.dispose(); }
}
console.log('PASS: FG endpoint, source timestamps, live Quick/AMDOF switching, disable and failure fallbacks');

for (const backdropClass of ['backdrop', 'edge-fill']) {
  const app = playback({ width: 100, overlayFixture: true, backdropClass });
  try {
    const prefs = { rtxVsr: true, rtxDlss: true, xessFg: true };
    app.bindPrefs(prefs);
    await until(() => app.api.state().presentedFrames === 1, 'XeSS startup missing', app.step);
    assert.equal(app.api.setFrameGenerationParameters({ backend: '1', multiplier: '4', quality: 2, sceneDetection: 1 }), true);
    await until(() => app.controls.at(-1)?.get('fgBackend') === '1' && app.api.state().presentedFrames >= 2,
      'NVFG switch did not apply', app.step);
    assert.match(app.api.state().xessFgMessage, /Maxine NVFG 4×.*内部光流/);
    assert.equal(app.controls.at(-1).get('nvfgMultiplier'), '4');
    assert.equal(app.controls.at(-1).get('nvfgQuality'), '2');
    assert.equal(app.submitted.at(-1).buffer.byteLength, 24, 'Native FG must acknowledge without reading back video pixels');
    assert.equal(app.sdrFrames.length, 0);
    assert.equal(app.api.setFrameGenerationParameters({ backend: 2, multiplier: 8 }), false);
    assert.equal(app.api.setFrameGenerationParameters({ multiplier: 9 }), false);
    assert.equal(app.api.setFrameGenerationParameters({ multiplier: 1.5 }), false);
    assert.equal(app.api.setFrameGenerationParameters({ quality: -1 }), false);
    assert.equal(prefs.rtxNvFgMultiplier, 4);
    assert.equal(app.api.setFrameGenerationParameters({ backend: 0 }), true);
    await until(() => app.controls.at(-1).get('fgBackend') === '0', 'XeSS switch back missing', app.step);
    assert.equal(prefs.rtxNvFgMultiplier, 4, 'Inactive NVFG settings must be retained');
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, nvfgPresent: false });
  try {
    app.bindPrefs({ rtxVsr: true, xessFg: true, rtxFgBackend: 1 });
    await until(() => app.sdrFrames.length === 1, 'Missing Maxine runtime blocked normal enhancement', app.step);
    assert.equal(app.configurations[0].effects, 1);
    assert.match(app.api.state().xessFgMessage, /缺少.*Maxine/);
  } finally { app.api.dispose(); }
}
console.log('PASS: mutually exclusive XeSS/NVFG selection, live multiplier/quality, native header-only response and missing-runtime fallback');

{
  const app = playback({ hdrDisplay: false });
  try {
    app.holdOutput();
    app.bindPrefs({ rtxVsr: false, rtxDlss: true });
    await until(() => app.submitted.length === 1, 'First pipelined frame missing', app.step);
    app.step();
    await until(() => app.submitted.length === 2, 'Capture did not overlap the first native frame');
    assert.deepEqual(app.submitted.map(frame => frame.slot), [0, 1]);
    for (let i = 0; i < 12; ++i) app.step();
    await new Promise(resolve => setTimeout(resolve, 10));
    assert.equal(app.submitted.length, 2, 'Pipeline must apply two-slot backpressure');
    assert.equal(app.api.state().queuedFrames, 2);
    // An out-of-order late output is released/acknowledged without drawing backwards.
    app.sendOutput(1);
    await until(() => app.acknowledgments.length >= 1, 'Output slot was not acknowledged');
    assert.equal(app.sdrFrames.length >= 1, true);
    const count = app.sdrFrames.length;
    app.sendOutput(0);
    await until(() => app.acknowledgments.length >= 2, 'Late output slot leaked');
    assert.equal(app.sdrFrames.length, count);
    assert.equal(app.api.state().pipelineSlots, 2);
  } finally { app.api.dispose(); }
}
{
  const app = playback({ hdrDisplay: false });
  try {
    app.holdOutput();
    app.bindPrefs({ rtxVsr: false, rtxDlss: true });
    await until(() => app.submitted.length === 1, 'Reset fixture missing first frame', app.step);
    app.step(); await until(() => app.submitted.length === 2, 'Reset fixture missing second frame');
    app.api.setDlssEnabled(false);
    app.sendOutput(); app.sendOutput();
    await until(() => app.acknowledgments.length === 2, 'Reset leaked one of the native output slots');
    assert.equal(app.sdrFrames.length, 0);
    assert.equal(app.api.state().queuedFrames, 0);
    assert.deepEqual(app.opacity(), originalOpacity);
  } finally { app.api.dispose(); }
}
{
  const app = playback({ hdrDisplay: false });
  try {
    app.holdCapture();
    app.bindPrefs({ rtxVsr: false, rtxDlss: true });
    await until(() => app.api.state().queuedFrames === 1, 'Delayed capture did not start', app.step);
    app.api.setDlssEnabled(false);
    app.resumeCapture();
    await until(() => !app.api.state().inflight, 'Cancelled capture did not drain');
    assert.equal(app.submitted.length, 0);
    assert.equal(app.released.size, 2, 'Both input slots must be released after cancelled capture');
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 100, overlayFixture: true });
  try {
    app.bindPrefs({ rtxVsr: true, rtxDlss: true, xessFg: true });
    await until(() => app.api.state().presentedFrames === 1, 'Video-only FG overlay fixture failed', app.step);
    const layout = app.viewports.find(value => value.startsWith('0,0,100,100'));
    assert.equal(layout, '0,0,100,100,0,0,100,100', 'UI/comments must not cut holes in the native video');
    assert.equal(app.canvas(), undefined, 'No second video presentation is allowed below the UI');
    const stage = app.video.parentElement, page = stage.parentElement;
    assert(stage.classList.contains('hg-rtx-fg-clear') && page.classList.contains('hg-rtx-fg-clear'));
    assert(page.children[0].classList.contains('hg-rtx-fg-backdrop'));
    assert.deepEqual([...page.children[2].classList.values], ['unlisted-player-toolbar']);
    assert.deepEqual([...page.children[3].classList.values], ['dm-layer']);
    assert.equal(app.styles.at(-1).isConnected, true);
    assert.equal(app.configurations[0].effects, 13, 'Exercise NR and FG together');
    await until(() => app.api.state().presentedFrames >= 3, 'Consecutive NR/FG underlay frames did not render', app.step);
    assert.equal(app.sdrFrames.length, 0);
    assert.equal(app.styles.length, 1, 'Consecutive NR frames must retain one alpha UI layer');
    app.api.setXessFgEnabled(false);
    await until(() => app.sdrFrames.length === 1, 'VSR canvas did not resume after native underlay', app.step);
    assert(!stage.classList.contains('hg-rtx-fg-clear') && !page.classList.contains('hg-rtx-fg-clear'));
    assert(!page.children[0].classList.contains('hg-rtx-fg-backdrop'));
    assert.equal(app.styles.at(-1).isConnected, false);
  } finally { app.api.dispose(); }
}
console.log('PASS: bounded two-slot overlap, release-before-reuse, late/reset output disposal, capture cancellation and single-video alpha UI composition');

{
  const app = playback({ width: 100, fullscreenFixture: true, backdropClass: 'edge-fill' });
  try {
    app.bindPrefs({ rtxVsr: false, rtxDlss: true, xessFg: true, rtxFgBackend: 1 });
    await until(() => app.api.state().presentedFrames === 1, 'Windowed NR/NVFG frame missing', app.step);
    assert.match(app.styles.at(-1).textContent,
      /\.hg-rtx-fg-clear:fullscreen::backdrop\{background:transparent!important\}/,
      'Fullscreen backdrop must expose the same native video as windowed mode');
    const { sidebar, titlebar, overlay, comments } = app.fullscreenElements;
    const outsideHidden = value => {
      assert.equal(sidebar.classList.contains('hg-rtx-fg-outside-fullscreen'), value);
      assert.equal(titlebar.classList.contains('hg-rtx-fg-outside-fullscreen'), value);
      assert.deepEqual([...overlay.classList.values], ['unlisted-player-toolbar']);
      assert.deepEqual([...comments.classList.values], ['dm-layer']);
    };
    assert.match(app.styles.at(-1).textContent,
      /\.hg-rtx-fg-outside-fullscreen\{visibility:hidden!important;opacity:0!important;pointer-events:none!important\}/);
    outsideHidden(false);
    // Fullscreen state can change without a geometry change (e.g. maximized).
    app.setFullscreen(true, 100);
    outsideHidden(true);
    app.setFullscreen(false, 100);
    outsideHidden(false);
    app.holdOutput();
    app.step();
    await until(() => app.outstanding.size === 1, 'No in-flight frame before fullscreen');
    const { generation, sequence } = app.submitted.at(-1);
    app.holdViewport();
    app.setFullscreen(true, 200);
    await until(() => app.viewports.at(-1) === '0,0,200,200,0,0,200,200',
      'Fullscreen transition did not update the native video surface');
    app.resize(180, -5, 5);
    app.resize(220, -10, 10);
    app.resumeViewport();
    await until(() => app.viewports.at(-1) === '-10,10,220,220,10,0,220,220',
      'The latest clipped viewport was lost behind a pending host call');
    app.sendOutput();
    await until(() => app.api.state().presentedFrames === 2 &&
      app.acknowledgments.some(value => value.generation === generation && value.sequence === sequence),
      'Fullscreen invalidated the in-flight NVFG frame');
    assert.equal(app.sdrFrames.length, 0);
    assert(app.video.parentElement.classList.contains('hg-rtx-fg-clear'));
    assert.equal(app.styles.at(-1).isConnected, true);
    outsideHidden(true);
    app.setFullscreen(false, 100);
    await until(() => app.api.state().presentedFrames >= 3 && app.viewports.at(-1) === '0,0,100,100,0,0,100,100',
      'Exit fullscreen did not restore the native video surface', app.step);
    assert.equal(app.configurations.at(-1).effects, 12);
    assert.equal(app.configurations.length, 1, 'Viewport-only transitions changed the shared generation');
    assert.equal(app.resets(), 0, 'Viewport-only transitions reset native processing history');
    assert.equal(app.sdrFrames.length, 0);
    assert.equal(app.styles.length, 1, 'Fullscreen transition recreated the HTML underlay');
    assert.equal(app.styles.at(-1).isConnected, true);
    outsideHidden(false);
    app.setFullscreen(true, 100);
    outsideHidden(true);
    app.api.setXessFgEnabled(false);
    outsideHidden(false);
    await until(() => app.sdrFrames.length === 1, 'NR canvas did not resume after disabling fullscreen FG', app.step);
    const canvas = app.canvas(), canvasConfigurations = app.configurations.length;
    app.resize(140, 2, 3);
    assert.equal(app.canvas(), canvas);
    assert.equal(canvas.style.left, '2px');
    assert.equal(canvas.style.width, '140px');
    assert.equal(app.configurations.length, canvasConfigurations);
    const frames = app.api.state().presentedFrames;
    app.api.setXessFgEnabled(true);
    await until(() => app.api.state().presentedFrames > frames, 'Fullscreen FG did not resume', app.step);
    outsideHidden(true);
  } finally { app.api.dispose(); }
  assert.equal(app.styles.at(-1).isConnected, false);
  assert(!app.video.parentElement.classList.contains('hg-rtx-fg-clear'));
  assert(!app.fullscreenElements.sidebar.classList.contains('hg-rtx-fg-outside-fullscreen'));
  assert(!app.fullscreenElements.titlebar.classList.contains('hg-rtx-fg-outside-fullscreen'));
}
console.log('PASS: NVFG fullscreen viewport and clipping preserve shared buffers, in-flight output and UI layers; live canvas relayout and toggle cleanup');

{
  const app = playback({ width: 8, fullscreenFixture: true });
  try {
    app.bindPrefs({ rtxVsr: true, xessFg: true, rtxFgBackend: 1 });
    await until(() => app.api.state().presentedFrames === 1, 'Windowed VSR/NVFG frame missing', app.step);
    app.setFullscreen(true, 10);
    app.resize(12);
    app.resize(14);
    await until(() => app.api.state().presentedFrames > 1, 'NVFG stopped presenting during the resize burst', app.step);
    assert.deepEqual(app.configurations.map(value => value.outW), [8]);
    assert.equal(app.resets(), 0);
    await until(() => app.api.state().sizes?.output[0] === 14, 'VSR did not adopt the settled fullscreen dimensions', app.step);
    assert.deepEqual(app.configurations.map(value => value.outW), [8, 14]);
    assert.equal(app.resets(), 1);
    app.setFullscreen(false, 12);
    app.resize(10);
    app.resize(8);
    await until(() => app.api.state().sizes?.output[0] === 8, 'VSR did not restore the settled window dimensions', app.step);
    assert.deepEqual(app.configurations.map(value => value.outW), [8, 14, 8]);
    assert.equal(app.resets(), 2);
    let width = 10;
    await until(() => app.configurations.length === 4, 'Continuous resize deferred VSR reconfiguration indefinitely', () => {
      app.resize(width);
      width = width === 10 ? 12 : 10;
      app.step();
    });
    assert([10, 12].includes(app.configurations.at(-1).outW));
  } finally { app.api.dispose(); }
}
console.log('PASS: VSR/NVFG keeps presenting while fullscreen changes dimensions, rebuilds once per settled size and bounds continuous resize deferral');

{
  const app = playback({ width: 8, gpuInput: true });
  try {
    app.bindPrefs({ rtxVsr: true, xessFg: true });
    await until(() => app.api.state().presentedFrames >= 3, 'GPU input did not present', app.step);
    assert.equal(app.pixelCopies(), 0, 'GPU input performed an RGBA pixel readback');
    assert(app.submitted.every(frame => frame.gpu));
    assert.equal(app.api.state().captureMethod, 'native-d3d11');
    assert(app.acknowledgments.length >= 2);
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, gpuInput: true, gpuFailure: true });
  try {
    app.bindPrefs({ rtxVsr: true });
    await until(() => app.api.state().presentedFrames >= 2, 'GPU input did not fall back to RGBA', app.step);
    assert(app.submitted.some(frame => frame.gpu));
    assert(app.submitted.some(frame => !frame.gpu));
    assert(app.pixelCopies() >= 2);
    assert.equal(app.api.state().captureMethod, 'video-frame');
    assert.equal(app.api.state().sdkRenderer, true);
  } finally { app.api.dispose(); }
}
console.log('PASS: GPU input bypasses RGBA capture, retains slot acknowledgments and recovers through RGBA on decoder failure');


for (const backend of [null, 0, 1]) {
  const app = playback({ width: 8, audio: true, outputLagMs: backend === null ? 120 : 0 });
  try {
    app.bindPrefs({ rtxVsr: false, rtxDlss: true, xessFg: backend !== null, rtxFgBackend: backend || 0 });
    await until(() => app.api.state().audioSync.state === 'active', 'Whole-chain audio calibration failed: '+backend, app.step);
    const sync = app.api.state().audioSync;
    assert(Math.abs(sync.videoDelayMs - 120) < 2);
    assert(Math.abs(sync.audioDelayMs - 90) < 2, 'Output-device latency was counted twice');
    assert.equal(app.audioSources.length, 1);
    const taps = app.audioSources[0].connections;
    const master = taps[0].connections[0].connections[0];
    if (backend === 1) {
      const writes = taps.reduce((n, tap) => n + tap.delayTime.writes.length, 0);
      const changes = app.api.state().audioSync.delayAdjustments;
      for (let i = 0; i < 80; ++i) {
        app.setAudioLatency([60, 190, 260][i % 3]);
        app.audioContexts[0].outputLatency = [.01, .04][i % 2];
        const count = app.api.state().presentedFrames;
        app.step(); await until(() => app.api.state().presentedFrames > count, 'Jitter fixture stopped presenting');
      }
      assert.equal(app.api.state().audioSync.audioDelayMs, sync.audioDelayMs);
      assert.equal(app.api.state().audioSync.delayAdjustments, changes);
      assert.equal(taps.reduce((n, tap) => n + tap.delayTime.writes.length, 0), writes,
        'Steady playback moved the audible audio delay read head');
      assert(taps.every(tap => tap.delayTime.writes.every(([kind]) => kind === 'set')),
        'Delay automation can change pitch during playback');
      app.setAudioLatency(120); app.audioContexts[0].outputLatency = .02;
    }
    app.video.paused = true; app.videoEvent('pause');
    assert.equal(app.api.state().audioSync.state, 'bypass');
    assert.equal(master.gain.value, 0, 'Paused playback leaked buffered audio');
    assert(taps.some(tap => tap.delayTime.value === 0 && tap.connections[0].gain.value === 1));
    app.video.paused = false; app.video.playbackRate = 2; app.videoEvent('playing');
    await until(() => app.api.state().audioSync.state === 'active', 'Resume did not recalibrate', app.step);
    assert.equal(app.audioSources.length, 1, 'Resume recreated the audio source');
    assert.equal(app.submitted.at(-1).rateMilli, 2000);
    if (backend === 1) {
      const ctx = app.audioContexts[0]; ctx.state = 'suspended';
      await until(() => !!ctx.resumeAudio, 'Suspended existing context did not retry resume', app.step);
      ctx.resumeAudio();
      await until(() => app.api.state().audioSync.state === 'active', 'Existing context did not resume', app.step);
      app.reinject();
      app.bindPrefs({ rtxVsr: false, rtxDlss: true, xessFg: true, rtxFgBackend: 1 });
      await until(() => app.api.state().audioSync.state === 'active', 'Bridge reinjection lost audio', app.step);
      assert.equal(app.audioSources.length, 1, 'Bridge reinjection captured the same audio element twice');
    }
    app.api.setDlssEnabled(false); app.api.setXessFgEnabled(false);
    await until(() => app.api.state().audioSync.state === 'bypass', 'Effects-off did not bypass the audio delay');
    assert(taps.some(tap => tap.delayTime.value === 0 && tap.connections[0].gain.value === 1));
    assert.equal(master.gain.value, 1);
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, audio: true, latencyEpoch: 6 });
  try {
    app.bindPrefs({ xessFg: true });
    await until(() => app.api.state().presentedFrames >= 5, 'Stale-epoch fixture did not present', app.step);
    assert.equal(app.audioSources.length, 0, 'Previous episode latency changed current audio');
  } finally { app.api.dispose(); }
}
{
  const app = playback({ width: 8, audio: true, audioSuspended: true });
  try {
    app.bindPrefs({ xessFg: true });
    await until(() => app.audioContexts.length > 0, 'Suspended audio context fixture did not start', app.step);
    assert.equal(app.audioSources.length, 0, 'Autoplay restriction captured and silenced original audio');
    app.audioContexts[0].resumeAudio();
    await until(() => app.api.state().audioSync.state === 'active', 'Audio unlock did not connect compensation', app.step);
    assert.equal(app.audioSources.length, 1);
  } finally { app.api.dispose(); }
}
console.log('PASS: NR/canvas, XeSS and NVFG end-to-end audio compensation, device latency subtraction, pause/disable bypass, rate/resume reuse, stale-epoch rejection and autoplay safety');
