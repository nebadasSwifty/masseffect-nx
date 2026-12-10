// The installer's work, start to finish. Runs in the page's main thread and drives Web Workers; it never touches the
// DOM, so the Node tests run it with in-process workers.
//
//   download  the build (NRO), masseffect.toml and the edition's prewarm list (optional) from the site, checked
//             against manifest.json
//   scan      read the disc's Unreal packages and find the shader containers          (workers: scan.mjs)
//   translate every container: Xbox 360 microcode -> HLSL -> SPIR-V                   (workers: hlsl.mjs + dxc_web.mjs)
//   pack      make masseffect_shaders.mesp and its .idx                               (worker: pack.mjs)
//   zip       stream the zip: nro, toml, prewarm list, shader package, then the disc files (full mode), then the DLC
//             packages
//
// Or, with output 'nsp' (js/nsp.js, docs/full-nsp.md), an installable NSP instead of the zip:
//   full                       download, scan, translate, pack, nsp_hash (pass 1), nsp_write (pass 2)
//   update with game data      download, nsp_base (base metadata), scan, translate, pack, nsp_hash, nsp_write
//   program-only update        download, nsp_base, nsp_write (no shaders, no disc reads)
// With nsp.target 'usb' (sink: js/nsp_sink.js UsbNspSink) every NSP run ends with nsp_usb: nsp_write then only hashes
// (the NSP header must be final before the console reads it) and nsp_usb serves the NSP to Sphaira's USB install.
//
// Optional DLC (js/stfs.js packages): their *.xxx files are scanned together with the disc's, their trees and .header
// files go to the content folder of the runtime, and masseffect.toml gets dlc_enable = true. See docs/dlc.md.
import { ZipWriter } from './zip.js';
import { planGameFiles, scanCandidates, sha256Hex } from './plan.js';
import { buildNsp, metadataFromNsp, PartsReader, sourceFromBytes, PackError, checkUpdateTitle } from './nsp.js?v=0.3.5';

export class Cancelled extends Error {
  constructor() { super('Cancelled'); this.name = 'Cancelled'; }
}

export class UserError extends Error {
  constructor(message, code = 'error') { super(message); this.name = 'UserError'; this.code = code; }
}

const stageIds = ['download', 'scan', 'translate', 'pack', 'zip'];
export { stageIds };

/** The stages of a run: the zip, or an NSP (options.nsp: { kind: 'full' | 'update', programOnly }). */
export function stagesFor(output = 'zip', nsp = null) {
  if (output !== 'nsp') return stageIds;
  const usb = nsp?.target === 'usb' ? ['nsp_usb'] : [];
  if (nsp?.kind === 'update' && nsp.programOnly) return ['download', 'nsp_base', 'nsp_write', ...usb];
  if (nsp?.kind === 'update') return ['download', 'nsp_base', 'scan', 'translate', 'pack', 'nsp_hash', 'nsp_write', ...usb];
  return ['download', 'scan', 'translate', 'pack', 'nsp_hash', 'nsp_write', ...usb];
}

function formatRate(bytesPerSecond) {
  return `${(bytesPerSecond / 1e6).toFixed(1)} MB/s`;
}

function formatGb(bytes) {
  return `${(bytes / 1e9).toFixed(2)} GB`;
}

/** The base of an update: the parsed .basemeta.json, or computed from the base NSP's parts (needs the keys). */
async function resolveBase(base, keys, { signal, progress, log }) {
  if (base?.meta) {
    progress({ done: 1, total: 1, label: 'Base metadata loaded' });
    return base.meta;
  }
  if (!base?.parts?.length) throw new UserError('Choose the base: its .basemeta.json, or the base NSP itself.', 'nsp-base');
  const reader = new PartsReader(base.parts);
  progress({ done: 0, total: 1, label: 'Reading the base NSP' });
  const meta = await metadataFromNsp(reader, keys, {
    signal, log: (t) => log(t, 'info'),
    progress: (done, total) => progress({ done, total, label: 'Reading the base NSP (its RomFS is decrypted and hashed, nothing is kept)' }),
  });
  progress({ done: 1, total: 1, label: 'Base read' });
  return meta;
}

function nspError(e) {
  if (e instanceof PackError) return new UserError(e.message, 'nsp');
  if (e?.name === 'Cancelled') return new Cancelled();
  return e;
}

/** { titleIdHex: edition name } of every edition with an NSP identity (for checkUpdateTitle). */
export function knownNspTitles(config) {
  const out = {};
  for (const ed of config?.editions ?? []) if (ed.nsp?.titleId) out[ed.nsp.titleId.toLowerCase()] = ed.name;
  return out;
}

/**
 * The NSP identity of a run: the title ID and data folder the page passed (nsp.titleId / nsp.dataDir), else the
 * edition's (config.js editions[].nsp). Updates keep the base's title ID and, when it recorded one, its data folder.
 */
