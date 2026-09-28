export class TernError extends Error {
  constructor(message) { super(message); this.name = 'TernError'; }
}

class Exit extends Error { constructor(code) { super('exit ' + code); this.code = code; } }

const isNode = typeof process !== 'undefined' && !!(process.versions && process.versions.node);

// The WASI calls a Tern program makes (printing, clocks, random numbers, arguments and
// environment). Output goes to the console (process.stdout / stderr under Node); files
// and sockets aren't available.
function wasi(getMemory, options) {
  const Exit_ = typeof Exit !== 'undefined' ? Exit : class extends Error { constructor(c) { super('exit ' + c); this.code = c; } };
  const decoder = new TextDecoder();
  const out = { 1: '', 2: '' };
  const node = typeof process !== 'undefined' && !!(process.versions && process.versions.node);
  const nodeFs = node ? (typeof require !== 'undefined' ? require('node:fs') : process.getBuiltinModule('node:fs')) : null;
  const write = options.write || ((fd, text) => {
    if (node) nodeFs.writeSync(fd, text);          // synchronous: output from every thread, in order
    else {
      out[fd] += text;
      const lines = out[fd].split('\n');
      out[fd] = lines.pop();
      for (const line of lines) (fd === 1 ? console.log : console.error)(line);
    }
  });
  const enc = new TextEncoder();
  const strings = (list) => list.map((s) => enc.encode(s + '\0'));
  const args = strings(options.args || ['tern']);
  const env = strings(Object.entries(options.env || {}).map(([k, v]) => `${k}=${v}`));
  const view = () => new DataView(getMemory().buffer);
  const bytes = () => new Uint8Array(getMemory().buffer);
  const ENOSYS = 52, EBADF = 8;
  const sizes = (list, count, size) => {
    const v = view();
    v.setUint32(count, list.length, true);
    v.setUint32(size, list.reduce((n, b) => n + b.length, 0), true);
    return 0;
  };
  const fill = (list, ptrs, buf) => {
    const v = view(), m = bytes();
    for (const b of list) { v.setUint32(ptrs, buf, true); ptrs += 4; m.set(b, buf); buf += b.length; }
    return 0;
  };
  const fns = {
    fd_write(fd, iovs, n, written) {
      if (fd !== 1 && fd !== 2) return EBADF;
      const mem = bytes(), v = view();
      let text = '', total = 0;
      for (let i = 0; i < n; i++) {
        const p = v.getUint32(iovs + i * 8, true), len = v.getUint32(iovs + i * 8 + 4, true);
        text += decoder.decode(mem.slice(p, p + len), { stream: true });   // slice: shared memory can't be decoded in place
        total += len;
      }
      write(fd, text);
      v.setUint32(written, total, true);
      return 0;
    },
    fd_fdstat_get(fd, stat) {
      if (fd > 2) return EBADF;
      const v = view();
      v.setUint8(stat, 2);                       // character device
      v.setUint16(stat + 2, 0, true);
      v.setBigUint64(stat + 8, 0n, true);
      v.setBigUint64(stat + 16, 0n, true);
      return 0;
    },
    fd_close: () => 0, fd_seek: () => ENOSYS, fd_read: () => ENOSYS,
    fd_prestat_get: () => EBADF, fd_prestat_dir_name: () => EBADF,
    environ_sizes_get: (count, size) => sizes(env, count, size),
    environ_get: (ptrs, buf) => fill(env, ptrs, buf),
    args_sizes_get: (count, size) => sizes(args, count, size),
    args_get: (ptrs, buf) => fill(args, ptrs, buf),
    clock_time_get(id, precision, time) {
      const ns = id === 0 ? BigInt(Date.now()) * 1000000n
                          : BigInt(Math.round(performance.now() * 1e6));
      view().setBigUint64(time, ns, true);
      return 0;
    },
    clock_res_get(id, res) { view().setBigUint64(res, 1000n, true); return 0; },
    random_get(buf, len) {
      const r = new Uint8Array(len);
      crypto.getRandomValues(r);
      bytes().set(r, buf);
      return 0;
    },
    sched_yield: () => 0,
    poll_oneoff: () => ENOSYS,
    proc_exit(code) { throw new Exit_(code); },
  };
  return new Proxy(fns, { get: (t, k) => t[k] || (() => ENOSYS) });
}

// ---- threads: a pool of workers, each running one wasm thread at a time
// ctrl (shared Int32Array): [0] = the last thread id; per worker k, from 4 + 4k:
// [busy, tid, start arg, go]
const WORKER = `
  const start = async (data, post) => {
    const { module, memory, ctrl, slot, options, wasiSrc } = data;
    const wasi = new Function('return ' + wasiSrc)();
    const imports = { wasi_snapshot_preview1: wasi(() => memory, options), env: { memory },
                      wasi: { 'thread-spawn': () => -6 } };   // threads are started from the pool's owner
    const instance = await WebAssembly.instantiate(module, imports);
    post('ready');
    const base = 4 + slot * 4;
    for (;;) {
      Atomics.wait(ctrl, base + 3, 0);
      const tid = ctrl[base + 1], arg = ctrl[base + 2];
      try {
        instance.exports.wasi_thread_start(tid, arg);
      } catch (e) {
        if (!(e && e.code !== undefined)) throw e;
        // the program exited from this thread (a runtime error in a task): end everything
        if (typeof process !== 'undefined' && process.versions && process.versions.node) process.kill(process.pid, 'SIGTERM');
        else self.postMessage({ exit: e.code });
        return;
      }
      Atomics.store(ctrl, base + 3, 0);
      Atomics.store(ctrl, base, 0);
    }
  };
  if (typeof process !== 'undefined' && process.versions && process.versions.node) {
    const { parentPort, workerData } = require('node:worker_threads');
    start(workerData, (m) => parentPort.postMessage(m));
  } else {
    self.onmessage = (e) => start(e.data, (m) => self.postMessage(m));
  }
`;

