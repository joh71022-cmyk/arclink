// ArcLink mod store: reads a mod catalog (JSON on GitHub) and installs or removes mods for installed Steam games.
// Catalog format: see mods-catalog.sample.json. Every download must match its SHA-256 or it is thrown away.
const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const { execFile } = require('child_process');

// Mods that give unfair advantages get accounts banned, so they are never listed or installed.
// A word list only catches honest labels: the real control is what you put in your catalog.
const CHEAT = /cheat|hack|mod[\s_-]*menu|aim[\s_-]*bot|wall[\s_-]*hack|\besp\b|god[\s_-]*mode|no[\s_-]*clip|tag[\s_-]*(aura|gun)|long[\s_-]*arms|trainer|exploit|anti[\s_-]*ban/i;
const isCheat = m => !!m.unfair || CHEAT.test([m.id, m.name, m.description, m.url].join(' '));
const ANTICHEAT = ['EasyAntiCheat', 'BattlEye'];
const ID = /^[a-z0-9][a-z0-9_-]{0,48}$/i;
const MAX_BYTES = 200 * 1024 * 1024;

async function download(url) {
  if (!/^https:\/\//i.test(url)) throw new Error('Download links must start with https://');
  const res = await fetch(url, { signal: AbortSignal.timeout(180000) });
  if (!res.ok) throw new Error(`Download failed (${res.status})`);
  if (!res.url.startsWith('https://')) throw new Error('Download was redirected to an insecure address');
  const parts = []; let size = 0;
  for await (const c of res.body) { size += c.length; if (size > MAX_BYTES) throw new Error('Download is too large'); parts.push(c); }
  return Buffer.concat(parts);
}

function unzip(zip, dest) {   // Windows' own tar reads zip files and refuses paths that climb out of the folder
  const tar = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'tar.exe');
  return new Promise((res, rej) => execFile(tar, ['-xf', zip, '-C', dest], e => e ? rej(new Error('Could not unpack the zip')) : res()));
}
function walk(dir, base = dir, out = []) {
  for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
    const p = path.join(dir, e.name);
    if (e.isDirectory()) walk(p, base, out); else if (e.isFile()) out.push(path.relative(base, p));
  }
  return out;
}