export function nspIdentity(nspOptions, edition) {
  return {
    titleId: nspOptions?.titleId ?? edition?.nsp?.titleId ?? null,
    dataDir: nspOptions?.dataDir ?? edition?.nsp?.dataDir ?? null,
  };
}

/** Runs js/nsp.js buildNsp with the page's progress stages; returns its result. */
async function writeNspStage({ nspOptions, identity, build, entries, baseMeta, sink, signal, stage, log }) {
  const o = nspOptions;
  const usb = typeof sink.serve === 'function';
  const labels = usb
    ? { hash: 'Pass 1 of 3: hashing the package', write: o.programOnly ? 'Encrypting and hashing the update' : 'Pass 2 of 3: encrypting and hashing (the NSP header needs the hashes)' }
    : { hash: 'Pass 1 of 2: hashing the package', write: o.programOnly ? 'Encrypting and writing the update' : 'Pass 2 of 2: encrypting and writing the NSP' };
  const stageOf = { hash: 'nsp_hash', write: 'nsp_write', usb: 'nsp_usb' };
  const label = (phase, done, total, info) => (phase === 'usb'
    ? `Sending to the Switch: ${formatGb(done)} of ${formatGb(total)}${info?.rate ? `, ${formatRate(info.rate)}` : ''}`
    : labels[phase]);
  try {
    return await buildNsp({
      keys: o.keys,
      nro: build.nro,
      entries,
      update: o.kind === 'update' ? { baseMeta, programOnly: !!o.programOnly } : null,
      version: o.version ?? 0,
      // Full: the edition's title ID and folder. Update: buildNsp takes the base's title ID (checked against the
      // edition's in run() before any work) and the base's folder when the base recorded one.
      titleId: o.kind === 'update' ? undefined : identity.titleId ?? undefined,
      dataDir: (o.kind === 'update' ? baseMeta.data_dir || identity.dataDir : identity.dataDir) || undefined,
      displayVersion: o.displayVersion ?? null,
      signer: o.signer, aesKeyFor: o.aesKeyFor, createdUtc: o.createdUtc, chunkBytes: o.chunkBytes,
      sink, signal,
      log: (t, level) => log(t, level ?? 'info'),
      onProgress: (phase, done, total, info) => stage(stageOf[phase])({ done, total, label: label(phase, done, total, info), rate: info?.rate }),
    });
  } catch (e) {
    throw nspError(e);
  }
}

function abs(rel, baseUrl) {
  return new URL(rel, baseUrl).href;
}

export function wasmUrls(config, baseUrl) {
  const w = config.wasm;
  // ?v=<config.wasm.version>: a browser that cached an older tool must not keep using it (the workers pass the same
  // query on to each module's .wasm, see handlers.js createModule).
  const url = (name) => abs(w.dir + name, baseUrl) + (w.version ? `?v=${encodeURIComponent(w.version)}` : '');
  return {
    scan: url(w.scan),
    hlsl: url(w.hlsl),
    dxc: url(w.dxc),
    pack: url(w.pack),
    shaderCommon: url(w.shaderCommon),
    runtimeContainers: w.runtimeContainers ? url(w.runtimeContainers) : null,
  };
}

/** HEAD-checks every file of the shader toolchain. Returns the list of missing URLs (empty = all present). */
export async function checkToolchain(config, baseUrl, fetchImpl = fetch) {
  const w = config.wasm;
  const names = [w.scan, w.hlsl, w.dxc, w.pack, w.shaderCommon, ...w.extraFiles];
  if (w.runtimeContainers) names.push(w.runtimeContainers);
  const missing = [];
  await Promise.all(names.map(async (n) => {
    const url = abs(w.dir + n, baseUrl);
    try {
      const r = await fetchImpl(url, { method: 'HEAD' });
      if (!r.ok) missing.push(w.dir + n);
    } catch {
      missing.push(w.dir + n);
    }
  }));
  return missing.sort();
}

async function fetchWithProgress(url, fetchImpl, signal, onBytes) {
  let r;
  try {
    r = await fetchImpl(url, { signal, cache: 'no-cache' });
  } catch (e) {
    if (signal?.aborted) throw new Cancelled();
    throw new UserError(`Could not download ${url}: ${e.message}. Check your connection and try again.`, 'network');
  }
  if (!r.ok) {
    throw new UserError(r.status === 404
      ? `${url} was not found on the site (HTTP 404). The build for this edition has not been published yet.`
      : `Could not download ${url} (HTTP ${r.status}).`, 'download');
  }
  const total = Number(r.headers.get('content-length')) || 0;
  const parts = [];
  let got = 0;
  if (r.body?.getReader) {
    const reader = r.body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      parts.push(value);
      got += value.length;
      onBytes?.(got, total);
    }
  } else {
    const b = new Uint8Array(await r.arrayBuffer());
    parts.push(b);
    got = b.length;
    onBytes?.(got, total);
  }
  const out = new Uint8Array(got);
  let p = 0;
  for (const part of parts) { out.set(part, p); p += part.length; }
  return out;
}