async function makePool(module, memory, n, options) {
  const ctrl = new Int32Array(new SharedArrayBuffer(4 * (4 + 4 * n)));
  const wasiSrc = wasi.toString();
  const opts = { args: options.args, env: options.env };
  const workers = [];
  const ready = [];
  for (let slot = 0; slot < n; slot++) {
    const data = { module, memory, ctrl, slot, options: opts, wasiSrc };
    if (isNode) {
      const { Worker } = await import('node:worker_threads');
      const w = new Worker(WORKER, { eval: true, workerData: data });
      // unref once started, so an idle pool doesn't keep Node running (but starting it does)
      ready.push(new Promise((res, rej) => { w.once('message', () => { w.unref(); res(); }); w.once('error', rej); }));
      workers.push(w);
    } else {
      const w = new Worker(URL.createObjectURL(new Blob([WORKER], { type: 'text/javascript' })));
      ready.push(new Promise((res, rej) => { w.onmessage = res; w.onerror = rej; }));
      w.postMessage(data);
      workers.push(w);
    }
  }
  await Promise.all(ready);
  const spawn = (arg) => {                       // wasi thread-spawn: hand the thread to an idle worker
    for (let slot = 0; slot < n; slot++) {
      const base = 4 + slot * 4;
      if (Atomics.compareExchange(ctrl, base, 0, 1) === 0) {
        const tid = Atomics.add(ctrl, 0, 1) + 1;
        ctrl[base + 1] = tid;
        ctrl[base + 2] = arg;
        Atomics.store(ctrl, base + 3, 1);
        Atomics.notify(ctrl, base + 3);
        return tid;
      }
    }
    return -6;                                    // EAGAIN: every worker is busy
  };
  return { spawn, close: () => workers.forEach((w) => w.terminate()) };
}

function cores() {
  if (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) return navigator.hardwareConcurrency;
  if (isNode) return (globalThis.__ternCores || 4);
  return 4;
}

async function bytesOf(source, fallback) {
  if (source && typeof source.then === 'function') source = await source;      // load(fetch(url))
  if (source instanceof ArrayBuffer || ArrayBuffer.isView(source)) return source;
  if (source && typeof source.arrayBuffer === 'function') return source.arrayBuffer();
  const url = source || fallback;
  const text = String(url);
  if (isNode && (text.startsWith('file:') || !/^[a-z][a-z0-9+.-]*:/i.test(text))) {    // a file URL or a path
    const { readFile } = await import('node:fs/promises');
    return readFile(text.startsWith('file:') ? new URL(text) : text);
  }
  return (await fetch(url)).arrayBuffer();
}

// The limits (in pages) a module declares for an imported memory: read from its import section.
function memoryLimits(bytes) {
  const b = new Uint8Array(bytes.buffer ? bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) : bytes);
  let i = 8;
  const leb = () => { let r = 0, s = 0, x; do { x = b[i++]; r += (x & 0x7f) * 2 ** s; s += 7; } while (x & 0x80); return r; };
  const name = () => { const n = leb(); i += n; };
  while (i < b.length) {
    const id = b[i++], size = leb(), end = i + size;
    if (id === 2) {
      for (let n = leb(); n > 0; n--) {
        name(); name();
        const kind = b[i++];
        if (kind === 0) leb();
        else if (kind === 1) { i++; const f = leb(); leb(); if (f & 1) leb(); }
        else if (kind === 2) { const f = leb(), min = leb(), max = f & 1 ? leb() : undefined; return { initial: min, maximum: max }; }
        else if (kind === 3) { i++; i++; }
        else if (kind === 4) { i++; leb(); }
      }
    }
    i = end;
  }
  return { initial: __INITIAL__, maximum: __MAXIMUM__ };
}

// Instantiates a wasm module (threaded or not). Returns { instance, memory, pool }.
async function instantiate(source, fallbackUrl, options) {
  const bytes = await bytesOf(source, fallbackUrl);
  const module = await WebAssembly.compile(bytes);
  const imported = WebAssembly.Module.imports(module);
  const shared = imported.some((i) => i.module === 'env' && i.name === 'memory');
  const threaded = imported.some((i) => i.module === 'wasi' && i.name === 'thread-spawn');
  let memory = null, pool = null;
  const env = { ...(options.env || {}) };
  if (shared)       // built for threads (a program with no `parallel` just never starts any)
    memory = new WebAssembly.Memory({ ...memoryLimits(bytes), shared: true });
  if (threaded) {
    if (isNode && !globalThis.__ternCores) globalThis.__ternCores = (await import('node:os')).availableParallelism();
    env.TERN_THREADS = env.TERN_THREADS || String(options.threads || cores());
  }
  const imports = {
    wasi_snapshot_preview1: wasi(() => memory, { ...options, env }),
    env: memory ? { memory } : {},
    wasi: { 'thread-spawn': (arg) => (pool ? pool.spawn(arg) : -6) },
  };
  // The first instance of a shared-memory module initializes the memory, including the
  // thread-local storage of the thread that instantiates it, so the host's own instance
  // must come first and the workers after it.
  const instance = await WebAssembly.instantiate(module, imports);
  if (!memory) memory = instance.exports.memory;
  if (threaded)
    pool = await makePool(module, memory, Math.max(1, Number(env.TERN_THREADS)), { ...options, env });
  return { instance, memory, pool };
}
