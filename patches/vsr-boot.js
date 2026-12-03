/* hongguo RTX Video SDK bridge: process only the decoded video element, not the page. */
(function () {
  'use strict';
  window.__hgVsr?.dispose?.();
  const ENDPOINT = 'http://127.0.0.1:__HG_VSR_PORT__';
  const KEY = '__HG_VSR_TOKEN__';
  const MAGIC = 0x48564631;
  const PROTOCOL = 3;
  const BRIDGE_VERSION = 23;
  const FRAME_SLOTS = 2;
  const INPUT_HEADER = 32;
  const OUTPUT_HEADER = 24;
  const EFFECT_VSR = 1;
  const EFFECT_HDR = 2;
  const EFFECT_DLSS = 4;
  const EFFECT_XESS_FG = 8;
  const PIXEL_RGBA8 = 1;
  const PIXEL_RGB10A2_PQ = 2;
  const PIXEL_NATIVE_SURFACE = 3;
  const HDR_FORMAT = 'rgba16float';
  const HDR_COLOR_SPACES = ['srgb-linear', 'srgb'];
  const DEFAULT_SDR_WHITE_NITS = 203;
  const DIMENSION_LIMIT = 4096;
  const SHARED_BRIDGE = 'hg-vsr-sdk';
  const SHARED_TIMEOUT = 2000;
  const FG_RESIZE_SETTLE = 100;
  const FG_RESIZE_MAX_WAIT = 350;
  const MEASUREMENT_WINDOW = 3000;
  const webview = window.chrome?.webview;
  const sharedAvailable = !!(webview?.hostObjects && typeof webview.releaseBuffer === 'function');
  const hdrRange = window.matchMedia?.('(dynamic-range: high)');
  const HDR_SETTINGS = [
    ['contrast', 'rtxHdrContrast', 125, 0, 200],
    ['saturation', 'rtxHdrSaturation', 75, 0, 200],
    ['middleGray', 'rtxHdrMiddleGray', 44, 10, 100],
    ['peakNits', 'rtxHdrPeakNits', 1000, 400, 2000],
  ];
  const DLSS_SETTINGS = [
    ['intensity', 'rtxDlssIntensity', 1, value => Number.isFinite(value) && value >= 0 && value <= 2],
    ['preset', 'rtxDlssPreset', 1, value => Number.isInteger(value) && value >= 0 && value <= 2],
    ['style', 'rtxDlssStyle', 1, value => Number.isInteger(value) && value >= 0 && value <= 2],
    ['localToneStrength', 'rtxDlssLocalToneStrength', 1, value => Number.isFinite(value) && value >= 0 && value <= 2],
    ['localStructureStrength', 'rtxDlssLocalStructureStrength', 1, value => Number.isFinite(value) && value >= 0 && value <= 2],
    ['skinStructureStrength', 'rtxDlssSkinStructureStrength', .3, value => Number.isFinite(value) && value >= 0 && value <= 2],
    ['useAutoMask', 'rtxDlssUseAutoMask', 1, value => value === 0 || value === 1],
    ['uiCorrection', 'rtxDlssUiCorrection', 0, value => value === 0 || value === 1],
    ['useMotion', 'rtxDlssUseMotion', 1, value => value === 0 || value === 1],
  ];
  const VIDEO_SELECTOR = '.stage video';
  const VIDEO_EVENTS = ['playing', 'pause', 'waiting', 'seeking', 'seeked', 'ended',
    'loadeddata', 'emptied', 'loadstart', 'resize', 'ratechange', 'error'];
  let prefs = null;
  let native = null;
  let connected = false;
  let sent = null;
  let statusRequest = null;
  let timer = 0;
  let disposed = false;
  let active = null;
  const inflight = new Map();
  let capturing = null;
  let resetting = null;
  let sdkObject = null;
  let generation = Math.floor(Math.random() * 0x40000000);
  const metrics = [];
  let presentedFrames = 0;
  let captureMethod = null;
  let sizes = null;
  let frameError = '';
  let hdrPresentedFrames = 0;
  let hdrGpu = null;
  let hdrProbe = null;
  let hdrCapabilityError = '';
  let lastHdrRequest = false;
  let lastFgViewport = '';
  let viewportRequest = null;
  let metricsRequest = null;

  // A media element can be captured by WebAudio only once. Retain its graph
  // across bridge reinjection; bypass rather than closing a captured context.
  const AUDIO_KEY = Symbol.for('hongguo.rtx.audio-sync');
  const audioSync = window[AUDIO_KEY] ??= createAudioSync();
  function createAudioSync() {
    const entries = new WeakMap();
    let context;
    const hardwareDelay = () => {
      const stamp = context?.getOutputTimestamp?.();
      if (stamp?.performanceTime > 0 && stamp.contextTime > 0) {
        const lead = 1000 * (context.currentTime - stamp.contextTime) - (performance.now() - stamp.performanceTime);
        if (lead >= 0 && lead <= 250) return lead;
      }
      return 1000 * ((context?.baseLatency || 0) + (context?.outputLatency || 0));
    };
    function route(entry) {
      if (!entry.source || entry.connected) return;
      if (entry.direct) { entry.source.disconnect(); entry.direct = false; }
      for (const tap of entry.taps) {
        entry.source.connect(tap.delay); tap.delay.connect(tap.gain); tap.gain.connect(entry.gain);
      }
      entry.gain.connect(context.destination);
      entry.connected = true;
    }
    function switchDelay(entry, ms) {
      const now = context.currentTime;
      if (entry.activeTap == null) {
        entry.activeTap = 0;
        entry.taps[0].delay.delayTime.setValueAtTime(ms / 1000, now);
        entry.taps[0].gain.gain.setValueAtTime(1, now);
      } else if (entry.delayMs !== ms) {
        const next = 1 - entry.activeTap, previous = entry.taps[entry.activeTap], tap = entry.taps[next];
        // Never move an audible delay's read head. Retarget only the silent
        // branch, then crossfade fixed-rate audio at a timeline boundary.
        const start = Math.max(now, entry.fadeEnd || 0), end = start + .015;
        tap.delay.delayTime.setValueAtTime(ms / 1000, start);
        previous.gain.gain.setValueAtTime(1, start); previous.gain.gain.linearRampToValueAtTime(0, end);
        tap.gain.gain.setValueAtTime(0, start); tap.gain.gain.linearRampToValueAtTime(1, end);
        entry.activeTap = next; entry.fadeEnd = end;
      }
      entry.delayMs = ms;
    }
    function apply(entry) {
      if (!entry.desired || !entry.source || context.state !== 'running') return;
      route(entry);
      if (!entry.calibrated) {
        entry.hardwareMs = hardwareDelay();
        const target = Math.max(0, Math.min(750, entry.desired.ms - entry.hardwareMs));
        switchDelay(entry, target);
        entry.calibrated = true;
        entry.adjustments = (entry.adjustments || 0) + 1;
        const now = context.currentTime;
        entry.gain.gain.cancelScheduledValues(now);
        entry.gain.gain.setValueAtTime(entry.muted ? 0 : 1, now);
        entry.gain.gain.linearRampToValueAtTime(1, now + .005);
        entry.muted = false;
      }
      entry.state = 'active'; entry.error = '';
    }
    async function ensure(video, entry) {
      try {
        const Constructor = window.AudioContext || window.webkitAudioContext;
        if (!Constructor) throw new Error('WebAudio 不可用');
        context ??= new Constructor({ latencyHint: 'interactive' });
        // Do not capture the element until audio is actually permitted. A
        // suspended context must leave the player's original audio untouched.
        if (context.state !== 'running') { entry.state = 'waiting-gesture'; await context.resume(); }
        if (!entry.source && context.getOutputTimestamp) {
          // A newly opened device initially reports zero output latency. Wait
          // for its first real output block before locking the compensation;
          // the media element retains its original audio during this warmup.
          for (let i = 0; i < 15 && entry.desired && context.state === 'running'; ++i) {
            const stamp = context.getOutputTimestamp();
            if (stamp.performanceTime > 0 && stamp.contextTime >= .01) break;
            await new Promise(resolve => setTimeout(resolve, 10));
          }
        }
        if (!entry.desired || context.state !== 'running' || !video.isConnected) return;
        if (!entry.source) {
          entry.gain = context.createGain();
          entry.taps = [0, 1].map(() => {
            const delay = context.createDelay(1), gain = context.createGain();
            gain.gain.setValueAtTime(0, context.currentTime);
            return { delay, gain };
          });
          entry.source = context.createMediaElementSource(video);
        }
        apply(entry);
      } catch (error) {
        entry.state = 'error'; entry.error = String(error?.message || error);
        // If capture succeeded but graph connection failed, preserve sound.
        if (entry.source && !entry.connected) {
          try { entry.source.disconnect(); entry.source.connect(context.destination); entry.direct = true; } catch (_) {}
        }
      } finally { entry.pending = null; }
    }
    const unlock = () => { if (context?.state === 'suspended') void context.resume().catch(() => {}); };
    window.addEventListener('pointerdown', unlock, { capture: true, passive: true });
    window.addEventListener('keydown', unlock, { capture: true, passive: true });
    return {
      sample(video, ms, key) {
        if (!(ms >= 0 && ms <= 750) || video.paused || video.seeking) return;
        let entry = entries.get(video);
        if (!entry) { entry = { samples: [], state: 'calibrating' }; entries.set(video, entry); }
        if (entry.key !== key) {
          entry.key = key; entry.samples = []; entry.desired = null; entry.calibrated = false;
          entry.calibrationStart = performance.now();
        }
        entry.samples.push(ms); if (entry.samples.length > 15) entry.samples.shift();
        if (entry.calibrated) {
          if (context?.state !== 'running' && !entry.pending)
            entry.pending = Promise.resolve().then(() => ensure(video, entry));
          return;
        }
        if (entry.samples.length < 12 || performance.now() - entry.calibrationStart < 500) return;
        const sorted = [...entry.samples].sort((a, b) => a - b);
        entry.desired = { ms: sorted[Math.floor(sorted.length / 2)] };
        if (entry.source && context?.state === 'running') {
          try { apply(entry); } catch (error) { entry.state = 'error'; entry.error = String(error?.message || error); }
        } else if (!entry.pending) entry.pending = Promise.resolve().then(() => ensure(video, entry));
      },
      bypass(video) {
        const entry = entries.get(video);
        if (!entry) return;
        entry.desired = null; entry.samples = []; entry.key = null; entry.calibrated = false;
        entry.state = 'bypass';
        if (!entry.source) return;
        const now = context.currentTime;
        entry.muted = video.paused || video.seeking || video.ended;
        entry.gain.gain.cancelScheduledValues(now);
        entry.gain.gain.setValueAtTime(entry.muted ? 0 : 1, now);
        switchDelay(entry, 0);
        if (!video.isConnected) {
          entry.source.disconnect();
          for (const tap of entry.taps) { tap.delay.disconnect(); tap.gain.disconnect(); }
          entry.gain.disconnect(); entry.connected = false;
        } else route(entry);
      },
      state(video) {
        const entry = video && entries.get(video);
        return { state: entry?.state || 'bypass', contextState: context?.state || 'none',
          videoDelayMs: entry?.desired ? +entry.desired.ms.toFixed(2) : 0,
          audioDelayMs: entry?.state === 'active' ? +(entry.delayMs || 0).toFixed(2) : 0,
          audioOutputMs: +(entry?.hardwareMs || 0).toFixed(2),
          mode: 'fixed-delay', delayAdjustments: entry?.adjustments || 0, error: entry?.error || '' };
      },
    };
  }

  function synchronizeAudio(record, frame, info) {
    const key = frame.channel.generation + ':' + info.historyEpoch + ':' + (record.video.playbackRate || 1);
    if (record.outputEffects & EFFECT_XESS_FG) {
      if (info.latencyEpoch === info.historyEpoch && info.latencyEpoch >= 0 && info.latencyAgeMs <= 500)
        audioSync.sample(record.video, info.videoDelayUs / 1000, key);
      return;
    }
    // Canvas/WebGPU output also incurs NR/VSR/HDR processing latency. Sample
    // at the next compositor tick, not at SDK completion or capture time.
    const measure = () => {
      if (record !== active || record.channel !== frame.channel || frame.channel.presentedSequence !== frame.sequence ||
          !record.canvas || !usable(record)) return;
      const lag = (record.video.currentTime * 1000 - frame.timestampMs) / (record.video.playbackRate || 1);
      audioSync.sample(record.video, lag, key);
    };
    if (window.requestAnimationFrame) window.requestAnimationFrame(measure); else measure();
  }

  function hdrRequested() { return !!prefs?.rtxHdr; }
  function hdrCapable() { return !!(hdrRange?.matches && hdrGpu); }
  function useHdr() { return hdrRequested() && hdrCapable(); }
  function hdrSdrWhiteNits() {
    const value = native?.hdrSdrWhiteNits;
    return Number.isFinite(value) && value > 0 ? value : DEFAULT_SDR_WHITE_NITS;
  }
  function isHdrTransfer(transfer) { return transfer === 'pq' || transfer === 'hlg'; }
  function isSdrTransfer(transfer) {
    return ['bt709', 'smpte170m', 'iec61966-2-1', 'linear'].includes(transfer);
  }

  function requested() { return !!(prefs && prefs.rtxVsr); }
  function validQuality(value) {
    return Number.isInteger(value) && value >= 0 && value <= 0xffffffff;
  }
  function validStrength(value) {
    return Number.isFinite(value) && value >= 0 && value <= 1;
  }
  function parameters() {
    return {
      qualityLevel: validQuality(prefs?.rtxVsrQualityLevel) ? prefs.rtxVsrQualityLevel : 19,
      modelStrength: validStrength(prefs?.rtxVsrModelStrength) ? prefs.rtxVsrModelStrength : 1,
    };
  }
  function validHdrValue(value, min, max) {
    return Number.isInteger(value) && value >= min && value <= max;
  }
  function hdrParameters() {
    return Object.fromEntries(HDR_SETTINGS.map(([key, preference, initial, min, max]) => {
      const value = prefs?.[preference];
      return [key, validHdrValue(value, min, max) ? value : initial];
    }));
  }
  function dlssRequested() { return !!prefs && !!(prefs.rtxDlss ?? true); }
  function xessFgRequested() { return !!prefs && !!(prefs.xessFg ?? true); }
  function motionSource() { return prefs?.rtxMotionSource === 0 ? 0 : 1; }
  function frameGenerationParameters() {
    return { backend: prefs?.rtxFgBackend === 1 ? 1 : 0,
      xessMultiplier: Number.isInteger(prefs?.rtxXessFgMultiplier) && prefs.rtxXessFgMultiplier >= 2 && prefs.rtxXessFgMultiplier <= 6 ? prefs.rtxXessFgMultiplier : 2,
      multiplier: Number.isInteger(prefs?.rtxNvFgMultiplier) && prefs.rtxNvFgMultiplier >= 2 && prefs.rtxNvFgMultiplier <= 8 ? prefs.rtxNvFgMultiplier : 2,
      quality: Number.isInteger(prefs?.rtxNvFgQuality) && prefs.rtxNvFgQuality >= 0 && prefs.rtxNvFgQuality <= 2 ? prefs.rtxNvFgQuality : 0,
      sceneDetection: prefs?.rtxNvFgSceneDetection === 0 ? 0 : 1 };
  }
  function nrPerformanceParameters() {
    return { maxHeight: [0,720,1080].includes(prefs?.rtxNrMaxHeight) ? prefs.rtxNrMaxHeight : 1080,
      reuseLevel: Number.isInteger(prefs?.rtxNrReuse) && prefs.rtxNrReuse >= 0 && prefs.rtxNrReuse <= 3 ? prefs.rtxNrReuse : 0 };
  }
  function fgName() { return frameGenerationParameters().backend ? 'NVIDIA Maxine NVFG' : 'XeSS FG'; }
  function hasFrameGenerationRuntime() { return frameGenerationParameters().backend ? !!native?.nvfgRuntimePresent : !!native?.xessFgRuntimePresent; }
  function validOrder(value) { return value === 1 || value === 3; }
  function pipelineOrder() {
    const value = prefs?.rtxPipelineOrder;
    if (validOrder(value)) return value;
    // Migrate removed orders while retaining the VSR/NR relative order.
    return value === 2 || value === 5 ? 1 : 3;
  }
  function dlssParameters() {
    return Object.fromEntries(DLSS_SETTINGS.map(([key, preference, initial, valid]) => {
      const value = prefs?.[preference];
      return [key, valid(value) ? value : initial];
    }));
  }
  function selection() {
    const value = parameters();
    const hdr = hdrParameters();
    const dlss = dlssParameters();
    const fg = frameGenerationParameters();
    return 'enabled=' + (requested() ? '1' : '0') +
      '&qualityLevel=' + value.qualityLevel + '&modelStrength=' + Math.fround(value.modelStrength) +
      '&hdrEnabled=' + (useHdr() ? '1' : '0') + '&hdrContrast=' + hdr.contrast +
      '&hdrSaturation=' + hdr.saturation + '&hdrMiddleGray=' + hdr.middleGray + '&hdrPeakNits=' + hdr.peakNits +
      '&dlssEnabled=' + (dlssRequested() ? '1' : '0') + '&dlssIntensity=' + Math.fround(dlss.intensity) +
      '&dlssPreset=' + dlss.preset + '&dlssStyle=' + dlss.style + '&pipelineOrder=' + pipelineOrder() +
      '&dlssLocalToneStrength=' + Math.fround(dlss.localToneStrength) +
      '&dlssLocalStructureStrength=' + Math.fround(dlss.localStructureStrength) +
      '&dlssSkinStructureStrength=' + Math.fround(dlss.skinStructureStrength) +
      '&dlssUseAutoMask=' + dlss.useAutoMask + '&dlssUiCorrection=' + dlss.uiCorrection +
      '&dlssUseMotion=' + dlss.useMotion + '&motionSource=' + motionSource() +
      '&xessFgEnabled=' + (xessFgRequested() ? '1' : '0') + '&fgBackend=' + fg.backend +
      '&nvfgMultiplier=' + fg.multiplier + '&nvfgQuality=' + fg.quality + '&nvfgSceneDetection=' + fg.sceneDetection +
      '&xessFgMultiplier=' + fg.xessMultiplier + '&nrMaxHeight=' + nrPerformanceParameters().maxHeight +
      '&nrReuseLevel=' + nrPerformanceParameters().reuseLevel;
  }
  function hostSdk() { return native?.backend === 'host-shared-buffer'; }
  function sdk() { return sdkObject ??= webview.hostObjects.hgVsrSdk; }
  function availableEffects() {
    return (requested() && native?.enabled !== false && !native?.fallbackDisabled ? EFFECT_VSR : 0) |
      (useHdr() && native?.hdrEnabled === true ? EFFECT_HDR : 0) |
      (dlssRequested() && native?.dlssEnabled && native?.dlssRuntimePresent ? EFFECT_DLSS : 0) |
      (xessFgRequested() && native?.xessFgEnabled && hasFrameGenerationRuntime() ? EFFECT_XESS_FG : 0);
  }
  function canProcess() {
    return !disposed && !document.hidden && connected && !!availableEffects() && sent === selection() &&
      sharedAvailable && hostSdk() && native.nvidiaFound !== false;
  }

  function makeRequest(timeout) {
    const controller = new AbortController();
    const timeoutId = setTimeout(() => controller.abort(), timeout);
    return {
      signal: controller.signal,
      close() { clearTimeout(timeoutId); },
      abort() { clearTimeout(timeoutId); controller.abort(); },
    };
  }

  function request(path, body, type, operation) {
    return fetch(ENDPOINT + path, {
      method: body === undefined ? 'GET' : 'POST',
      headers: { 'X-Hg-Vsr-Key': KEY, 'Content-Type': type },
      body,
      mode: 'cors', cache: 'no-store', credentials: 'omit',
      signal: operation.signal,
    });
  }

  function currentVideo(playingOnly) {
    let paused = null;
    for (const video of document.querySelectorAll(VIDEO_SELECTOR)) {
      if (!video.videoWidth || !video.videoHeight || !video.getClientRects().length) continue;
      const box = video.getBoundingClientRect();
      if (!box.width || !box.height || getComputedStyle(video).visibility !== 'visible') continue;
      if (!video.paused && !video.ended && !video.seeking && video.readyState >= 2) return video;
      paused ??= video;
    }
    return playingOnly ? null : paused;
  }

  function geometry(record) {
    if (!isSdrTransfer(record.transfer)) return null;
    const video = record.video;
    const w = video.videoWidth;
    const h = video.videoHeight;
    const style = getComputedStyle(video);
    const fit = style.objectFit;
    if (!w || !h || w > DIMENSION_LIMIT || h > DIMENSION_LIMIT ||
        document.fullscreenElement === video || style.visibility !== 'visible' ||
        !['contain', 'cover', 'fill'].includes(fit)) return null;
    const box = video.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    if (!box.width || !box.height) return null;
    const scale = Math.min(4, DIMENSION_LIMIT / w, DIMENSION_LIMIT / h,
      (fit === 'contain' ? Math.min : Math.max)(box.width * dpr / w, box.height * dpr / h));
    const canUpscale = scale > 1 && (Math.floor(w * scale) > w || Math.floor(h * scale) > h);
    const surface = nativeSurface(record, box, style);
    const available = availableEffects();
    const vsrAvailable = !!(available & EFFECT_VSR) && !record.vsrError;
    const effects = available & ((canUpscale && vsrAvailable ? EFFECT_VSR : 0) |
      (record.hdrError ? 0 : EFFECT_HDR) | (record.dlssError ? 0 : EFFECT_DLSS) |
      (!record.fgError && surface ? EFFECT_XESS_FG : 0));
    const order = pipelineOrder();
    if (!effects) return null;
    const outW = effects & EFFECT_VSR ? Math.floor(w * scale) : w;
    const outH = effects & EFFECT_VSR ? Math.floor(h * scale) : h;
    // XGPlayer positions its video absolutely inside .stage. Reuse the
    // untransformed element box, then apply the same object fit and crop.
    const layout = {
      position: 'absolute',
      left: style.left === 'auto' ? video.offsetLeft + 'px' : style.left,
      top: style.top === 'auto' ? video.offsetTop + 'px' : style.top,
      width: style.width, height: style.height,
      boxSizing: style.boxSizing, margin: style.margin,
      background: style.background,
      objectFit: fit, objectPosition: style.objectPosition,
      transform: style.transform, transformOrigin: style.transformOrigin,
      opacity: '1', pointerEvents: 'none', zIndex: '1',
    };
    return { w, h, outW, outH, effects, order, layout, surface, vsrAvailable,
      processingKey: JSON.stringify([w, h, outW, outH, effects, order]),
      layoutKey: JSON.stringify(layout), viewport: effects & EFFECT_XESS_FG ? surface.join(',') : '' };
  }

  function nativeSurface(record, box, style) {
    if (!xessFgRequested()) return null;
    if (style.transform && style.transform !== 'none') {
      if (typeof window.DOMMatrixReadOnly !== 'function') return null;
      const matrix = new window.DOMMatrixReadOnly(style.transform);
      if (!matrix.is2D || matrix.b || matrix.c || matrix.a <= 0 || matrix.d <= 0) return null;
    }
    const parent = record.parent.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const fit = style.objectFit;
    const scale = (fit === 'cover' ? Math.max : Math.min)(
      box.width / record.video.videoWidth, box.height / record.video.videoHeight);
    const width = fit === 'fill' ? box.width : record.video.videoWidth * scale;
    const height = fit === 'fill' ? box.height : record.video.videoHeight * scale;
    const position = (style.objectPosition || '50% 50%').split(/\s+/);
    const percent = token => /^\d+(?:\.\d+)?%$/.test(token) ? Number(token.slice(0, -1)) / 100 :
      ({ left: 0, top: 0, center: .5, right: 1, bottom: 1 })[token];
    const ax = percent(position[0]), ay = percent(position[1] || '50%');
    if (!Number.isFinite(ax) || !Number.isFinite(ay)) return null;
    const left = Math.round((box.left + (box.width - width) * ax) * dpr);
    const top = Math.round((box.top + (box.height - height) * ay) * dpr);
    const w = Math.round(width * dpr), h = Math.round(height * dpr);
    const x0 = Math.max(0, Math.round(Math.max(box.left, parent.left, 0) * dpr) - left);
    const y0 = Math.max(0, Math.round(Math.max(box.top, parent.top, 0) * dpr) - top);
    const x1 = Math.min(w, Math.round(Math.min(box.right, parent.right, window.innerWidth) * dpr) - left);
    const y1 = Math.min(h, Math.round(Math.min(box.bottom, parent.bottom, window.innerHeight) * dpr) - top);
    return w > 0 && h > 0 && w <= 16384 && h <= 16384 && x1 > x0 && y1 > y0 ?
      [left, top, w, h, x0, y0, x1, y1] : null;
  }

  function fgViewport(record) {
    const viewport = record?.geometry?.viewport;
    if (!viewport || !usable(record) || !canProcess()) return '';
    return viewport; // Full video below alpha HTML UI, without per-overlay holes.
  }

  function restoreFgFullscreen(underlay) {
    for (const element of underlay.outsideFullscreen) element.classList.remove('hg-rtx-fg-outside-fullscreen');
    underlay.outsideFullscreen.clear();
    underlay.fullscreenRoot = null;
  }

  function syncFgFullscreen(record, force = false) {
    const underlay = record.underlay;
    if (!underlay) return;
    let root = document.fullscreenElement;
    if (root) {
      let element = record.video;
      while (element && element !== root) element = element.parentElement;
      if (!element) root = null;
    }
    if (!force && root === underlay.fullscreenRoot) return;
    const outside = new Set();
    // A transparent fullscreen backdrop exposes the normal page underneath it.
    // Hide only sibling subtrees outside the fullscreen owner, keeping all of
    // its controls/comments and their layout intact above the native video.
    if (root) {
      for (let branch = root; branch.parentElement; branch = branch.parentElement) {
        for (const sibling of branch.parentElement.children) {
          if (sibling !== branch && sibling.classList) outside.add(sibling);
        }
      }
    }
    for (const element of underlay.outsideFullscreen) {
      if (!outside.has(element)) element.classList.remove('hg-rtx-fg-outside-fullscreen');
    }
    for (const element of outside) element.classList.add('hg-rtx-fg-outside-fullscreen');
    underlay.outsideFullscreen = outside;
    underlay.fullscreenRoot = root;
  }

  function enableFgUnderlay(record) {
    if (record.underlay) {
      syncFgFullscreen(record);
      return;
    }
    const style = document.createElement('style');
    style.textContent = '.hg-rtx-fg-clear{background-color:transparent!important;background-image:none!important}' +
      // Fullscreen creates its own top-layer backdrop, independently of the
      // element/ancestor backgrounds. Keep it transparent above native video.
      '.hg-rtx-fg-clear:fullscreen::backdrop{background:transparent!important}' +
      '.hg-rtx-fg-backdrop{visibility:hidden!important}' +
      '.hg-rtx-fg-outside-fullscreen{visibility:hidden!important;opacity:0!important;pointer-events:none!important}';
    const classes = [];
    const mark = (element, name) => {
      if (!element.classList || element.classList.contains(name)) return;
      element.classList.add(name);
      classes.push([element, name]);
    };
    record.underlay = { style, classes, fullscreenRoot: null, outsideFullscreen: new Set() };
    // Clear only backgrounds below this video, preserving the original HTML
    // controls, comments and popups above the single native video presentation.
    for (let element = record.video.parentElement; element; element = element.parentElement) {
      mark(element, 'hg-rtx-fg-clear');
      for (const sibling of element.children || []) {
        // 1.2.33 draws its blurred background into edge-fill rather than the
        // old backdrop element. Both must expose the native video underneath.
        if (sibling.classList?.contains('backdrop') || sibling.classList?.contains('edge-fill'))
          mark(sibling, 'hg-rtx-fg-backdrop');
      }
    }
    (document.head || document.documentElement).appendChild(style);
    syncFgFullscreen(record);
  }

  function hideOriginalVideo(record) {
    record.savedOpacity ??= {
      value: record.video.style.getPropertyValue('opacity'),
      priority: record.video.style.getPropertyPriority('opacity'),
    };
    record.video.style.setProperty('opacity', '0', 'important');
  }

  async function updateFgViewport(force = false) {
    if (!sdkObject) return;
    // Read the latest rectangle after any outstanding host call completes.
    while (viewportRequest) await viewportRequest;
    if (resetting) return;
    const record = active;
    const layout = fgViewport(record);
    if (!force && layout === lastFgViewport) return;
    viewportRequest = Promise.resolve().then(() => sdkObject.viewport(layout)).then(() => {
      lastFgViewport = layout;
    }, error => {
      if (record !== active || !layout || layout !== fgViewport(record)) return;
      record.fgError = fgName() + ' 视频区域不可用：' + (error?.message || error);
      applyGeometry(record, geometry(record));
    }).finally(() => { viewportRequest = null; });
    await viewportRequest;
  }

  function restoreVideo(record) {
    audioSync.bypass(record.video);
    if (record.underlay) {
      restoreFgFullscreen(record.underlay);
      for (const [element, name] of record.underlay.classes) element.classList.remove(name);
      record.underlay.style.remove();
      record.underlay = null;
    }
    if (record.savedOpacity) {
      const { value, priority } = record.savedOpacity;
      if (value) record.video.style.setProperty('opacity', value, priority);
      else record.video.style.removeProperty('opacity');
      record.savedOpacity = null;
    }
    record.canvas?.remove();
    record.output?.close?.();
    record.canvas = null;
    record.output = null;
    record.outputEffects = 0;
    record.nativeOutput = false;
  }

  function releaseBuffer(buffer) {
    if (buffer) webview.releaseBuffer(buffer);
  }

  function finish(frame) {
    clearTimeout(frame.timeout);
    if (inflight.get(frame.sequence) === frame) inflight.delete(frame.sequence);
  }

  function freeSlot(frame) {
    frame.slot.busy = false;
    if (availableChannel(frame.record, frame.channel)) pump(frame.record);
  }

  function retireFrame(frame) {
    finish(frame);
    // releaseBuffer() must finish before native code can overwrite this slot's output.
    Promise.resolve().then(() => sdkObject.release(frame.channel.generation, frame.sequence, frame.slot.index))
      .then(() => freeSlot(frame)).catch(error => {
        if (availableChannel(frame.record, frame.channel)) reportFailure(frame.record, error);
      });
  }

  function resetTransport() {
    if (!sdkObject || resetting) return;
    resetting = Promise.resolve(viewportRequest).then(() => sdkObject.reset()).catch(() => {}).finally(() => {
      lastFgViewport = '';
      resetting = null;
      if (active) pump(active);
    });
  }

  function releaseInput(slot) {
    const buffer = slot.buffer;
    slot.pixels = null;
    slot.buffer = null;
    releaseBuffer(buffer);
  }

  function closeChannel(record, reset) {
    const channel = record.channel;
    if (!channel) return;
    record.channel = null;
    metrics.length = 0;
    for (const frame of inflight.values()) if (frame.channel === channel) finish(frame);
    clearTimeout(channel.timeout);
    channel.closed = true;
    // copyTo() may still be using the destination after a resize or toggle.
    for (const slot of channel.slots) if (capturing !== slot) releaseInput(slot);
    if (reset) resetTransport();
  }

  function cancelResize(record) {
    clearTimeout(record.resizeTimer);
    record.resizeTimer = 0;
    record.resizeKey = record.resizeDeadline = null;
  }

  function invalidate(record) {
    cancelResize(record);
    record.pendingFrame = false;
    restoreVideo(record);
    closeChannel(record, true);
  }

  function detachVideo() {
    if (!active) return;
    const record = active;
    active = null;
    if (record.callback !== null) record.video.cancelVideoFrameCallback(record.callback);
    resizeObserver.disconnect();
    videoStyleObserver.disconnect();
    invalidate(record);
    void updateFgViewport(true);
  }

  function updatePresentation(record, next) {
    const previous = record.geometry;
    record.geometry = next;
    if (!next) return;
    if (record.canvas && previous.layoutKey !== next.layoutKey) Object.assign(record.canvas.style, next.layout);
    if (previous.viewport !== next.viewport) void updateFgViewport();
  }

  function applyGeometry(record, next, resizeSettled = false) {
    const previous = record.geometry;
    if (previous?.processingKey === next?.processingKey) {
      cancelResize(record);
      updatePresentation(record, next);
      return;
    }
    if (!resizeSettled && record.channel && previous && next &&
        (previous.effects & EFFECT_XESS_FG) && previous.vsrAvailable && next.vsrAvailable &&
        previous.w === next.w && previous.h === next.h && previous.order === next.order &&
        (previous.effects & ~EFFECT_VSR) === (next.effects & ~EFFECT_VSR)) {
      // Continue presenting into the new rectangle while a fullscreen resize
      // settles. Coalesce changes to the VSR output size during the transition.
      const { layout, layoutKey, surface, viewport } = next;
      updatePresentation(record, { ...previous, layout, layoutKey, surface, viewport });
      if (record.resizeKey !== next.processingKey) {
        clearTimeout(record.resizeTimer);
        const now = performance.now();
        record.resizeDeadline ??= now + FG_RESIZE_MAX_WAIT;
        record.resizeKey = next.processingKey;
        record.resizeTimer = setTimeout(() => {
          if (record !== active || !usable(record) || !canProcess()) {
            cancelResize(record);
            return;
          }
          const latest = geometry(record);
          applyGeometry(record, latest,
            latest?.processingKey === record.resizeKey || performance.now() >= record.resizeDeadline);
        }, Math.max(0, Math.min(FG_RESIZE_SETTLE, record.resizeDeadline - now)));
      }
      return;
    }
    invalidate(record);
    record.geometry = next;
    updateLabels();
  }

  function usable(record) {
    const video = record.video;
    return video.isConnected && video.parentElement === record.parent && video.currentSrc === record.url &&
      video.matches(VIDEO_SELECTOR) && !video.paused && !video.ended && !video.seeking && video.readyState >= 2;
  }

  function refreshVideo() {
    if (!canProcess()) {
      detachVideo();
      return;
    }
    if (active && usable(active)) {
      scheduleFrame(active);
      return;
    }
    const video = currentVideo(true);
    detachVideo();
    if (!video || typeof video.requestVideoFrameCallback !== 'function') return;
    frameError = '';
    captureMethod = null;
    active = {
      video, parent: video.parentElement, url: video.currentSrc,
      callback: null, retryAt: 0, busySince: null, pendingFrame: false,
      geometry: null, resizeTimer: 0, resizeKey: null, resizeDeadline: null, channel: null,
      transfer: undefined, transferProbeAt: 0, vsrError: '', hdrError: '', dlssError: '', fgError: '',
      capture: null, input: null, canvasCapture: false, canvas: null, output: null, outputEffects: 0, savedOpacity: null,
    };
    resizeObserver.observe(video);
    resizeObserver.observe(active.parent);
    videoStyleObserver.observe(video, { attributes: true, attributeFilter: ['style', 'class'] });
    videoStyleObserver.observe(active.parent, { attributes: true, attributeFilter: ['data-xgfill'] });
    scheduleFrame(active);
  }

  function scheduleFrame(record) {
    if (record !== active || record.callback !== null || !canProcess()) return;
    record.callback = record.video.requestVideoFrameCallback((_, metadata) => {
      record.callback = null;
      if (record !== active) return;
      if (!canProcess() || !usable(record)) {
        detachVideo();
        return;
      }
      // Coalesce notifications while NGX works; do not queue old decoded frames.
      record.pendingFrame = true;
      record.sourceFrame = metadata?.presentedFrames ?? ((record.sourceFrame || 0) + 1);
      record.mediaTime = Number.isFinite(metadata?.mediaTime) ? metadata.mediaTime : record.video.currentTime;
      scheduleFrame(record);
      pump(record);
    });
  }

  function availableChannel(record, channel) {
    return record === active && record.channel === channel;
  }

  function reportFailure(record, error) {
    invalidate(record);
    if (error.name === 'SecurityError') {
      record.retryAt = Infinity;
      frameError = '当前视频不允许读取像素，已使用普通播放';
    } else {
      record.retryAt = performance.now() + 1500;
      frameError = error.message + '，已使用普通播放';
    }
    updateLabels();
  }

  function retryBusy(record) {
    const now = performance.now();
    record.pendingFrame = true;
    record.retryAt = now + 20;
    record.busySince ??= now;
    if (now - record.busySince > 250) restoreVideo(record);
  }

  function isBusy(error) {
    return /E_PENDING|8000000a|-2147483638|2147483658/i.test(
      `${error?.message ?? error} ${error?.code ?? ''}`);
  }

  async function configure(record, dimensions) {
    const { w, h, outW, outH, effects, order } = dimensions;
    const channel = { generation: ++generation, sequence: 0, configured: false,
      slots: Array.from({ length: FRAME_SLOTS }, (_, index) => ({ index, buffer: null, pixels: null, busy: false })),
      dimensions, timeout: 0, closed: false, presentedSequence: 0 };
    record.channel = channel;
    channel.timeout = setTimeout(() => {
      if (availableChannel(record, channel)) reportFailure(record, new Error('SDK 共享输入等待超时'));
    }, SHARED_TIMEOUT);
    try {
      if (effects & EFFECT_XESS_FG) {
        sdk();
        await updateFgViewport(true);
        if (!availableChannel(record, channel)) return;
      }
      const accepted = Number(await sdk().configure(channel.generation, w, h, outW, outH, effects, order));
      if (!availableChannel(record, channel)) return;
      if (accepted === 0) {
        closeChannel(record, false);
        retryBusy(record);
        return;
      }
      if (accepted !== 1) throw new Error('SDK 共享输入未接受');
      // Only the original player's local media proxy is accepted natively.
      // Its time is still driven by rVFC/audio; the native decoder supplies GPU
      // surfaces instead of transporting RGBA bytes through WebView2.
      channel.gpuInput = Number(await sdk().source(channel.generation, record.url)) === 1;
      if (!availableChannel(record, channel)) return;
      channel.configured = true;
      if (channel.slots.every(slot => slot.pixels)) clearTimeout(channel.timeout);
      pump(record);
    } catch (error) {
      if (!availableChannel(record, channel)) return;
      if (isBusy(error)) {
        closeChannel(record, false);
        retryBusy(record);
      } else {
        reportFailure(record, new Error('SDK 共享输入不可用：' + (error?.message || error)));
      }
    }
  }

  function videoFrame(record) {
    return new VideoFrame(record.video, { timestamp: Math.round(record.video.currentTime * 1e6) });
  }

  function updateTransfer(record, transfer, frame) {
    // Windows NV12/8-bit BT.709 decoding can leave only the transfer field unspecified.
    if (transfer == null && ['NV12', 'I420', 'I420A', 'I422', 'I444'].includes(frame?.format) &&
        frame.colorSpace?.primaries === 'bt709' && frame.colorSpace?.matrix === 'bt709') transfer = 'bt709';
    if (transfer === record.transfer) return;
    record.transfer = transfer;
    record.vsrError = record.hdrError = record.dlssError = record.fgError = '';
    // Never replace PQ/HLG or unclassified video with an SDR readback path.
    applyGeometry(record, geometry(record));
    updateLabels();
  }

  function probeTransfer(record) {
    record.transferProbeAt = performance.now() + 500;
    if (typeof VideoFrame !== 'function') {
      updateTransfer(record, null);
      return;
    }
    let source;
    try {
      source = videoFrame(record);
      updateTransfer(record, source.colorSpace?.transfer ?? null, source);
    } catch (error) {
      if (error?.name === 'TypeError' || error?.name === 'NotSupportedError') updateTransfer(record, null);
      else throw error;
    } finally {
      source?.close();
    }
  }

  async function capturePixels(record, channel, slot) {
    if (channel.gpuInput) {
      slot.timestampMs = Math.max(0, Math.round((record.mediaTime ?? record.video.currentTime) * 1000));
      return 'native-d3d11';
    }
    const { w, h } = channel.dimensions;
    const source = videoFrame(record);
    slot.timestampMs = Math.max(0, Math.round(source.timestamp / 1000));
    try {
      updateTransfer(record, source.colorSpace?.transfer ?? null, source);
      if (channel.closed || !isSdrTransfer(record.transfer)) return null;
      if (!record.canvasCapture && source.visibleRect?.width === w && source.visibleRect?.height === h &&
          typeof source.copyTo === 'function') {
        try {
          await source.copyTo(slot.pixels, {
            format: 'RGBA', colorSpace: 'srgb', layout: [{ offset: 0, stride: w * 4 }],
          });
          return 'video-frame';
        } catch (error) {
          if (error?.name !== 'TypeError' && error?.name !== 'NotSupportedError') throw error;
        }
      }
      if (channel.closed) return null;
      record.canvasCapture = true;
      if (!record.capture) {
        record.capture = document.createElement('canvas');
        record.input = record.capture.getContext('2d', { alpha: false, willReadFrequently: true });
        if (!record.input) throw new Error('无法读取原始视频帧');
      }
      if (record.capture.width !== w || record.capture.height !== h) {
        record.capture.width = w;
        record.capture.height = h;
      }
      // Draw the same checked VideoFrame even if the video advanced during copyTo().
      record.input.drawImage(source, 0, 0, w, h);
      slot.pixels.set(record.input.getImageData(0, 0, w, h).data);
      return 'canvas';
    } finally {
      source.close();
    }
  }

  function inputMapping(channel, slot, buffer) {
    const { w, h, outW, outH, effects, order } = channel.dimensions;
    if (buffer.byteLength !== INPUT_HEADER + w * h * 4) throw new Error('SDK 共享输入尺寸不匹配');
    const header = new DataView(buffer, 0, INPUT_HEADER);
    [MAGIC, PROTOCOL, w, h, outW, outH, effects, order].forEach((value, i) => header.setUint32(i * 4, value, true));
    slot.pixels = new Uint8Array(buffer, INPUT_HEADER);
    slot.buffer = buffer;
    if (channel.configured && channel.slots.every(slot => slot.pixels)) clearTimeout(channel.timeout);
  }

  function readFrame(buffer, dimensions) {
    const { outW, outH, effects } = dimensions;
    if (buffer.byteLength < OUTPUT_HEADER) throw new Error('SDK 返回的帧长度不匹配');
    const header = new DataView(buffer, 0, OUTPUT_HEADER);
    const hdr = !!(effects & EFFECT_HDR);
    const nativeOnly = !!(effects & EFFECT_XESS_FG) && header.getUint32(16, true) === PIXEL_NATIVE_SURFACE;
    if (buffer.byteLength !== OUTPUT_HEADER + (nativeOnly ? 0 : outW * outH * 4)) throw new Error('SDK 返回的帧长度不匹配');
    if (header.getUint32(0, true) !== MAGIC || header.getUint32(4, true) !== PROTOCOL ||
        header.getUint32(8, true) !== outW || header.getUint32(12, true) !== outH ||
        header.getUint32(16, true) !== (nativeOnly ? PIXEL_NATIVE_SURFACE : hdr ? PIXEL_RGB10A2_PQ : PIXEL_RGBA8) ||
        header.getUint32(20, true) !== effects) {
      throw new Error('SDK 返回的帧协议、尺寸或像素格式不匹配');
    }
    if (nativeOnly) return null;
    return hdr ? new Uint8Array(buffer, OUTPUT_HEADER) :
      new ImageData(new Uint8ClampedArray(buffer, OUTPUT_HEADER), outW, outH);
  }

  function configureHdrCanvas(canvas, device, colorSpace) {
    const context = canvas.getContext('webgpu');
    if (!context || typeof context.getConfiguration !== 'function') throw new Error('WebGPU 画布不可用');
    try {
      context.configure({ device, format: HDR_FORMAT, colorSpace,
        toneMapping: { mode: 'extended' }, alphaMode: 'opaque' });
      const actual = context.getConfiguration();
      if (actual?.format !== HDR_FORMAT || actual?.toneMapping?.mode !== 'extended' ||
          actual?.colorSpace !== colorSpace) throw new Error('WebGPU 未启用扩展动态范围');
      return context;
    } catch (error) {
      context.unconfigure();
      throw error;
    }
  }

  async function createHdrGpu() {
    const adapter = await window.navigator?.gpu?.requestAdapter({ powerPreference: 'high-performance' });
    if (!adapter) throw new Error('WebGPU 适配器不可用');
    const device = await adapter.requestDevice();
    try {
      let colorSpace, lastError;
      for (const candidate of HDR_COLOR_SPACES) {
        const canvas = document.createElement('canvas');
        canvas.width = canvas.height = 1;
        let probe, error;
        device.pushErrorScope('validation');
        try {
          probe = configureHdrCanvas(canvas, device, candidate);
          probe.getCurrentTexture().createView();
        } catch (cause) {
          error = cause;
        } finally {
          probe?.unconfigure();
          const validation = await device.popErrorScope();
          if (validation) error = new Error(validation.message);
        }
        if (!error) {
          colorSpace = candidate;
          break;
        }
        lastError = error;
      }
      if (!colorSpace) throw lastError;
      const shader = device.createShaderModule({ code: `
        struct Display { whiteNits: f32 }
        @group(0) @binding(0) var video: texture_2d<f32>;
        @group(0) @binding(1) var<uniform> display: Display;
        @vertex fn vertexMain(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
          let corners = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
          return vec4(corners[i], 0.0, 1.0);
        }
        ${colorSpace === 'srgb' ? `
        // Older WebView2 canvases expect sRGB encoding, including the extended HDR range.
        fn linearToSrgb(linear: vec3<f32>) -> vec3<f32> {
          let magnitude = abs(linear);
          let encoded = select(12.92 * magnitude,
              1.055 * pow(magnitude, vec3(1.0 / 2.4)) - vec3(0.055),
              magnitude > vec3(0.0031308));
          return sign(linear) * encoded;
        }` : ''}
        @fragment fn pixelMain(@builtin(position) p: vec4<f32>) -> @location(0) vec4<f32> {
          let pq = textureLoad(video, vec2<i32>(p.xy), 0).rgb;
          // ST 2084 EOTF, BT.2020 -> linear sRGB, then relative to the display's SDR white.
          let e = pow(pq, vec3(32.0 / 2523.0));
          let nits = 10000.0 * pow(max(e - vec3(3424.0 / 4096.0), vec3(0.0)) /
              (vec3(2413.0 / 128.0) - (2392.0 / 128.0) * e), vec3(16384.0 / 2610.0));
          let srgb = vec3(dot(nits, vec3(1.660491, -0.587641, -0.072850)),
                          dot(nits, vec3(-0.124550, 1.132900, -0.008349)),
                          dot(nits, vec3(-0.018151, -0.100579, 1.118730)));
          return vec4(${colorSpace === 'srgb' ? 'linearToSrgb(srgb / display.whiteNits)' :
            'srgb / display.whiteNits'}, 1.0);
        }` });
      const pipeline = await device.createRenderPipelineAsync({ layout: 'auto',
        vertex: { module: shader, entryPoint: 'vertexMain' },
        fragment: { module: shader, entryPoint: 'pixelMain', targets: [{ format: HDR_FORMAT }] } });
      const white = device.createBuffer({ size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
      return { device, pipeline, white, colorSpace, lastWhite: null };
    } catch (error) {
      device.destroy();
      throw error;
    }
  }

  function disableHdrGpu(renderer, error) {
    if (!renderer || disposed || hdrGpu !== renderer) return;
    hdrCapabilityError = error?.message || 'WebGPU HDR 呈现不可用';
    hdrGpu = null;
    prefsChanged();
    renderer.device.destroy();
  }

  function ensureHdrGpu() {
    if (!hdrRequested() || !hdrRange?.matches || hdrGpu || hdrProbe || hdrCapabilityError) return;
    hdrProbe = createHdrGpu().then(renderer => {
      if (disposed) {
        renderer.device.destroy();
        return;
      }
      hdrGpu = renderer;
      renderer.device.lost.then(info => disableHdrGpu(renderer, info));
      renderer.device.addEventListener('uncapturederror', event => disableHdrGpu(renderer, event.error));
    }).catch(error => {
      hdrCapabilityError = error?.message || 'WebGPU HDR 呈现不可用';
    }).finally(() => {
      hdrProbe = null;
      prefsChanged();
    });
  }

  function hdrOutput(canvas, w, h) {
    const renderer = hdrGpu;
    if (!renderer || !hdrRange?.matches) throw new Error('HDR 显示条件已改变');
    const { device, pipeline, white } = renderer;
    const context = configureHdrCanvas(canvas, device, renderer.colorSpace);
    let texture;
    try {
      texture = device.createTexture({ size: [w, h], format: 'rgb10a2unorm',
        usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING });
      const bindings = device.createBindGroup({ layout: pipeline.getBindGroupLayout(0), entries: [
        { binding: 0, resource: texture.createView() },
        { binding: 1, resource: { buffer: white } },
      ] });
      return {
        draw(pixels) {
          const whiteNits = hdrSdrWhiteNits();
          if (whiteNits !== renderer.lastWhite) {
            device.queue.writeBuffer(white, 0, Float32Array.of(whiteNits));
            renderer.lastWhite = whiteNits;
          }
          device.queue.writeTexture({ texture }, pixels, { bytesPerRow: w * 4, rowsPerImage: h }, [w, h]);
          const encoder = device.createCommandEncoder();
          const pass = encoder.beginRenderPass({ colorAttachments: [{
            view: context.getCurrentTexture().createView(), loadOp: 'clear', storeOp: 'store',
            clearValue: { r: 0, g: 0, b: 0, a: 1 },
          }] });
          pass.setPipeline(pipeline);
          pass.setBindGroup(0, bindings);
          pass.draw(3);
          pass.end();
          device.queue.submit([encoder.finish()]);
        },
        close() { context.unconfigure(); texture.destroy(); },
      };
    } catch (error) {
      context.unconfigure();
      texture?.destroy();
      throw error;
    }
  }

  function drawFrame(record, dimensions, frame) {
    const { w, h, outW, outH, effects } = dimensions;
    const hdr = !!(effects & EFFECT_HDR);
    if (effects & EFFECT_XESS_FG) {
      // Present has already accepted the complete processed texture. Drawing
      // its CPU readback into a second canvas would reintroduce a delayed image
      // under translucent comments/controls, especially with NR enabled.
      enableFgUnderlay(record);
      hideOriginalVideo(record);
      record.nativeOutput = true;
      record.outputEffects = effects;
      presentedFrames++;
      if (hdr) hdrPresentedFrames++;
      sizes = { input: [w, h], output: [outW, outH] };
      return;
    }
    const draw = output => hdr ? output.draw(frame) : output.putImageData(frame, 0, 0);
    if (!record.canvas) {
      const canvas = document.createElement('canvas');
      canvas.setAttribute('data-hg-vsr-sdk-canvas', '');
      canvas.setAttribute('aria-hidden', 'true');
      Object.assign(canvas.style, record.geometry.layout);
      canvas.width = outW;
      canvas.height = outH;
      const output = hdr ? hdrOutput(canvas, outW, outH) : canvas.getContext('2d', { alpha: false });
      if (!output) throw new Error('无法显示 SDK 输出');
      try {
        draw(output);
        record.video.insertAdjacentElement('afterend', canvas);
      } catch (error) {
        output.close?.();
        canvas.remove();
        throw error;
      }
      record.canvas = canvas;
      record.output = output;
      record.outputEffects = effects;
      hideOriginalVideo(record);
    } else {
      draw(record.output);
    }
    presentedFrames++;
    if (hdr) hdrPresentedFrames++;
    sizes = { input: [w, h], output: [outW, outH] };
  }

  function pump(record) {
    const now = performance.now();
    if (record !== active || !record.pendingFrame || !canProcess() ||
        !usable(record) || capturing || resetting || now < record.retryAt) return;
    if (record.transfer === undefined || (!record.geometry && now >= record.transferProbeAt)) {
      try {
        probeTransfer(record);
      } catch (error) {
        reportFailure(record, error);
        return;
      }
    }
    if (!record.geometry) return;
    if (!record.channel) {
      void configure(record, record.geometry);
    } else if (record.channel.configured) {
      const slot = record.channel.slots.find(slot => slot.pixels && !slot.busy);
      if (!slot) return;
      record.pendingFrame = false;
      void submitFrame(record, record.channel, slot);
    }
  }

  async function submitFrame(record, channel, slot) {
    const frame = { record, channel, slot, sequence: ++channel.sequence,
      sourceFrame: record.sourceFrame, timeout: 0 };
    const start = performance.now();
    slot.busy = true;
    inflight.set(frame.sequence, frame);
    const timeout = (channel.gpuInput || (channel.dimensions.effects & (EFFECT_DLSS | EFFECT_XESS_FG))) && channel.sequence === 1 ? 30000 : SHARED_TIMEOUT;
    frame.timeout = setTimeout(() => {
      if (inflight.get(frame.sequence) === frame) reportFailure(record, new Error('SDK 帧处理超时'));
    }, timeout);
    try {
      capturing = slot;
      try {
        frame.captureMethod = await capturePixels(record, channel, slot);
      } finally {
        capturing = null;
        if (channel.closed) releaseInput(slot);
      }
      if (inflight.get(frame.sequence) !== frame) {
        if (active) pump(active);
        return;
      }
      if (!canProcess() || !usable(record) || !frame.captureMethod) {
        detachVideo();
        return;
      }
      frame.submittedAt = performance.now();
      frame.captureMs = frame.submittedAt - start;
      frame.timestampMs = slot.timestampMs >>> 0;
      const method = frame.captureMethod === 'native-d3d11' ? 'submitGpu' : 'submit';
      const accepted = Number(await sdk()[method](channel.generation, frame.sequence,
        frame.timestampMs, (frame.sourceFrame || frame.sequence) >>> 0, slot.index,
        Math.max(0, Math.round(record.video.currentTime * 1000)) >>> 0,
        Math.max(1, Math.min(64000, Math.round((record.video.playbackRate || 1) * 1000)))));
      if (inflight.get(frame.sequence) !== frame) return;
      if (accepted === 1) {
        record.busySince = null;
        pump(record); // Capture the next decoded frame while this slot is processed/presented.
      } else if (accepted === 0) {
        finish(frame);
        retryBusy(record);
        freeSlot(frame);
      } else {
        reportFailure(record, new Error('SDK 未接受视频帧'));
      }
    } catch (error) {
      if (availableChannel(record, channel) && inflight.get(frame.sequence) === frame) {
        if (isBusy(error)) {
          finish(frame);
          retryBusy(record);
          freeSlot(frame);
        } else {
          reportFailure(record, error instanceof Error ? error : new Error(String(error)));
        }
      } else if (active) {
        pump(active);
      }
    }
  }

  function trimMetrics(now) {
    while (metrics.length && metrics[0].time < now - MEASUREMENT_WINDOW) metrics.shift();
  }

  function publishMetrics() {
    const channel = active?.channel;
    if (!sdkObject || !channel?.configured || !canProcess() || metricsRequest) return;
    const now = performance.now();
    trimMetrics(now);
    const elapsed = metrics.length > 1 ? metrics.at(-1).time - metrics[0].time : 0;
    const fps = elapsed > 0 && now - metrics.at(-1).time < 1000 ? (metrics.length - 1) * 1000 / elapsed : 0;
    const averageUs = key => {
      const values = metrics.map(sample => sample[key]).filter(Number.isFinite);
      return values.length ? Math.min(0x7fffffff, Math.round(1000 * values.reduce((a, b) => a + b, 0) / values.length)) : 0;
    };
    metricsRequest = Promise.resolve().then(() => sdkObject.metrics(channel.generation, presentedFrames >>> 0,
      Math.round(fps * 100), averageUs('captureMs'), averageUs('presentMs'), averageUs('roundTripMs'), averageUs('nativeMs')))
      .catch(() => {}).finally(() => { metricsRequest = null; });
  }

  function onSharedBuffer(event) {
    const info = event.additionalData;
    if (info?.bridge !== SHARED_BRIDGE) return;
    const candidate = info.kind === 'frame' ? inflight.get(info.sequence) : null;
    const frame = candidate?.channel.generation === info.generation && candidate.slot.index === info.slot ? candidate : null;
    const record = active;
    const channel = record?.channel;
    const slot = Number.isInteger(info.slot) ? channel?.slots[info.slot] : null;
    const input = info.kind === 'input' && channel?.generation === info.generation && slot && !slot.buffer;
    let buffer;
    let retain = false;
    try {
      buffer = event.getBuffer();
      if (!canProcess() || !record || !usable(record)) return;
      if (input) {
        inputMapping(channel, slot, buffer);
        retain = true;
      } else if (frame && frame.record === record) {
        if (frame.sequence <= channel.presentedSequence) return;
        if (info.inputFallback) {
          channel.gpuInput = false;
          record.pendingFrame = true;
          queueMicrotask(() => pump(record));
          return;
        }
        const dimensions = frame.channel.dimensions;
        if (info.result !== 0) {
          const errors = {
            [EFFECT_VSR]: ['vsrError', 'RTX VSR SDK'],
            [EFFECT_HDR]: ['hdrError', 'RTX HDR SDK'],
            [EFFECT_DLSS]: ['dlssError', 'DLSS 5 神经渲染'],
            [EFFECT_XESS_FG]: ['fgError', fgName()],
          };
          const stage = errors[info.failedEffect];
          if (stage && (dimensions.effects & info.failedEffect)) {
            const code = (info.effectResult >>> 0).toString(16);
            const reason = info.failedEffect === EFFECT_DLSS && info.effectResult === 0xBAD00001 ?
              '当前 GPU、驱动或 NGX 运行时不支持此功能' : '处理失败';
            record[stage[0]] = stage[1] + '：' + reason + '（0x' + code + '）';
            applyGeometry(record, geometry(record));
            updateLabels();
            return;
          }
          throw new Error('SDK 帧处理失败（0x' + (info.result >>> 0).toString(16) + '）');
        }
        const start = performance.now();
        const first = !record.canvas && !record.nativeOutput;
        const pixels = readFrame(buffer, dimensions);
        if ((dimensions.effects & EFFECT_XESS_FG) && info.nativeReady === false) return;
        try {
          drawFrame(record, dimensions, pixels);
          channel.presentedSequence = frame.sequence;
          synchronizeAudio(record, frame, info);
        } catch (error) {
          if (!(dimensions.effects & EFFECT_HDR)) throw error;
          disableHdrGpu(hdrGpu, error);
          return;
        }
        captureMethod = frame.captureMethod;
        const time = performance.now();
        metrics.push({ time, captureMs: frame.captureMs, presentMs: time - start,
          roundTripMs: start - frame.submittedAt,
          nativeMs: Number.isFinite(info.processingMs) ? info.processingMs : null });
        trimMetrics(time);
        if (first || frameError) {
          frameError = '';
          updateLabels();
        }
      }
    } catch (error) {
      if (input || frame?.record === record) reportFailure(record, error);
    } finally {
      // putImageData/writeTexture consume the view synchronously; no GPU work retains the mapping.
      if (!retain) releaseBuffer(buffer);
      if (info.kind === 'frame' && Number.isInteger(info.slot) && sdkObject) {
        if (frame) retireFrame(frame);
        else Promise.resolve().then(() => sdkObject.release(info.generation, info.sequence, info.slot)).catch(() => {});
      }
    }
    if (record && (input || frame?.record === record)) pump(record);
  }

  function bridgeStatus() {
    if (!connected) return '原生桥未连接，使用普通播放';
    if (native?.nvidiaFound === false) return '未发现可用的 NVIDIA 适配器';
    if (!hostSdk() || !sharedAvailable) return 'SDK 共享帧接口不可用，使用普通播放';
    return '';
  }

  function sourceStatus() {
    if (isHdrTransfer(active?.transfer)) return '原生 HDR 片源，保留原视频呈现';
    if (active?.transfer === null) return '未识别片源传递函数，保留原视频呈现';
    if (!active && document.querySelector('.stage hg-soft-video')) return '当前使用软解画布，未启用 SDK';
    return '';
  }

  function statusText() {
    if (!prefs) return '等待播放器初始化';
    if (!requested()) return 'RTX VSR SDK 已关闭';
    const bridge = bridgeStatus();
    if (bridge) return bridge;
    if (native.fallbackDisabled) return '增强调用失败，已回退普通呈现；可重新开关重试';
    if (active?.outputEffects & EFFECT_VSR) return 'nvngx_vsr.dll 正在处理视频帧';
    if (active?.vsrError) return active.vsrError;
    if (frameError) return frameError;
    const source = sourceStatus();
    if (source) return source;
    if (isSdrTransfer(active?.transfer) && !(active.geometry?.effects & EFFECT_VSR)) return '当前显示尺寸无需放大';
    return native.sdkLoaded === false ? '等待加载 nvngx_vsr.dll' : '等待 SDK 输出视频帧';
  }

  function hdrStatusText() {
    if (!prefs) return '等待播放器初始化';
    if (!hdrRequested()) return 'RTX HDR SDK 已关闭';
    if (!hdrRange?.matches) return '当前显示器未提供 HDR 呈现，请检查 Windows HDR 设置';
    if (hdrCapabilityError) return 'HDR 画布不可用：' + hdrCapabilityError;
    if (!hdrGpu) return '正在检查 WebGPU HDR 呈现能力';
    const bridge = bridgeStatus();
    if (bridge) return bridge;
    if (active?.outputEffects & EFFECT_HDR) return 'nvngx_truehdr.dll 正在转换 SDR 视频帧';
    if (active?.hdrError) return active.hdrError;
    if (frameError) return frameError;
    const source = sourceStatus();
    if (source) return source;
    return native.hdrSdkLoaded === false ? '等待加载 nvngx_truehdr.dll' : '等待 SDK 输出 HDR 视频帧';
  }

  function motionStatusText() {
    return native?.motionWidth && native?.motionHeight ?
      '；光流输入 ' + (native.motionAfterVsr ? 'VSR 后 ' : '原始 ') + native.motionWidth + '×' + native.motionHeight : '';
  }

  function dlssStatusText() {
    if (!prefs) return '等待播放器初始化';
    if (!dlssRequested()) return 'DLSS 5 已关闭';
    if (!connected) return bridgeStatus();
    if (!native?.dlssRuntimePresent) return '缺少 nvngx_dlssnr.dll，此节点已跳过';
    const bridge = bridgeStatus();
    if (bridge) return bridge;
    if (active?.outputEffects & EFFECT_DLSS) return 'DLSS 5 正在处理视频帧' +
      (native?.nrWidth && native?.nrHeight ? '；推理 ' + native.nrWidth + '×' + native.nrHeight : '') +
      (dlssParameters().useMotion ? motionStatusText() : '') +
      (nrPerformanceParameters().reuseLevel ? '；复用 ' + (native?.nrReused ?? 0) + ' 帧' : '');
    if (active?.dlssError) return active.dlssError;
    const source = sourceStatus();
    if (source) return source;
    return frameError || '等待 NGX 初始化 DLSS 5';
  }

  function updateLabels() {
    const labels = [['[data-hg-vsr-status]', statusText()], ['[data-hg-hdr-status]', hdrStatusText()],
      ['[data-hg-dlss-status]', dlssStatusText()], ['[data-hg-xess-fg-status]', xessFgStatusText()]];
    const audio = audioSync.state(active?.video);
    const effects = active?.outputEffects || 0;
    const label = effects & EFFECT_XESS_FG ? 3 : effects & EFFECT_DLSS ? 2 : effects & EFFECT_VSR ? 0 : 1;
    if (effects && audio.state === 'active') labels[label][1] += '；音频补偿 ' + Math.round(audio.audioDelayMs) + ' ms';
    else if (effects && audio.state === 'error') labels[label][1] += '；音频同步：' + audio.error;
    for (const [selector, text] of labels) {
      document.querySelectorAll(selector).forEach(element => {
        if (element.textContent !== text) element.textContent = text;
      });
    }
  }

  function xessFgStatusText() {
    if (!prefs) return '等待播放器初始化';
    if (!xessFgRequested()) return '视频插帧已关闭';
    const bridge = bridgeStatus();
    if (bridge) return bridge;
    if (!hasFrameGenerationRuntime()) return frameGenerationParameters().backend ? '缺少 nvfg 目录中的 Maxine VFX 运行时' : '缺少 libxess_fg.dll 或 libxell.dll';
    if (active?.fgError) return active.fgError;
    if (frameGenerationParameters().backend) {
      if (native?.nvfgFailures && native.nvfgPresentResult) return 'NVFG 处理失败（CUDA ' + native.nvfgCudaResult + ' / SDK ' + native.nvfgResult + '）';
      if (active?.outputEffects & EFFECT_XESS_FG) return 'Maxine NVFG ' + frameGenerationParameters().multiplier + '× 原生呈现；内部光流';
    }
    if (active?.outputEffects & EFFECT_XESS_FG) {
      const desired=frameGenerationParameters().xessMultiplier;
      const actual=native?.xessFgEffectiveMultiplier ?? 2;
      return 'XeSS FG ' + actual + '× 原生呈现' + (desired!==actual ? '（请求 ' + desired + '×）' : '') +
        '；矢量：' + (motionSource() ? 'AMDOF（质量）' : '快速估算') + motionStatusText();
    }
    const source = sourceStatus();
    if (source) return source;
    if (active && !active.geometry?.surface) return '当前视频布局不支持原生补帧呈现';
    return frameError || '等待 ' + fgName() + ' 初始化';
  }

  async function synchronize() {
    clearTimeout(timer);
    timer = 0;
    if (disposed || !prefs || statusRequest) return;
    const operation = makeRequest(1800);
    statusRequest = operation;
    try {
      const settings = selection();
      const changed = sent !== settings || !connected;
      const response = await request(changed ? '/state' : '/status',
        changed ? settings : undefined, 'text/plain', operation);
      if (!response.ok) throw new Error('Native bridge HTTP ' + response.status);
      const state = await response.json();
      if (disposed) return;
      native = state;
      sent = settings;
      connected = true;
    } catch (_) {
      connected = false;
      native = null;
      sent = null;
    } finally {
      operation.close();
      statusRequest = null;
      if (!disposed) {
        refreshVideo();
        if (active) applyGeometry(active, geometry(active));
        updateLabels();
        if (connected && sent !== selection()) prefsChanged();
        publishMetrics();
      }
    }
  }

  function prefsChanged() {
    if (disposed) return;
    const requestedHdr = hdrRequested();
    if (requestedHdr && !lastHdrRequest) hdrCapabilityError = '';
    lastHdrRequest = requestedHdr;
    ensureHdrGpu();
    if (!canProcess()) detachVideo();
    if (!requested() && !requestedHdr && !dlssRequested() && !xessFgRequested()) frameError = '';
    updateLabels();
    if (timer || statusRequest || (connected && sent === selection())) return;
    timer = setTimeout(synchronize, 0);
  }

  function hdrDisplayChanged() {
    if (hdrRange.matches) hdrCapabilityError = '';
    prefsChanged();
  }

  function setEnabled(value) {
    if (!prefs) return false;
    if (!disposed) {
      prefs.rtxVsr = !!value;
      prefsChanged();
    }
    return requested();
  }

  function controlNumber(input) {
    return typeof input === 'number' || (typeof input === 'string' && input.trim()) ? Number(input) : NaN;
  }

  function setParameters(value) {
    if (!prefs || disposed || !value || typeof value !== 'object') return false;
    const next = parameters();
    if ('qualityLevel' in value) {
      next.qualityLevel = controlNumber(value.qualityLevel);
      if (!validQuality(next.qualityLevel)) return false;
    }
    if ('modelStrength' in value) {
      next.modelStrength = controlNumber(value.modelStrength);
      if (!validStrength(next.modelStrength)) return false;
    }
    prefs.rtxVsrQualityLevel = next.qualityLevel;
    prefs.rtxVsrModelStrength = next.modelStrength;
    prefsChanged();
    return true;
  }

  function setHdrEnabled(value) {
    if (!prefs) return false;
    if (!disposed) {
      prefs.rtxHdr = !!value;
      prefsChanged();
    }
    return hdrRequested();
  }

  function setHdrParameters(value) {
    if (!prefs || disposed || !value || typeof value !== 'object') return false;
    const next = hdrParameters();
    for (const [key, , , min, max] of HDR_SETTINGS) {
      if (key in value) {
        next[key] = controlNumber(value[key]);
        if (!validHdrValue(next[key], min, max)) return false;
      }
    }
    for (const [key, preference] of HDR_SETTINGS) prefs[preference] = next[key];
    prefsChanged();
    return true;
  }

  function setPipelineOrder(value) {
    const order = controlNumber(value);
    if (!prefs || disposed || !validOrder(order)) return false;
    prefs.rtxPipelineOrder = order;
    prefsChanged();
    return true;
  }

  function setDlssEnabled(value) {
    if (!prefs || disposed) return false;
    prefs.rtxDlss = !!value;
    prefsChanged();
    return dlssRequested();
  }

  function setDlssParameters(value) {
    if (!prefs || disposed || !value || typeof value !== 'object') return false;
    const next = dlssParameters();
    for (const [key, , , valid] of DLSS_SETTINGS) {
      if (key in value) {
        next[key] = controlNumber(value[key]);
        if (!valid(next[key])) return false;
      }
    }
    for (const [key, preference] of DLSS_SETTINGS) prefs[preference] = next[key];
    prefsChanged();
    return true;
  }

  function setMotionSource(value) {
    const source = controlNumber(value);
    if (!prefs || disposed || (source !== 0 && source !== 1)) return false;
    prefs.rtxMotionSource = source;
    prefsChanged();
    return true;
  }

  function setXessFgEnabled(value) {
    if (!prefs || disposed) return false;
    prefs.xessFg = !!value;
    prefsChanged();
    if (!prefs.xessFg) void updateFgViewport(true);
    return xessFgRequested();
  }

  function setFrameGenerationParameters(value) {
    if (!prefs || disposed || !value || typeof value !== 'object') return false;
    const next = frameGenerationParameters();
    for (const [key, min, max] of [['backend',0,1],['multiplier',2,8],['quality',0,2],['sceneDetection',0,1],['xessMultiplier',2,6]]) {
      if (!(key in value)) continue;
      const number = controlNumber(value[key]);
      if (!Number.isInteger(number) || number < min || number > max) return false;
      next[key] = number;
    }
    prefs.rtxFgBackend = next.backend; prefs.rtxNvFgMultiplier = next.multiplier;
    prefs.rtxXessFgMultiplier = next.xessMultiplier;
    prefs.rtxNvFgQuality = next.quality; prefs.rtxNvFgSceneDetection = next.sceneDetection;
    prefsChanged();return true;
  }
  function setNrPerformanceParameters(value) {
    if (!prefs || disposed || !value || typeof value !== 'object') return false;
    const next=nrPerformanceParameters();
    if ('maxHeight' in value) {
      const number=controlNumber(value.maxHeight);
      if (![0,720,1080].includes(number)) return false;
      next.maxHeight=number;
    }
    if ('reuseLevel' in value) {
      const number=controlNumber(value.reuseLevel);
      if (!Number.isInteger(number) || number<0 || number>3) return false;
      next.reuseLevel=number;
    }
    prefs.rtxNrMaxHeight=next.maxHeight; prefs.rtxNrReuse=next.reuseLevel;
    prefsChanged(); return true;
  }

  function videoEvent(event) {
    if (!event.target.matches?.(VIDEO_SELECTOR)) return;
    if (['pause', 'waiting', 'seeking', 'ended', 'emptied', 'loadstart', 'error', 'ratechange', 'playing', 'seeked'].includes(event.type))
      audioSync.bypass(event.target);
    if (['pause', 'waiting', 'seeking', 'ended', 'emptied', 'loadstart', 'error', 'ratechange'].includes(event.type)) {
      if (active?.video === event.target) detachVideo();
      if (event.type === 'ratechange') refreshVideo();
    } else {
      if (event.type === 'resize' && active?.video === event.target) applyGeometry(active, geometry(active));
      refreshVideo();
    }
    updateLabels();
  }

  function refreshGeometry() {
    if (active && usable(active)) applyGeometry(active, geometry(active));
    refreshVideo();
  }

  function fullscreenChanged() {
    refreshGeometry();
    if (active) syncFgFullscreen(active);
  }

  function visibilityChanged() {
    if (document.hidden) detachVideo();
    else void synchronize();
  }

  function state() {
    const video = currentVideo(false);
    const box = video?.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const sdkRenderer = !!active?.canvas?.isConnected || !!active?.nativeOutput;
    trimMetrics(performance.now());
    const elapsed = metrics.length > 1 ? metrics.at(-1).time - metrics[0].time : 0;
    const average = key => {
      const values = metrics.map(value => value[key]).filter(Number.isFinite);
      return values.length ? +(values.reduce((a, b) => a + b, 0) / values.length).toFixed(2) : null;
    };
    return {
      version: BRIDGE_VERSION, requested: requested(), parameters: parameters(), nativeConnected: connected, native,
      message: statusText(), sdkRenderer, presentedFrames, inflight: inflight.size > 0 || !!capturing,
      pipelineSlots: FRAME_SLOTS, queuedFrames: inflight.size, sizes, captureMethod,
      hdrRequested: hdrRequested(), hdrParameters: hdrParameters(), hdrDisplayHigh: !!hdrRange?.matches,
      hdrPresentationSupported: hdrCapable(), hdrPresentedFrames, hdrMessage: hdrStatusText(),
      hdrCanvasColorSpace: hdrGpu?.colorSpace ?? null,
      hdrSdrWhiteNits: hdrSdrWhiteNits(), sourceTransfer: active?.transfer ?? null,
      effects: active?.outputEffects ?? 0,
      dlssRequested: dlssRequested(), dlssParameters: dlssParameters(), dlssMessage: dlssStatusText(),
      pipelineOrder: pipelineOrder(),
      motionSource: motionSource(), xessFgRequested: xessFgRequested(), xessFgMessage: xessFgStatusText(),
      frameGenerationParameters: frameGenerationParameters(),
      audioSync: audioSync.state(video),
      nrPerformanceParameters: nrPerformanceParameters(),
      presentedFps: sdkRenderer && elapsed > 0 ? +(1000 * (metrics.length - 1) / elapsed).toFixed(2) : 0,
      captureMs: average('captureMs'), presentMs: average('presentMs'),
      roundTripMs: average('roundTripMs'), nativeMs: average('nativeMs'),
      renderer: video ? 'native-video' :
        document.querySelector('.stage hg-soft-video') ? 'software-canvas' : 'none',
      video: video ? {
        source: [video.videoWidth, video.videoHeight],
        elementPhysical: [Math.round(box.width * dpr), Math.round(box.height * dpr)],
        objectFit: getComputedStyle(video).objectFit, paused: video.paused,
      } : null,
    };
  }

  const resizeObserver = new ResizeObserver(refreshGeometry);
  const videoStyleObserver = new MutationObserver(refreshGeometry);
  const observer = new MutationObserver(() => {
    refreshVideo();
    if (active) syncFgFullscreen(active, true);
    updateLabels();
  });
  observer.observe(document.documentElement, { childList: true, subtree: true });
  for (const event of VIDEO_EVENTS) document.addEventListener(event, videoEvent, true);
  if (sharedAvailable) webview.addEventListener('sharedbufferreceived', onSharedBuffer);
  document.addEventListener('visibilitychange', visibilityChanged);
  document.addEventListener('fullscreenchange', fullscreenChanged);
  hdrRange?.addEventListener?.('change', hdrDisplayChanged);
  window.addEventListener('resize', refreshGeometry);
  window.addEventListener('pagehide', dispose);
  const interval = setInterval(() => {
    if (!document.hidden) void synchronize();
  }, 2000);
  const viewportInterval = setInterval(() => { if (!document.hidden) void updateFgViewport(); }, 80);

  function dispose() {
    if (disposed) return;
    disposed = true;
    detachVideo();
    hdrGpu?.device.destroy();
    hdrGpu = null;
    hdrRange?.removeEventListener?.('change', hdrDisplayChanged);
    statusRequest?.abort();
    clearTimeout(timer);
    clearInterval(interval);
    clearInterval(viewportInterval);
    resizeObserver.disconnect();
    observer.disconnect();
    videoStyleObserver.disconnect();
    if (sharedAvailable) webview.removeEventListener('sharedbufferreceived', onSharedBuffer);
    for (const event of VIDEO_EVENTS) document.removeEventListener(event, videoEvent, true);
    document.removeEventListener('visibilitychange', visibilityChanged);
    document.removeEventListener('fullscreenchange', fullscreenChanged);
    window.removeEventListener('resize', refreshGeometry);
    window.removeEventListener('pagehide', dispose);
  }

  window.__hgVsr = Object.freeze({
    version: BRIDGE_VERSION,
    bindPrefs(value) {
      if (!disposed) {
        prefs = value;
        const settings = parameters();
        prefs.rtxVsrQualityLevel = settings.qualityLevel;
        prefs.rtxVsrModelStrength = settings.modelStrength;
        prefs.rtxHdr = hdrRequested();
        const hdr = hdrParameters();
        for (const [key, preference] of HDR_SETTINGS) prefs[preference] = hdr[key];
        prefs.rtxDlss = dlssRequested();
        prefs.xessFg = xessFgRequested();
        prefs.rtxMotionSource = motionSource();
        prefs.rtxPipelineOrder = pipelineOrder();
        Object.assign(prefs, { rtxFgBackend: frameGenerationParameters().backend,
          rtxXessFgMultiplier: frameGenerationParameters().xessMultiplier,
          rtxNvFgMultiplier: frameGenerationParameters().multiplier, rtxNvFgQuality: frameGenerationParameters().quality,
          rtxNvFgSceneDetection: frameGenerationParameters().sceneDetection });
        Object.assign(prefs, { rtxNrMaxHeight:nrPerformanceParameters().maxHeight,rtxNrReuse:nrPerformanceParameters().reuseLevel });
        const dlss = dlssParameters();
        for (const [key, preference] of DLSS_SETTINGS) prefs[preference] = dlss[key];
        prefsChanged();
      }
      return value;
    },
    prefsChanged, setEnabled, setParameters, setHdrEnabled, setHdrParameters,
    setDlssEnabled, setDlssParameters, setPipelineOrder, setMotionSource, setXessFgEnabled, setFrameGenerationParameters, setNrPerformanceParameters,
    hasXessFgRuntime: hasFrameGenerationRuntime,
    hasDlssRuntime: () => !!native?.dlssRuntimePresent, state, dispose,
  });
})();