/** "NFPL": the first four bytes of a pipeline prewarm list (tools/extract_prewarm_list.py). */
const PREWARM_LIST_MAGIC = [0x4E, 0x46, 0x50, 0x4C];

/**
 * Fetches the NRO of the edition, masseffect.toml and the edition's prewarm list (editions[].prewarmList); verifies
 * them against releases/manifest.json when present. The list is optional: when the release does not have it (not in
 * the manifest, or not on the site) the build continues without it and only the log says so.
 */
export async function fetchBuild(config, edition, { baseUrl, fetchImpl = fetch, signal, progress, log }) {
  let manifest = null;
  try {
    const r = await fetchImpl(abs(config.build.manifest, baseUrl), { signal, cache: 'no-cache' });
    if (r.ok) manifest = await r.json();
  } catch (e) {
    if (signal?.aborted) throw new Cancelled();
  }
  const files = [
    { key: 'nro', label: edition.nro, url: abs(config.build.siteDir + edition.nro, baseUrl), manifestName: edition.nro },
    { key: 'toml', label: config.build.toml, url: abs(config.build.toml, baseUrl), manifestName: config.build.tomlAsset ?? config.files.toml },
  ];
  const list = edition.prewarmList;
  if (!list || !config.files.prewarmList) {
    log?.('This edition has no shipped pipeline prewarm list: the first start compiles more pipelines during play.', 'warn');
  } else if (manifest && !manifest.assets?.[list]) {
    log?.(`The release has no ${list} (shipped pipeline prewarm list); installing without it: the first start compiles more pipelines during play.`, 'warn');
  } else {
    files.push({ key: 'prewarmList', label: list, url: abs(config.build.siteDir + list, baseUrl), manifestName: list, optional: true });
  }
  const out = {};
  let doneBytes = 0;
  const totalBytes = files.reduce((a, f) => a + (manifest?.assets?.[f.manifestName]?.size ?? 0), 0) || 0;
  for (const f of files) {
    const base = doneBytes;
    let data;
    try {
      data = await fetchWithProgress(f.url, fetchImpl, signal, (got, total) => {
        progress({ done: base + got, total: totalBytes || base + (total || got), label: `Downloading ${f.label}` });
      });
    } catch (e) {
      // Without a manifest entry nothing says the release has the list: a failed download only means it has none.
      if (!f.optional || e instanceof Cancelled || manifest?.assets?.[f.manifestName]) throw e;
      log?.(`${f.label} (shipped pipeline prewarm list) could not be downloaded (${e.message}); installing without it.`, 'warn');
      continue;
    }
    const entry = manifest?.assets?.[f.manifestName];
    if (entry) {
      if (entry.size !== data.length) throw new UserError(`${f.label} has the wrong size (${data.length}, expected ${entry.size}). Try again in a minute; the site may be updating.`, 'integrity');
      if (entry.sha256 && (await sha256Hex(data)) !== entry.sha256.toLowerCase()) {
        throw new UserError(`${f.label} does not match its checksum in manifest.json. Try again in a minute; the site may be updating.`, 'integrity');
      }
    } else if (f.key === 'nro') {
      log?.('No manifest.json on the site: the build could not be verified against a checksum.', 'warn');
    }
    if (f.key === 'prewarmList' && (data.length < 16 || PREWARM_LIST_MAGIC.some((b, i) => data[i] !== b))) {
      log?.(`${f.label} is not a pipeline prewarm list; installing without it.`, 'warn');
      continue;
    }
    out[f.key] = data;
    doneBytes += data.length;
  }
  out.tag = manifest?.tag ?? null;
  progress({ done: 1, total: 1, label: 'Build downloaded' });
  return out;
}

// ---- worker plumbing -------------------------------------------------------------------------------------------
/** One outstanding request at a time per worker: send a message, wait for the next message of an expected type. */
class Remote {
  constructor(worker) {
    this.worker = worker;
    this.waiting = null;
    worker.onmessage = (e) => this.#message(e.data);
    worker.onerror = (e) => this.#fail(new Error(e?.message || 'worker error'));
  }
  #message(m) {
    if (!this.waiting) return;
    const w = this.waiting;
    if (m.type === 'fatal') { this.waiting = null; w.reject(Object.assign(new UserError(`${m.file}: ${m.error}`, 'wasm'), { file: m.file })); return; }
    if (m.type === w.type) { this.waiting = null; clearTimeout(w.timer); w.resolve(m); }
  }
  #fail(e) {
    if (!this.waiting) return;
    const w = this.waiting;
    this.waiting = null;
    clearTimeout(w.timer);
    w.reject(e);
  }
  call(message, transfer, replyType, timeoutMs) {
    return new Promise((resolve, reject) => {
      const w = { type: replyType, resolve, reject, timer: null };
      if (timeoutMs) w.timer = setTimeout(() => { this.waiting = null; reject(Object.assign(new Error('timeout'), { timeout: true })); }, timeoutMs);
      this.waiting = w;
      this.worker.postMessage(message, transfer ?? []);
    });
  }
  terminate() { this.worker.terminate?.(); }
  cancel() { this.#fail(new Cancelled()); this.terminate(); }
}

