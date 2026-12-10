import test from 'node:test';
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import CONFIG from '../config.js';
import { forConsole, isPublished } from '../js/console.js';
import { fetchBuild } from '../js/pipeline.js';

const bytes = (s) => new TextEncoder().encode(s);
const sha = (b) => createHash('sha256').update(b).digest('hex');

test('each console takes its own NRO and settings, installed under the usual names', () => {
  for (const edition of CONFIG.editions) {
    const one = forConsole(CONFIG, edition, 'switch1');
    const two = forConsole(CONFIG, edition, 'switch2');
    assert.equal(one.edition.nro, edition.nro);
    assert.equal(one.config.build.toml, 'masseffect.toml');
    assert.equal(two.edition.nro, edition.nroSwitch2);
    assert.match(two.edition.nro, /-switch2\.nro$/);
    assert.equal(two.config.build.toml, 'masseffect-switch2.toml');
    assert.equal(two.config.files.toml, 'masseffect.toml');
    assert.equal(two.config.files.nro, 'masseffect-nx.nro');
  }
  assert.throws(() => forConsole(CONFIG, CONFIG.editions[0], 'wii'));
});

test('a release without a Switch 2 build is not offered for Switch 2', () => {
  const edition = CONFIG.editions[1];
  const assets = { [edition.nro]: {}, 'masseffect.toml': {} };
  assert.equal(isPublished(CONFIG, edition, 'switch1', assets), true);
  assert.equal(isPublished(CONFIG, edition, 'switch2', assets), false);
  assert.equal(isPublished(CONFIG, edition, 'switch2', { ...assets, [edition.nroSwitch2]: {} }), false);
  assert.equal(isPublished(CONFIG, edition, 'switch2', { [edition.nroSwitch2]: {}, 'masseffect-switch2.toml': {} }), true);
  assert.equal(isPublished(CONFIG, edition, 'switch2', null), true);
});

test('the Switch 2 download is checked against the Switch 2 entries of the manifest', async () => {
  const edition = CONFIG.editions[1];
  const nro = bytes('switch 2 program');
  const toml = bytes('switch 2 settings');
  const files = {
    'releases/manifest.json': bytes(JSON.stringify({ tag: 'v9', assets: {
      [edition.nroSwitch2]: { size: nro.length, sha256: sha(nro) },
      'masseffect-switch2.toml': { size: toml.length, sha256: sha(toml) },
      'masseffect.toml': { size: 1, sha256: 'wrong' },
    } })),
    [`releases/${edition.nroSwitch2}`]: nro,
    'masseffect-switch2.toml': toml,
  };
  const fetched = [];
  const fetchImpl = async (url) => {
    const path = String(url).replace('http://site/', '');
    fetched.push(path);
    return files[path] ? new Response(files[path]) : new Response('', { status: 404 });
  };
  const target = forConsole(CONFIG, edition, 'switch2');
  const build = await fetchBuild(target.config, target.edition, { baseUrl: 'http://site/', fetchImpl, progress: () => {} });
  assert.deepEqual(build.nro, nro);
  assert.deepEqual(build.toml, toml);
  assert.ok(!fetched.includes(`releases/${edition.nro}`));
});
