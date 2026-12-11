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
function createStore({ cfgDir, games, fetchBytes = download, defaultCatalog = 'https://raw.githubusercontent.com/joh71022-cmyk/arclink-mods/main/catalog.json' }) {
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
      await expand(j); catalog = j; error = '';
    } catch (e) { error = 'Could not read the mod catalog: ' + e.message; catalog = catalog || { games: {} }; }
    catalogAt = Date.now(); return catalog;
  }
  // A catalog can pull in other catalogs ("include") and point at GitHub projects ("repos"): the PC then finds each project's newest release by itself.
  const RAW = /^https:\/\/raw\.githubusercontent\.com\//i, REPO = /^[\w.-]+\/[\w.-]+$/;
  async function expand(j) {
    for (const url of (Array.isArray(j.include) ? j.include : []).slice(0, 5)) {
      if (!RAW.test(url)) continue;
      try {
        const o = JSON.parse((await fetchBytes(url)).toString('utf8').replace(/^\uFEFF/, ''));
        for (const [id, e] of Object.entries(o.games || {})) {
          const t = j.games[id] || (j.games[id] = { name: e.name });
          for (const k of ['mods', 'packs', 'repos']) if (Array.isArray(e[k])) t[k] = (t[k] || []).concat(e[k]);
          if (e.bepinex && !t.bepinex) t.bepinex = e.bepinex;
          if (e.melonloader && !t.melonloader) t.melonloader = e.melonloader;
        }
      } catch {}
    }
    for (const e of Object.values(j.games)) {
      for (const r of (e.repos || []).slice(0, 30)) {
        if (!r || !ID.test(r.id) || !REPO.test(r.repo || '')) continue;
        try {
          const rel = JSON.parse((await fetchBytes('https://api.github.com/repos/' + r.repo + '/releases/latest')).toString('utf8'));
          const re = new RegExp(r.asset || '\\.(zip|dll)$', 'i'), a = (rel.assets || []).find(x => re.test(x.name));
          if (!a) continue;
          (e.mods = e.mods || []).push({ id: r.id, name: r.name || r.repo, description: r.description || ('Latest release ' + (rel.tag_name || '')), url: a.browser_download_url,
            sha256: /^sha256:[0-9a-f]{64}$/i.test(a.digest || '') ? a.digest.slice(7) : '', install: r.install || 'bepinex-plugin', fromRepo: true });
        } catch {}
      }
    }
  }
  const allowed = entry => (entry.mods || []).filter(m => m && ID.test(m.id) && !isCheat(m));

  // One flat list (no nesting), so the headset's small JSON reader can use it too.
  // What the mod loader said at the game's last start: which of our mods loaded and which failed, so "installed" is never a guess.
  function health(g, rec) {
    const out = {}; let log = '';
    try { log = fs.readFileSync(path.join(g.dir, 'BepInEx', 'LogOutput.log'), 'utf8'); } catch {}
    const norm = x => String(x).toLowerCase().replace(/[^a-z0-9]/g, '');
    for (const [id, m] of Object.entries(rec.mods || {})) {
      const key = norm(m.name), keyId = norm(id);
      if (!log) { out[id] = 'Not started yet. Launch the game once.'; continue; }
      const bad = log.split('\n').find(l => /Could not load|Skipping|Error.*\[/.test(l) && (norm(l).includes(key) || norm(l).includes(keyId)));
      const ok = log.split('\n').find(l => /Loading \[/.test(l) && (norm(l).includes(key) || norm(l).includes(keyId)));
      out[id] = bad ? 'Failed: ' + bad.replace(/^\[[^\]]*\]\s*/, '').slice(0, 120) : ok ? 'Loaded in the last game start' : 'Not seen in the last game start';
    }
    return out;
  }
  async function list(force) {
    const c = await load(force), items = [];
    const clean = s => String(s || '').replace(/[{}\[\]"\\\x00-\x1f]/g, ' ').slice(0, 160);
    for (const g of games()) {
      const entry = c.games[g.id], have = (db[g.id] || {}).mods || {};
      if (!entry && !Object.keys(have).length) continue;
      const mods = allowed(entry || {}), gn = clean(g.name), hl = health(g, db[g.id] || {});
      for (const p of (entry && entry.packs) || []) {
        const ids = p.mods || [];
        if (!ID.test(p.id) || !ids.length || !ids.every(id => mods.some(m => m.id === id))) continue;   // a pack with a missing or blocked mod is hidden
        items.push({ g: g.id, gn, k: 'pack', id: p.id, n: clean(p.name), d: clean(p.description || ids.join(', ')), on: ids.every(id => have[id]) });
      }
      for (const m of mods) items.push({ g: g.id, gn, k: 'mod', id: m.id, n: clean(m.name), d: clean(m.description), on: !!have[m.id], st: have[m.id] ? clean(hl[m.id]) : '' });
      for (const [id, m] of Object.entries(have)) if (!mods.some(x => x.id === id)) items.push({ g: g.id, gn, k: 'mod', id, n: clean(m.name), d: 'No longer in the catalog', on: true });
    }
    return { items, error, busy, source: source() };
  }

  async function verified(item) {
    const pinned = /^[0-9a-f]{64}$/i.test(item.sha256 || '');
    if (!pinned && !item.fromRepo) throw new Error('The catalog has no valid SHA-256 for this file');
    const data = await fetchBytes(item.url);
    if (!pinned) return data;   // a GitHub release asset without a published hash: GitHub over https is the only check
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
  // MelonLoader (what current Gorilla Tag mods use): the loader goes beside the game's exe, mods go in Mods/.
  const SKIP = /^(manifest\.json|readme(\.md)?|icon\.png|license(\.(md|txt))?|changelog(\.md)?)$/i;
  async function installMelon(g, entry, rec) {
    if (fs.existsSync(path.join(g.dir, 'MelonLoader'))) return;
    if (!entry.melonloader) throw new Error('This game needs MelonLoader and the catalog has no download for it');
    await extract(await verified(entry.melonloader), (out, files) => {
      for (const f of files) {
        if (SKIP.test(f)) continue;
        const to = path.join(g.dir, f); if (fs.existsSync(to)) continue;
        fs.mkdirSync(path.dirname(to), { recursive: true }); fs.copyFileSync(path.join(out, f), to); rec.loader.push(f);
      }
    });
  }
  async function installMelonMod(g, entry, rec, m) {
    const data = await verified(m);
    await installMelon(g, entry, rec);
    const files = [];
    try {
      await extract(data, (out, list) => {
        for (const f of list) {
          if (SKIP.test(f)) continue;
          const rel = f.includes(path.sep) ? f : path.join('Mods', f);   // a loose file at the top of the zip is a mod: Mods/
          const to = path.join(g.dir, rel);
          if (fs.existsSync(to)) throw new Error(rel + ' already exists and was not made by ArcLink');
          fs.mkdirSync(path.dirname(to), { recursive: true }); fs.copyFileSync(path.join(out, f), to); files.push(rel);
        }
        if (!files.some(f => /\.dll$/i.test(f))) throw new Error('The zip has no DLL in it');
      });
    } catch (e) { removeFiles(g.dir, files); throw e; }
    rec.mods[m.id] = { name: m.name, files };
  }
  async function installOne(g, entry, rec, m) {
    if (rec.mods[m.id]) return;
    if (m.install === 'melonloader-mod') return installMelonMod(g, entry, rec, m);
    if (m.install !== 'bepinex-plugin') throw new Error(`${m.name}: install type "${m.install}" is not supported yet`);
    const data = await verified(m);
    await installLoader(g, entry, rec);
    const folder = path.join('BepInEx', 'plugins', 'ArcLink-' + m.id), dest = path.join(g.dir, folder);
    if (fs.existsSync(dest)) throw new Error(`${folder} already exists and was not made by ArcLink`);
    const files = [];
    try {
      const put = (rel, copy) => { const to = path.join(dest, rel); fs.mkdirSync(path.dirname(to), { recursive: true }); files.push(path.join(folder, rel)); copy(to); };
      if (data.length > 3 && data.readUInt32LE(0) === 0x04034b50)
        await extract(data, (out, list) => { if (!list.some(f => /\.dll$/i.test(f))) throw new Error('The zip has no DLL in it');
          const pl = 'BepInEx' + path.sep + 'plugins' + path.sep;
          if (list.every(f => f.startsWith(pl))) {   // the zip already has the BepInEx/plugins layout: unpack it as it is, never over an existing file
            for (const f of list) { const to = path.join(g.dir, f); if (fs.existsSync(to)) throw new Error(f + ' already exists and was not made by ArcLink'); fs.mkdirSync(path.dirname(to), { recursive: true }); fs.copyFileSync(path.join(out, f), to); files.push(f); }
            return;
          } for (const f of list) put(f, to => fs.copyFileSync(path.join(out, f), to)); });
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
          let others = []; try { others = walk(path.join(g.dir, 'BepInEx', 'plugins')); } catch {} try { others = others.concat(walk(path.join(g.dir, 'Mods'))); } catch {}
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