class Workers {
  constructor(create) { this.create = create; this.live = new Set(); }
  spawn(kind) { const r = new Remote(this.create(kind)); this.live.add(r); return r; }
  kill(r) { r.terminate(); this.live.delete(r); }
  killAll() { for (const r of [...this.live]) r.cancel(); this.live.clear(); }
}

function throwIfCancelled(signal) { if (signal?.aborted) throw new Cancelled(); }

// ---- stages ----------------------------------------------------------------------------------------------------
async function scanStage({ workers, urls, files, config, signal, progress, log }) {
  const candidates = scanCandidates(files, config.disc);
  if (candidates.length === 0) throw new UserError('The disc has no Unreal package files (*.xxx), so there are no shaders to build.', 'disc');
  const totalBytes = candidates.reduce((a, f) => a + f.size, 0);
  const containers = new Map();
  const queue = [...candidates];
  let doneBytes = 0, doneFiles = 0, skipped = 0;
  const n = Math.max(1, Math.min(config.limits.scanWorkers, candidates.length));
  const runners = [];
  for (let i = 0; i < n; i++) {
    const remote = workers.spawn('scan');
    runners.push((async () => {
      await remote.call({ type: 'init', urls }, [], 'ready');
      for (let f = queue.shift(); f; f = queue.shift()) {
        throwIfCancelled(signal);
        const r = await remote.call({ type: 'scan', id: doneFiles, name: f.path, blob: f.blob }, [], 'scanned');
        if (!r.ok) { skipped++; log(`Package ${f.path} skipped: ${r.reason}`, 'warn'); }
        for (const c of r.containers) if (!containers.has(c.name)) containers.set(c.name, c.data);
        doneBytes += f.size; doneFiles++;
        progress({ done: doneBytes, total: totalBytes, label: `Reading the disc: ${doneFiles} of ${candidates.length} packages, ${containers.size.toLocaleString('en-US')} shaders found` });
      }
      workers.kill(remote);
    })());
  }
  await Promise.all(runners);
  log(`Scan: ${candidates.length} packages read, ${containers.size} distinct shader containers${skipped ? `, ${skipped} packages skipped` : ''}.`, 'info');
  return containers;
}

// A translator answer "not a shader container": the scanner's byte pattern matched random package data whose header
// fails the runtime's layout checks (shaders/tools/container_check.h). The game ignores such a container too, so it
// is not a missing shader. (The current scanner drops these itself; an older scan.wasm still sends them.)
const NOT_A_SHADER = /not a shader container/;

