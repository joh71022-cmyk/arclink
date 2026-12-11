// Auto updater. While ArcLink runs, it downloads a newer release from GitHub into _update. The next start installs it,
// keeping the replaced files in _update_backup. Every download must match the SHA-256 GitHub lists for it.
const fs = require('fs'), path = require('path'), crypto = require('crypto');
const { execFileSync } = require('child_process');
const REPO = 'joh71022-cmyk/arclink', ASSET = 'ArcLink-Update.zip';
const read = f => { try { return parseInt(fs.readFileSync(f, 'utf8'), 10) || 0; } catch { return 0; } };
const version = root => read(path.join(root, 'version.txt'));
const tar = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'tar.exe');

function walk(dir, base = dir, out = []) {
  for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
    const p = path.join(dir, e.name);
    if (e.isDirectory()) walk(p, base, out); else if (e.isFile()) out.push(path.relative(base, p));
  }
  return out;
}
// Returns true when a waiting update was installed. If any file can't be replaced, everything is put back.
function apply(root) {
  const dir = path.join(root, '_update'), ready = path.join(dir, 'ready');
  if (!fs.existsSync(ready)) return false;
  const files = path.join(dir, 'files'), backup = path.join(root, '_update_backup'), done = [];
  try {
    if (read(path.join(files, 'version.txt')) <= version(root)) return false;
    fs.rmSync(backup, { recursive: true, force: true });
    const list = walk(files).sort((a, b) => (a === 'version.txt') - (b === 'version.txt'));   // version last: it marks success
    for (const f of list) {
      const to = path.join(root, f), old = path.join(backup, f), had = fs.existsSync(to);
      if (had) { fs.mkdirSync(path.dirname(old), { recursive: true }); fs.copyFileSync(to, old); }
      done.push([to, had ? old : null]);
      fs.mkdirSync(path.dirname(to), { recursive: true }); fs.copyFileSync(path.join(files, f), to);
    }
    return true;
  } catch (e) {
    for (const [to, old] of done) { try { if (old) fs.copyFileSync(old, to); else fs.rmSync(to, { force: true }); } catch {} }
    console.log('  Update could not be installed, kept the old version: ' + e.message); return false;
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
}
async function check(root, get = fetch) {
  const rel = await (await get(`https://api.github.com/repos/${REPO}/releases?per_page=10`, { headers: { 'User-Agent': 'ArcLink' } })).json();
  if (!Array.isArray(rel)) return 0;
  const num = r => +(/^v(\d+)$/.exec(r.tag_name) || [])[1] || 0;
  const r = rel.filter(x => !x.draft && num(x) > version(root) && x.assets.some(a => a.name === ASSET)).sort((a, b) => num(b) - num(a))[0];
  if (!r) return 0;
  const dir = path.join(root, '_update');
  if (fs.existsSync(path.join(dir, 'ready')) && read(path.join(dir, 'ready')) >= num(r)) return num(r);
  const a = r.assets.find(x => x.name === ASSET), sha = /^sha256:([0-9a-f]{64})$/.exec(a.digest || '');
  if (!sha) throw new Error('release has no SHA-256');
  const data = Buffer.from(await (await get(a.browser_download_url, { signal: AbortSignal.timeout(600000) })).arrayBuffer());
  if (crypto.createHash('sha256').update(data).digest('hex') !== sha[1]) throw new Error('download did not match its SHA-256');
  fs.rmSync(dir, { recursive: true, force: true }); fs.mkdirSync(path.join(dir, 'files'), { recursive: true });
  const zip = path.join(dir, 'u.zip'); fs.writeFileSync(zip, data);
  execFileSync(tar, ['-xf', zip, '-C', path.join(dir, 'files')], { windowsHide: true }); fs.rmSync(zip);
  if (read(path.join(dir, 'files', 'version.txt')) !== num(r)) { fs.rmSync(dir, { recursive: true, force: true }); throw new Error('package version does not match the release'); }
  fs.writeFileSync(path.join(dir, 'ready'), String(num(r)));
  return num(r);
}
module.exports = { version, apply, check };