// games: () => [{id,name,dir}] · cfgDir: where installed.json and settings live · fetchBytes: swapped out by the test
function createStore({ cfgDir, games, fetchBytes = download, defaultCatalog = path.join(__dirname, 'mods-catalog.sample.json') }) {
  const settingsFile = path.join(cfgDir, 'mods.json'), dbFile = path.join(cfgDir, 'mods-installed.json');
  const readJson = (f, d) => { try { return JSON.parse(fs.readFileSync(f, 'utf8')); } catch { return d; } };
  const writeJson = (f, v) => { fs.mkdirSync(cfgDir, { recursive: true }); fs.writeFileSync(f + '.tmp', JSON.stringify(v, null, 1)); fs.renameSync(f + '.tmp', f); };
  const db = readJson(dbFile, {});   // { appid: { dir, loader: [files], mods: { id: { name, files } } } }
  let catalog = null, catalogAt = 0, error = '', busy = false;
  const source = () => process.env.ARCLINK_MOD_CATALOG || readJson(settingsFile, {}).catalogUrl || defaultCatalog;

  function setSource(url) {
    url = String(url || '').trim();
    if (url && !/^https:\/\/raw\.githubusercontent\.com\//i.test(url)) throw new Error('Use a raw.githubusercontent.com link');
    writeJson(settingsFile, { catalogUrl: url }); catalog = null;
  }
  async function load(force) {
    if (catalog && !force && Date.now() - catalogAt < 300000) return catalog;
    const src = source();
    try {
      const raw = /^https?:/i.test(src) ? await fetchBytes(src) : fs.readFileSync(src);
      const j = JSON.parse(raw.toString('utf8').replace(/^\uFEFF/, ''));
      if (!j || typeof j.games !== 'object') throw new Error('the file has no "games" section');
      catalog = j; error = '';
    } catch (e) { error = 'Could not read the mod catalog: ' + e.message; catalog = catalog || { games: {} }; }
    catalogAt = Date.now(); return catalog;
  }
  const allowed = entry => (entry.mods || []).filter(m => m && ID.test(m.id) && !isCheat(m));

  // One flat list (no nesting), so the headset's small JSON reader can use it too.
  async function list(force) {
    const c = await load(force), items = [];
    const clean = s => String(s || '').replace(/[{}\[\]"\\\x00-\x1f]/g, ' ').slice(0, 160);
    for (const g of games()) {
      const entry = c.games[g.id], have = (db[g.id] || {}).mods || {};
      if (!entry && !Object.keys(have).length) continue;
      const mods = allowed(entry || {}), gn = clean(g.name);
      for (const p of (entry && entry.packs) || []) {
        const ids = p.mods || [];
        if (!ID.test(p.id) || !ids.length || !ids.every(id => mods.some(m => m.id === id))) continue;   // a pack with a missing or blocked mod is hidden
        items.push({ g: g.id, gn, k: 'pack', id: p.id, n: clean(p.name), d: clean(p.description || ids.join(', ')), on: ids.every(id => have[id]) });
      }
      for (const m of mods) items.push({ g: g.id, gn, k: 'mod', id: m.id, n: clean(m.name), d: clean(m.description), on: !!have[m.id] });
      for (const [id, m] of Object.entries(have)) if (!mods.some(x => x.id === id)) items.push({ g: g.id, gn, k: 'mod', id, n: clean(m.name), d: 'No longer in the catalog', on: true });
    }
    return { items, error, busy, source: source() };
  }

  async function verified(item) {
    if (!/^[0-9a-f]{64}$/i.test(item.sha256 || '')) throw new Error('The catalog has no valid SHA-256 for this file');
    const data = await fetchBytes(item.url);
    if (crypto.createHash('sha256').update(data).digest('hex') !== item.sha256.toLowerCase()) throw new Error('The download did not match its SHA-256, so it was not installed');
    return data;
  }
  async function extract(data, fn) {
    fs.mkdirSync(cfgDir, { recursive: true });
    const tmp = fs.mkdtempSync(path.join(cfgDir, 'unpack-'));
    try {
      const zip = path.join(tmp, 'a.zip'), out = path.join(tmp, 'x'); fs.writeFileSync(zip, data); fs.mkdirSync(out);
      await unzip(zip, out); return await fn(out, walk(out));
    } finally { fs.rmSync(tmp, { recursive: true, force: true }); }
  }
  // Existing files are never overwritten, so removing only ever deletes what ArcLink added.
  function removeFiles(dir, files) {
    for (const f of files) {
      const p = path.resolve(dir, f);
      if (!p.startsWith(path.resolve(dir) + path.sep)) continue;
      fs.rmSync(p, { force: true });
      for (let d = path.dirname(p); d.length > path.resolve(dir).length; d = path.dirname(d)) { try { fs.rmdirSync(d); } catch { break; } }
    }
  }

  async function installLoader(g, entry, rec) {
    if (fs.existsSync(path.join(g.dir, 'BepInEx', 'core'))) return;   // already there, whoever put it there
    if (!entry.bepinex) throw new Error('This game needs BepInEx and the catalog has no download for it');
    await extract(await verified(entry.bepinex), (out, files) => {
      const root = files.find(f => path.basename(f).toLowerCase() === 'winhttp.dll');   // some packs wrap everything in a folder
      if (!root) throw new Error('That BepInEx zip has no winhttp.dll');
      const pre = path.dirname(root) === '.' ? '' : path.dirname(root) + path.sep;
      for (const f of files) {
        if (!f.startsWith(pre)) continue;
        const rel = f.slice(pre.length), to = path.join(g.dir, rel);
        if (fs.existsSync(to)) continue;
        fs.mkdirSync(path.dirname(to), { recursive: true }); fs.copyFileSync(path.join(out, f), to); rec.loader.push(rel);
      }
    });
  }
  async function installOne(g, entry, rec, m) {
    if (rec.mods[m.id]) return;
    if (m.install !== 'bepinex-plugin') throw new Error(`${m.name}: install type "${m.install}" is not supported yet`);
    const data = await verified(m);
    await installLoader(g, entry, rec);
    const folder = path.join('BepInEx', 'plugins', 'ArcLink-' + m.id), dest = path.join(g.dir, folder);
    if (fs.existsSync(dest)) throw new Error(`${folder} already exists and was not made by ArcLink`);
    const files = [];
    try {
      const put = (rel, copy) => { const to = path.join(dest, rel); fs.mkdirSync(path.dirname(to), { recursive: true }); files.push(path.join(folder, rel)); copy(to); };
      if (data.length > 3 && data.readUInt32LE(0) === 0x04034b50)
        await extract(data, (out, list) => { if (!list.some(f => /\.dll$/i.test(f))) throw new Error('The zip has no DLL in it'); for (const f of list) put(f, to => fs.copyFileSync(path.join(out, f), to)); });
      else {
        if (data.readUInt16LE(0) !== 0x5A4D) throw new Error('The download is not a DLL or a zip');
        put(m.id + '.dll', to => fs.writeFileSync(to, data));
      }
    } catch (e) { removeFiles(g.dir, files); throw e; }
    rec.mods[m.id] = { name: m.name, files };
  }

  // op 'install' | 'remove', with either mod (id) or pack (id)
  async function act({ op, game, mod, pack }) {
    if (busy) throw new Error('Another mod is still being installed');
    busy = true;
    try {
      const entry = (await load()).games[game] || {};
      const g = games().find(x => x.id === String(game));
      if (!g || !g.dir || !fs.existsSync(g.dir)) throw new Error('That game is not installed');
      const rec = db[g.id] || { dir: g.dir, loader: [], mods: {} };
      let ids = [mod];
      if (pack) { const p = (entry.packs || []).find(x => x.id === pack); if (!p) throw new Error('No such mod pack'); ids = p.mods || []; }
      try {
        if (op === 'install') {
          if (ANTICHEAT.some(a => fs.existsSync(path.join(g.dir, a)))) throw new Error(`${g.name} uses anti-cheat, so mods could get your account banned`);
          const mods = ids.map(id => { const m = allowed(entry).find(x => x.id === id); if (!m) throw new Error('That mod is not available'); return m; });
          const added = [];
          try { for (const m of mods) if (!rec.mods[m.id]) { await installOne(g, entry, rec, m); added.push(m.id); } }
          catch (e) { for (const id of added) { removeFiles(g.dir, rec.mods[id].files); delete rec.mods[id]; } throw e; }   // a pack goes in whole or not at all
        } else if (op === 'remove') {
          for (const id of ids) if (rec.mods[id]) { removeFiles(g.dir, rec.mods[id].files); delete rec.mods[id]; }
        } else throw new Error('Unknown action');
      } finally {
        if (!Object.keys(rec.mods).length) {   // last mod gone: take our BepInEx out too, unless other plugins now rely on it
          let others = []; try { others = walk(path.join(g.dir, 'BepInEx', 'plugins')); } catch {}
          if (!others.length) { removeFiles(g.dir, rec.loader); rec.loader = []; }
        }
        if (Object.keys(rec.mods).length || rec.loader.length) db[g.id] = rec; else delete db[g.id];
        writeJson(dbFile, db);
      }
      return `${op === 'install' ? 'Installed' : 'Removed'}. Restart ${g.name} if it is running.`;
    } finally { busy = false; }
  }
  return { list, act, setSource };
}
module.exports = { createStore, isCheat };
