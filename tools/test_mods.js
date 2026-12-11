// node tools/test_mods.js — installs and removes mods in a throwaway game folder (no network).
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');
const { execFileSync } = require('child_process');
const { createStore, isCheat } = require('../mods');

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'arclink-mods-'));
const game = path.join(tmp, 'game'), cfg = path.join(tmp, 'cfg'), src = path.join(tmp, 'src');
fs.mkdirSync(game); fs.writeFileSync(path.join(game, 'Game.exe'), 'game');
fs.mkdirSync(path.join(src, 'BepInExPack', 'BepInEx', 'core'), { recursive: true });
fs.writeFileSync(path.join(src, 'BepInExPack', 'winhttp.dll'), 'loader');
fs.writeFileSync(path.join(src, 'BepInExPack', 'BepInEx', 'core', 'BepInEx.dll'), 'core');
const zip = path.join(tmp, 'bep.zip');
execFileSync(path.join(process.env.SystemRoot, 'System32', 'tar.exe'), ['-a', '-cf', zip, '-C', src, 'BepInExPack']);

const files = { 'https://x/bep.zip': fs.readFileSync(zip), 'https://x/a.dll': Buffer.from('MZ mod a'), 'https://x/b.dll': Buffer.from('MZ mod b') };
const entry = u => ({ url: u, sha256: crypto.createHash('sha256').update(files[u]).digest('hex') });
const catalog = path.join(tmp, 'catalog.json');
fs.writeFileSync(catalog, JSON.stringify({ games: { 1: {
  bepinex: entry('https://x/bep.zip'),
  mods: [
    { id: 'a', name: 'A', install: 'bepinex-plugin', ...entry('https://x/a.dll') },
    { id: 'b', name: 'B', install: 'bepinex-plugin', ...entry('https://x/b.dll') },
    { id: 'bad', name: 'Bad hash', install: 'bepinex-plugin', url: 'https://x/a.dll', sha256: '0'.repeat(64) },
    { id: 'menu', name: 'Gorilla Mod Menu', install: 'bepinex-plugin', ...entry('https://x/a.dll') },
  ],
  packs: [{ id: 'both', name: 'Both', mods: ['a', 'b'] }, { id: 'broken', name: 'Broken', mods: ['a', 'bad'] }],
} } }));

const store = createStore({ cfgDir: cfg, games: () => [{ id: '1', name: 'Test', dir: game }], fetchBytes: async u => files[u], defaultCatalog: catalog });
const has = f => fs.existsSync(path.join(game, f));
const tree = () => fs.readdirSync(game).sort();

(async () => {
  assert(isCheat({ name: 'Gorilla Mod Menu' }) && !isCheat({ name: 'Clock' }));
  let l = await store.list();
  assert.deepStrictEqual(l.items.map(x => x.id), ['both', 'broken', 'a', 'b', 'bad'], 'cheat mod must not be listed');
  await assert.rejects(store.act({ op: 'install', game: '1', mod: 'menu' }));
  await assert.rejects(store.act({ op: 'install', game: '1', mod: 'bad' }), /SHA-256/);
  assert.deepStrictEqual(tree(), ['Game.exe']);

  await store.act({ op: 'install', game: '1', mod: 'a' });
  assert(has('winhttp.dll') && has('BepInEx/core/BepInEx.dll') && has('BepInEx/plugins/ArcLink-a/a.dll'));
  assert((await store.list()).items.find(x => x.id === 'a').on);
  await store.act({ op: 'remove', game: '1', mod: 'a' });
  assert.deepStrictEqual(tree(), ['Game.exe'], 'uninstall leaves the game as it was');

  await assert.rejects(store.act({ op: 'install', game: '1', pack: 'broken' }), /SHA-256/);
  assert.deepStrictEqual(tree(), ['Game.exe'], 'a failed pack leaves nothing behind');
  await store.act({ op: 'install', game: '1', pack: 'both' });
  assert(has('BepInEx/plugins/ArcLink-a/a.dll') && has('BepInEx/plugins/ArcLink-b/b.dll'));
  await store.act({ op: 'remove', game: '1', pack: 'both' });
  assert.deepStrictEqual(tree(), ['Game.exe']);

  fs.mkdirSync(path.join(game, 'EasyAntiCheat'));
  await assert.rejects(store.act({ op: 'install', game: '1', mod: 'a' }), /anti-cheat/);
  console.log('mods: all tests passed');
})().catch(e => { console.error(e); process.exitCode = 1; }).finally(() => fs.rmSync(tmp, { recursive: true, force: true }));