async function translateStage({ workers, urls, containers, config, signal, progress, log, packRemote }) {
  const names = [...containers.keys()];
  const total = names.length;
  if (total === 0) throw new UserError('No shader containers were found on the disc. Is this a complete Mass Effect disc?', 'disc');
  const failures = [];
  let done = 0, ok = 0;
  let batch = [];
  let addChain = Promise.resolve();
  const flush = () => {
    const items = batch;
    batch = [];
    if (items.length) {
      addChain = addChain.then(() => packRemote.call({ type: 'add', id: 0, items }, items.flatMap((i) => [i.spirv.buffer]), 'added'));
    }
  };
  const jobMs = config.limits.jobTimeoutMs;
  const startWorker = async () => {
    const remote = workers.spawn('shader');
    await remote.call({ type: 'init', urls }, [], 'ready', 120000);
    return remote;
  };
  const skippedLabel = () => (failures.length ? ` (${failures.length} not translated yet)` : '');
  // One pass over `queue` with `n` workers; failed containers go to `failed`.
  const pass = async (queue, n, failed, counted) => {
    const runners = [];
    for (let i = 0; i < n; i++) {
      runners.push((async () => {
        let remote = await startWorker();
        for (let name = queue.shift(); name; name = queue.shift()) {
          throwIfCancelled(signal);
          const data = containers.get(name);
          let r;
          try {
            r = await remote.call({ type: 'job', id: done, name, data }, [], 'result', jobMs);
          } catch (e) {
            if (!e.timeout) throw e;
            workers.kill(remote);
            r = { ok: false, stage: 'translate', reason: `no answer after ${Math.round(jobMs / 1000)} s` };
            remote = await startWorker();
          }
          if (counted) done++;
          if (r.ok) {
            ok++;
            batch.push({ name, container: data, spirv: r.spirv });
            if (batch.length >= 64) flush();
          } else {
            failed.push({ name, stage: r.stage, reason: r.reason });
          }
          if (counted && (done % 50 === 0 || done === total)) {
            progress({ done, total, label: `Translating shaders: ${done.toLocaleString('en-US')} of ${total.toLocaleString('en-US')}${skippedLabel()}` });
          }
        }
        workers.kill(remote);
      })());
    }
    await Promise.all(runners);
  };
  await pass(names.slice(), Math.max(1, Math.min(config.limits.maxShaderWorkers, total, workerBudget())), failures, true);

  // Not shaders: reported once, never retried, not a failure.
  const ignored = failures.filter((f) => NOT_A_SHADER.test(f.reason));
  let failed = failures.filter((f) => !NOT_A_SHADER.test(f.reason));
  // A real failure gets one more try, alone in a fresh worker (a crashed or out-of-memory instance, a timeout on a
  // busy machine). What fails twice is reported.
  if (failed.length) {
    log(`${failed.length} shader containers failed; trying them once more in a fresh worker.`, 'warn');
    const again = [];
    await pass(failed.map((f) => f.name), 1, again, false);
    failed = again;
  }
  flush();
  await addChain;
  progress({ done: total, total, label: `Translating shaders: ${total.toLocaleString('en-US')} of ${total.toLocaleString('en-US')}` });

  // Containers the native toolchain cannot build either (config.knownShaderFailures, documented there).
  const knownList = config.knownShaderFailures ?? {};
  const known = failed.filter((f) => Object.prototype.hasOwnProperty.call(knownList, f.name));
  const unexpected = failed.filter((f) => !Object.prototype.hasOwnProperty.call(knownList, f.name));
  if (ignored.length) {
    log(`${ignored.length} scan matches are not shader containers (their header points outside the data; the game ignores them too).`, 'info');
    for (const f of ignored) log(`Not a shader: ${f.name}: ${f.reason}`, 'skip');
  }
  for (const f of known) log(`Known untranslatable ${f.name} (${f.stage}): ${f.reason} [${knownList[f.name]}]`, 'skip');
  for (const f of unexpected) log(`FAILED ${f.name} (${f.stage}): ${f.reason}`, 'error');
  const real = total - ignored.length;
  log(`Translated ${ok} of ${real} shader containers` +
    `${known.length ? `; ${known.length} known untranslatable (the native build skips them too)` : ''}` +
    `${unexpected.length ? `; ${unexpected.length} FAILED` : ''}.`, unexpected.length ? 'error' : 'info');
  return { ok, failures: unexpected, known, ignored: ignored.length, total };
}

function workerBudget() {
  const hc = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4;
  return Math.max(1, hc - 1);
}

async function* readChunks(blob, chunkBytes, signal, from = 0) {
  let next = null;
  const read = (pos) => blob.slice(pos, Math.min(pos + chunkBytes, blob.size)).arrayBuffer().then((b) => new Uint8Array(b));
  if (blob.size <= from) return;
  next = read(from);
  for (let pos = from; pos < blob.size; pos += chunkBytes) {
    throwIfCancelled(signal);
    const chunk = await next;
    const after = pos + chunkBytes;
    next = after < blob.size ? read(after) : null;
    yield chunk;
  }
}

async function* bytesOnce(bytes, from = 0) { if (bytes.length > from) yield from ? bytes.subarray(from) : bytes; }

/**
 * Sets `key = true` in a masseffect.toml (bytes in, bytes out). An existing top-level assignment of the key (commented
 * out or not) is replaced in place; otherwise the line is appended, before the first [table] if the file has one, so
 * it stays a top-level key.
 */
