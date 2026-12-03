import WebSocket from 'ws';

export async function connect(port, browser = false) {
  const base = `http://127.0.0.1:${Number(port)}`;
  const info = await (await fetch(`${base}/json/${browser ? 'version' : 'list'}`,
    { signal: AbortSignal.timeout(5000) })).json();
  const target = browser ? info : info.find(t => t.type === 'page' && t.url.startsWith('http://wails.localhost'));
  if (!target) throw new Error('No hongguo WebView2 target');
  const ws = new WebSocket(target.webSocketDebuggerUrl);
  await new Promise((resolve, reject) => { ws.once('open', resolve); ws.once('error', reject); });
  let next = 0;
  const pending = new Map();
  const listeners = new Set();
  ws.on('message', raw => {
    const msg = JSON.parse(raw.toString());
    const call = pending.get(msg.id);
    if (call) {
      clearTimeout(call.timer); pending.delete(msg.id);
      msg.error ? call.reject(new Error(JSON.stringify(msg.error))) : call.resolve(msg.result);
    } else if (msg.method) {
      for (const listener of listeners) listener(msg);
    }
  });
  ws.on('close', () => {
    for (const call of pending.values()) { clearTimeout(call.timer); call.reject(new Error('CDP closed')); }
    pending.clear();
  });
  const send = (method, params = {}, timeout = 15000) => new Promise((resolve, reject) => {
    const id = ++next;
    const timer = setTimeout(() => { pending.delete(id); reject(new Error(`${method} timed out`)); }, timeout);
    pending.set(id, { resolve, reject, timer });
    ws.send(JSON.stringify({ id, method, params }));
  });
  return {
    send, target,
    onEvent: listener => { listeners.add(listener); return () => listeners.delete(listener); },
    evaluate: async expression => {
      const r = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
      if (r.exceptionDetails) throw new Error(r.exceptionDetails.exception?.description || r.exceptionDetails.text);
      return r.result?.value;
    },
    close: () => ws.close(),
  };
}