export function enableTomlFlag(bytes, key) {
  const text = new TextDecoder().decode(bytes);
  const lines = text.split('\n');
  const esc = key.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
  const assignment = new RegExp(`^\\s*#?\\s*${esc}\\s*=`);
  const firstTable = lines.findIndex((l) => /^\s*\[/.test(l));
  const topLevel = firstTable < 0 ? lines.length : firstTable;
  const line = `${key} = true`;
  let at = lines.findIndex((l, i) => i < topLevel && assignment.test(l) && !/^\s*#/.test(l));
  if (at < 0) at = lines.findIndex((l, i) => i < topLevel && assignment.test(l));
  if (at >= 0) {
    lines[at] = line;
  } else {
    const block = ['', '# Downloadable content added by the installer (see docs/dlc.md).', line];
    if (firstTable < 0) {
      if (lines.length && lines[lines.length - 1] === '') lines.splice(lines.length - 1, 0, ...block);
      else lines.push(...block, '');
    } else {
      lines.splice(firstTable, 0, ...block.slice(1), '');
    }
  }
  return new TextEncoder().encode(lines.join('\n'));
}

/**
 * The zip entries of the DLC packages: every file under <root>/<dlc.contentDir>/<folder>/ and one
 * <root>/<dlc.headersDir>/<folder>.header per package. Returns [{name, size, blob | bytes}].
 */
export function dlcZipEntries(config, packages) {
  const root = config.zip.root;
  const out = [];
  const seen = new Set();
  for (const pkg of packages ?? []) {
    const folder = pkg.folderName;
    if (seen.has(folder.toLowerCase())) throw new UserError(`Two DLC packages would use the same folder name ${folder}.`, 'dlc');
    seen.add(folder.toLowerCase());
    for (const f of pkg.files) {
      out.push({ name: `${root}/${config.dlc.contentDir}/${folder}/${f.path}`, size: f.size, blob: f.blob });
    }
    out.push({ name: `${root}/${config.dlc.headersDir}/${folder}.header`, size: pkg.header.length, bytes: pkg.header });
  }
  return out;
}

/** The DLC files that go into the shader scan, with a path that names the package (for the log). */
export function dlcScanFiles(packages) {
  const out = [];
  for (const pkg of packages ?? []) {
    for (const f of pkg.files) out.push({ path: `DLC/${pkg.folderName}/${f.path}`, size: f.size, blob: f.blob });
  }
  return out;
}

async function* packageChunks(packRemote, file, size, chunkBytes, signal, from = 0) {
  for (let offset = from; offset < size; offset += chunkBytes) {
    throwIfCancelled(signal);
    const length = Math.min(chunkBytes, size - offset);
    const r = await packRemote.call({ type: 'read', id: offset, file, offset, length }, [], 'chunk');
    yield r.data;
  }
}

/**
 * Runs the whole thing.
 * options: { config, edition, files (disc files, re-rooted), mode: 'full'|'update', sink, createWorker(kind),
 *            dlc (optional: packages from js/stfs.js openStfs()),
 *            output: 'zip' (default) | 'nsp', nsp (with output 'nsp'): { keys, kind: 'full'|'update', programOnly, target
 *              ('usb' with a UsbNspSink: adds the nsp_usb stage),
 *              base: { meta } | { parts: [File] } (updates), version, titleId, dataDir (default: the edition's nsp),
 *              displayVersion } and a sink from
 *              js/nsp_sink.js,
 *            baseUrl, fetchImpl, signal, onProgress(stageId, {done,total,label}), onLog(text, level) }
 * Returns { zipBytes, shaders: {ok, failures (always empty: a failure throws), known, ignored, total}, sinkResult } (zip) or { nspBytes, nsp, baseMeta, shaders, sinkResult } (NSP).
 */
export async function run(options) {
  const { config, edition, files, mode, sink, createWorker, baseUrl, signal } = options;
  const dlc = options.dlc ?? [];
  const fetchImpl = options.fetchImpl ?? fetch;
  const log = options.onLog ?? (() => {});
  const stage = (id) => (p) => options.onProgress?.(id, p);
  const workers = new Workers(createWorker);
  const urls = wasmUrls(config, baseUrl);
  const onAbort = () => workers.killAll();
  signal?.addEventListener('abort', onAbort);
  const names = config.files;
  const root = config.zip.root;
  const nspOptions = options.output === 'nsp' ? options.nsp : null;
  const programOnly = nspOptions?.kind === 'update' && !!nspOptions.programOnly;
  try {
    if (options.output === 'nsp' && !nspOptions?.keys) throw new UserError('Choose your prod.keys first.', 'nsp-keys');
    if (names.shadersIndex !== `${names.shaders}.idx`) {
      throw new UserError('config.js: files.shadersIndex must be files.shaders + ".idx" (the packer derives the index name).', 'config');
    }
    throwIfCancelled(signal);
    const missing = programOnly ? [] : await checkToolchain(config, baseUrl, fetchImpl);
    if (missing.length) {
      throw new UserError(`The shader tools are not on this site: missing ${missing.join(', ')}. ` +
        'The site build did not include the WebAssembly tools (see installer/README.md); the shaders cannot be made in the browser until it does.', 'wasm-missing');
    }
    const build = await fetchBuild(config, edition, { baseUrl, fetchImpl, signal, progress: stage('download'), log });
    log(build.tag ? `Build ${build.tag} downloaded.` : 'Build downloaded.', 'info');
    if (build.prewarmList) log(`Shipped pipeline prewarm list: ${build.prewarmList.length.toLocaleString('en-US')} bytes, installed as ${names.prewarmList}.`, 'info');
    if (dlc.length) {
      build.toml = enableTomlFlag(build.toml, config.dlc.tomlKey);
      log(`DLC: ${dlc.map((p) => `${p.meta?.displayName || p.folderName} (${p.files.length} files)`).join(', ')}; ${config.files.toml} gets ${config.dlc.tomlKey} = true.`, 'info');
    }

    const identity = nspIdentity(nspOptions, edition);
    const knownTitleIds = knownNspTitles(config);
    let baseMeta = null;
    if (nspOptions?.kind === 'update') {
      throwIfCancelled(signal);
      try {
        baseMeta = await resolveBase(nspOptions.base, nspOptions.keys, { signal, progress: stage('nsp_base'), log });
      } catch (e) { throw nspError(e); }
      log(`Base: title ${baseMeta.title_id}, ${Object.keys(baseMeta.files).length} files, Program NCA ${baseMeta.program_nca}.`, 'info');
      // Before any shader work: an update for another edition's base is refused here (buildNsp checks again).
      if (identity.titleId) {
        try {
          const warning = checkUpdateTitle(baseMeta.title_id, identity.titleId, knownTitleIds);
          if (warning) log(warning, 'warn');
        } catch (e) { throw nspError(e); }
      }
    } else if (nspOptions) {
      log(`NSP: title ${identity.titleId ?? '(default)'}, data folder ${identity.dataDir ?? '(default)'}.`, 'info');
    }
    if (programOnly) {
      const nsp = await writeNspStage({ nspOptions, identity, build, entries: null, baseMeta, sink, signal, stage, log });
      const sinkResult = await sink.close();
      return { nspBytes: nsp.size, nsp, baseMeta, shaders: null, sinkResult, tag: build.tag };
    }

    throwIfCancelled(signal);
    const scanFiles = dlc.length ? [...files, ...dlcScanFiles(dlc)] : files;
    const containers = await scanStage({ workers, urls, files: scanFiles, config, signal, progress: stage('scan'), log });

    // Inject supplemental runtime/UI containers (Direct3D immediate mode and Scaleform UI shaders).
    if (urls.runtimeContainers) {
      try {
        const r = await fetchImpl(urls.runtimeContainers, { signal, cache: 'no-cache' });
        if (r.ok) {
          const data = typeof r.json === 'function' ? await r.json() : JSON.parse(new TextDecoder().decode(r));
          let added = 0;
          for (const [name, b64] of Object.entries(data)) {
            if (!containers.has(name)) {
              let bin;
              if (typeof Buffer !== 'undefined') {
                bin = new Uint8Array(Buffer.from(b64, 'base64'));
              } else {
                bin = Uint8Array.from(atob(b64), (c) => c.charCodeAt(0));
              }
              containers.set(name, bin);
              added++;
            }
          }
          if (added > 0) {
            log(`Added ${added} supplemental runtime/UI shader containers. Total: ${containers.size.toLocaleString('en-US')} containers.`, 'info');
          }
        }
      } catch (e) {
        log(`Could not load runtime containers: ${e.message}`, 'warn');
      }
    }

    // The pack worker starts now so SPIR-V goes straight into it as the translators finish.
    const packRemote = workers.spawn('pack');
    await packRemote.call({ type: 'init', urls }, [], 'ready');
    const shaders = await translateStage({ workers, urls, containers, config, signal, progress: stage('translate'), log, packRemote });
    containers.clear();
    if (shaders.ok === 0) throw new UserError('No shader could be translated. The WebAssembly tools may be broken; see the log.', 'shaders');
    if (shaders.failures.length) {
      // Never ship a package with holes: the game would draw nothing (or the wrong thing) wherever these are used.
      const first = shaders.failures.slice(0, 5).map((f) => `${f.name} (${f.stage}: ${f.reason})`).join('; ');
      throw new UserError(`${shaders.failures.length} of ${(shaders.total - shaders.ignored).toLocaleString('en-US')} shaders could not be made, ` +
        `so no package was written (it would miss graphics in the game). First: ${first}. ` +
        'Try again in a fresh browser tab with other tabs closed; if it fails again, report it with the Details log.', 'shaders-incomplete');
    }
    if (shaders.ok < config.limits.expectedContainers * 0.9) {
      log(`Only ${shaders.ok} shaders were made (a complete disc gives about ${config.limits.expectedContainers - 60}). The game may be missing graphics.`, 'warn');
    }

    throwIfCancelled(signal);
    stage('pack')({ done: 0, total: 1, label: 'Packing the shader library (this takes a while and a lot of memory)' });
    const packed = await packRemote.call({ type: 'pack', names: { package: names.shaders, index: names.shadersIndex } }, [], 'packed');
    if (!packed.ok) {
      throw new UserError(packed.memory
        ? `Packing the shaders ran out of memory (${packed.error}). Close other tabs and programs and try again in a desktop browser with at least 8 GB of RAM.`
        : `Packing the shaders failed: ${packed.error}${dlc.length ? ' (with DLC the package is larger; the game accepts at most 1 GiB)' : ''}`, 'pack');
    }
    const cap = config.limits.maxShaderPackageBytes;
    if (cap && packed.sizes.package > cap) {
      throw new UserError(`The shader package is ${packed.sizes.package.toLocaleString('en-US')} bytes, more than the ${cap.toLocaleString('en-US')} bytes (1 GiB) the game can load` +
        `${dlc.length ? '. Try again with fewer DLC packages' : ''}.`, 'shader-cap');
    }
    stage('pack')({ done: 1, total: 1, label: `Shader library packed: ${packed.sizes.package.toLocaleString('en-US')} bytes + ${packed.sizes.index.toLocaleString('en-US')} index` });
    log(packed.summary || 'Packed.', 'info');

    if (nspOptions) {
      // ---- the NSP: the same files as the full zip, as RomFS entries (paths relative to the zip's root folder) ----
      throwIfCancelled(signal);
      const gamePlan = planGameFiles(files, config.disc);
      const entries = [
        { path: names.toml, ...sourceFromBytes(build.toml) },
        ...(build.prewarmList ? [{ path: names.prewarmList, ...sourceFromBytes(build.prewarmList) }] : []),
        // Every entry can start at an offset (chunks(from)): the USB install re-reads the region the console asks for.
        { path: names.shaders, size: packed.sizes.package, seekable: true, chunks: (from = 0) => packageChunks(packRemote, names.shaders, packed.sizes.package, 8 * 1024 * 1024, signal, from) },
        { path: names.shadersIndex, size: packed.sizes.index, seekable: true, chunks: (from = 0) => packageChunks(packRemote, names.shadersIndex, packed.sizes.index, 8 * 1024 * 1024, signal, from) },
      ];
      for (const f of gamePlan.copy) {
        entries.push({ path: `${config.zip.gameRootDir}/${f.path}`, size: f.size, seekable: true, chunks: (from = 0) => readChunks(f.blob, config.limits.copyChunkBytes, signal, from) });
      }
      for (const e of dlcZipEntries(config, dlc)) {
        entries.push({ path: e.name.slice(root.length + 1), size: e.size, seekable: true, chunks: (from = 0) => (e.bytes ? bytesOnce(e.bytes, from) : readChunks(e.blob, config.limits.copyChunkBytes, signal, from)) });
      }
      const nsp = await writeNspStage({ nspOptions, identity, build, entries, baseMeta, sink, signal, stage, log });
      const sinkResult = await sink.close();
      return { nspBytes: nsp.size, nsp, baseMeta, shaders, sinkResult, tag: build.tag };
    }

    // ---- the zip ----
    throwIfCancelled(signal);
    const plan = mode === 'full' ? planGameFiles(files, config.disc) : null;
    const entries = [
      { name: `${root}/${names.nro}`, size: build.nro.length, chunks: () => bytesOnce(build.nro) },
      { name: `${root}/${names.toml}`, size: build.toml.length, chunks: () => bytesOnce(build.toml) },
      ...(build.prewarmList ? [{ name: `${root}/${names.prewarmList}`, size: build.prewarmList.length, chunks: () => bytesOnce(build.prewarmList) }] : []),
      { name: `${root}/${names.shaders}`, size: packed.sizes.package, chunks: () => packageChunks(packRemote, names.shaders, packed.sizes.package, 8 * 1024 * 1024, signal) },
      { name: `${root}/${names.shadersIndex}`, size: packed.sizes.index, chunks: () => packageChunks(packRemote, names.shadersIndex, packed.sizes.index, 8 * 1024 * 1024, signal) },
    ];
    if (plan) {
      for (const f of plan.copy) {
        entries.push({ name: `${root}/${config.zip.gameRootDir}/${f.path}`, size: f.size, chunks: () => readChunks(f.blob, config.limits.copyChunkBytes, signal) });
      }
    }
    // DLC in both modes: an update may be the run that adds DLC to an existing install.
    for (const e of dlcZipEntries(config, dlc)) {
      entries.push({ name: e.name, size: e.size, chunks: () => (e.bytes ? bytesOnce(e.bytes) : readChunks(e.blob, config.limits.copyChunkBytes, signal)) });
    }
    const totalBytes = entries.reduce((a, e) => a + e.size, 0);
    let written = 0;
    const zip = new ZipWriter({ write: async (b) => { await sink.write(b); written += b.length; } });
    let fileNo = 0;
    for (const e of entries) {
      throwIfCancelled(signal);
      const tick = async function* () {
        for await (const c of e.chunks()) {
          yield c;
          stage('zip')({ done: written, total: totalBytes, label: `Writing the zip: file ${fileNo + 1} of ${entries.length}` });
        }
      };
      await zip.addFile(e.name, e.size, tick());
      fileNo++;
    }
    await zip.finish();
    stage('zip')({ done: totalBytes, total: totalBytes, label: 'Finishing the zip' });
    const sinkResult = await sink.close();
    return { zipBytes: zip.bytesWritten, shaders, sinkResult, tag: build.tag };
  } catch (e) {
    try { await sink.abort?.(); } catch { /* ignore */ }
    throw e;
  } finally {
    signal?.removeEventListener('abort', onAbort);
    workers.killAll();
  }
}
