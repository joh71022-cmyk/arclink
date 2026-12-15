if (!process.env.NO_OPEN) { try { if (require('./update').apply(__dirname)) {   // an update was waiting: run the new version instead of this file
  require('child_process').spawnSync(process.execPath, [__filename], { stdio: 'inherit', cwd: __dirname }); process.exit(0); } } catch (e) { console.log('  Update skipped: ' + e.message); } }
// ArcLink server â€” HTTPS + WebSocket signaling for PC -> headset streaming.
const https = require('https');
const http = require('http');
const fs = require('fs');
const path = require('path');
const os = require('os');
const { exec, spawn } = require('child_process');
const { WebSocketServer } = require('ws');
const dgram = require('dgram');
const udp = dgram.createSocket('udp4');
const Update = require('./update'), APP_VERSION = Update.version(__dirname);
if (!process.env.NO_OPEN) { const look = () => Update.check(__dirname).then(v => { if (v) console.log(`  Update v${v} downloaded: it installs the next time ArcLink starts`); }).catch(e => console.log('  Update check: ' + e.message)); setTimeout(look, 15000); setInterval(look, 6 * 3600e3); }
const PSHIFT = +process.env.ARCLINK_PORT_SHIFT || 0;   // tests run a second copy beside the real one
const XR_PORT = 9944 + PSHIFT; // ArcLink XR runtime listens here for tracking
const selfsigned = require('selfsigned');

const PORT = Number(process.env.PORT) || 8443;
// Never let one bad event take ArcLink down: log it and keep serving.
process.on('uncaughtException', e => console.log('  Error (kept running):', e && e.stack || e));
process.on('unhandledRejection', e => console.log('  Error (kept running):', e && e.stack || e));
const PUB = path.join(__dirname, 'public');
const CERT = path.join(__dirname, 'cert.json');

function lanIPs() {
  const out = [];
  for (const list of Object.values(os.networkInterfaces()))
    for (const i of list || []) if (i.family === 'IPv4' && !i.internal) out.push(i.address);
  return out;
}

// WebXR needs a secure context, so we serve HTTPS with a self-signed cert.
function getCert() {
  const ips = lanIPs();
  if (fs.existsSync(CERT)) {
    const c = JSON.parse(fs.readFileSync(CERT, 'utf8'));
    if (JSON.stringify(c.ips) === JSON.stringify(ips)) return c;
  }
  const alt = [{ type: 2, value: 'localhost' }, { type: 7, ip: '127.0.0.1' }, ...ips.map(ip => ({ type: 7, ip }))];
  const p = selfsigned.generate([{ name: 'commonName', value: 'ArcLink' }], {
    days: 3650, keySize: 2048, algorithm: 'sha256',
    extensions: [{ name: 'subjectAltName', altNames: alt }],
  });
  const c = { key: p.private, cert: p.cert, ips };
  fs.writeFileSync(CERT, JSON.stringify(c));
  return c;
}

const MIME = { '.exe': 'application/octet-stream', '.zip': 'application/zip', '.txt': 'text/plain; charset=utf-8', '.apk': 'application/vnd.android.package-archive', '.png': 'image/png', '.jpg': 'image/jpeg', '.webmanifest': 'application/manifest+json', '.html': 'text/html', '.js': 'text/javascript', '.css': 'text/css', '.svg': 'image/svg+xml', '.json': 'application/json' };
const isLocal = a => a === '127.0.0.1' || a === '::1' || a === '::ffff:127.0.0.1';

const { key, cert } = getCert();
function handler(req, res) {
  let url = req.url.split('?')[0];
  if (url === '/') url = isLocal(req.socket.remoteAddress) ? '/host.html' : '/vr.html';
  if (url === '/host') url = '/host.html';
  if (url === '/vr') url = '/vr.html';
  if (url === '/api/info') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({ ips: lanIPs(), port: PORT }));
  }
  if (url === '/api/debug/snap' && isLocal(req.socket.remoteAddress)) {
    try { const b = fs.readFileSync(path.join(os.tmpdir(), 'arclink_mirror.bmp')); res.writeHead(200, { 'Content-Type': 'application/octet-stream' }); return res.end(b); } catch { res.writeHead(404); return res.end(); }
  }
  if (url === '/api/games') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({ games: steamGames().map(({ id, name, vr }) => ({ id, name, vr })), xr }));
  }
  let m;
  if ((m = url.match(/^\/api\/art\/(\d+)$/))) {
    const f = gameArt(m[1]); if (!f) { res.writeHead(404); return res.end(); }
    res.writeHead(200, { 'Content-Type': 'image/jpeg', 'Cache-Control': 'max-age=86400' });
    return fs.createReadStream(f).pipe(res);
  }
  if ((m = url.match(/^\/api\/launch\/(\d+)$/)) && req.method === 'POST') {
    const g = steamGames().find(x => x.id === m[1]);
    if (g) launchGame(g);
    res.writeHead(g ? 200 : 404); return res.end();
  }
  const publicRoot = path.resolve(PUB);
  const file = path.resolve(publicRoot, `.${url}`);
  const relative = path.relative(publicRoot, file);
  if (relative === '..' || relative.startsWith(`..${path.sep}`) || path.isAbsolute(relative)) { res.writeHead(403); return res.end(); }
  fs.stat(file, (err, st) => {   // streamed in pieces, so a 40 MB download doesn't stall the video relay
    if (err || !st.isFile()) { res.writeHead(404); return res.end('Not found'); }
    res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream', 'Content-Length': st.size, 'Cache-Control': 'no-store' });
    if (req.method === 'HEAD') return res.end();
    fs.createReadStream(file).on('error', () => res.destroy()).pipe(res);
  });
}
const server = https.createServer({ key, cert }, handler);
// Plain HTTP on localhost only: the PC dashboard opens with no certificate warning (localhost is a secure context).
const local = http.createServer(handler);
// Plain-HTTP install page on the Wi-Fi: type the PC's address in the headset browser, no certificate warning, one button.
const INSTALL_PAGE = `<!doctype html><meta name=viewport content="width=device-width"><title>ArcLink</title>
<body style="margin:0;min-height:100vh;display:grid;place-items:center;background:#000;color:#fff;font:20px system-ui;text-align:center">
<div><h1 style="font-weight:600">ArcLink for Quest</h1><a href="/ArcLink.apk" download style="display:inline-block;padding:22px 44px;background:#fff;color:#000;border-radius:14px;text-decoration:none;font-weight:600">Download the app</a>
<p style="color:#a0a0a0;max-width:520px">Then open it from Files, under Downloads. Developer Mode must be on.<br>After that, open ArcLink from Library, Unknown sources. It finds this PC by itself.</p></div>`;
const lanInstall = http.createServer((req, res) => {
  if (req.url.split('?')[0] === '/ArcLink.apk') { const f = path.join(__dirname, 'public', 'ArcLink.apk');
    return fs.stat(f, (e, st) => { if (e) { res.writeHead(404); return res.end(); } res.writeHead(200, { 'Content-Type': 'application/vnd.android.package-archive', 'Content-Length': st.size, 'Content-Disposition': 'attachment; filename="ArcLink.apk"' }); fs.createReadStream(f).pipe(res); }); }
  res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' }); res.end(INSTALL_PAGE);
});
let installPort = 80;
lanInstall.on('error', () => { if (installPort === 80) { installPort = 8080; lanInstall.listen(8080, '0.0.0.0'); } });
if (!process.env.NO_OPEN) lanInstall.listen(80, '0.0.0.0');

const MDNS = /[0-9a-f-]{36}\.local/gi;
function fixMdns(m, ip) {
  if (m.candidate && m.candidate.candidate) return { ...m, candidate: { ...m.candidate, candidate: m.candidate.candidate.replace(MDNS, ip) } };
  if (m.sdp && m.sdp.sdp) return { ...m, sdp: { ...m.sdp, sdp: m.sdp.sdp.replace(MDNS, ip) } };
  return m;
}
// Prefer the PC IP on the same /24 as the headset; only one copy is sent per message.
function pickHostIP(clientIp) {
  const ips = lanIPs(); const pre = clientIp.split('.').slice(0, 3).join('.');
  return [ips.find(i => i.startsWith(pre + '.')) || ips[0] || '127.0.0.1'];
}

// ---- Steam library (for the VR Home launcher) ----
const STEAM = process.env.STEAM_DIR || 'C:\\Program Files (x86)\\Steam';
const SKIP = /SteamVR|Redistributable|Wallpaper Engine|Soundtrack|\bOST\b|Bonus Content|Proton|Steam Linux|SDK|Dedicated Server/i;
// Known VR titles float to the top of the launcher.
// A game counts as VR only if its folder ships a VR library (OpenXR, OpenVR/SteamVR or Oculus).
const VR_LIBS = /^(openxr_loader|openvr_api|OVRPlugin|UnityOpenXR|LibOVRRT\w*|OculusXRPlugin)\.dll$/i;
const vrCache = new Map();
const NOT_VR = new Set(['440']);   // Team Fortress 2: still ships openvr_api.dll, VR mode was removed
function isVrGame(dir) {
  if (!dir) return false; if (vrCache.has(dir)) return vrCache.get(dir);
  let found = false; const stack = [[dir, 0]];
  while (stack.length && !found) {
    const [d, depth] = stack.pop(); let ents = [];
    try { ents = fs.readdirSync(d, { withFileTypes: true }); } catch { continue; }
    for (const e of ents) { if (e.isFile() && VR_LIBS.test(e.name)) { found = true; break; } if (e.isDirectory() && depth < 4) stack.push([path.join(d, e.name), depth + 1]); }
  }
  vrCache.set(dir, found); return found;
}
let gameCache = null, gameCacheAt = 0;
function steamGames() {
  if (gameCache && Date.now() - gameCacheAt < 30000) return gameCache;
  const libs = [path.join(STEAM, 'steamapps')];
  try {
    const vdf = fs.readFileSync(path.join(STEAM, 'steamapps', 'libraryfolders.vdf'), 'utf8');
    for (const x of vdf.matchAll(/"path"\s+"([^"]+)"/g)) libs.push(path.join(x[1].replace(/\\\\/g, '\\'), 'steamapps'));
  } catch {}
  const out = new Map();
  for (const lib of libs) {
    let files = []; try { files = fs.readdirSync(lib).filter(f => /^appmanifest_\d+\.acf$/.test(f)); } catch {}
    for (const f of files) {
      try {
        const t = fs.readFileSync(path.join(lib, f), 'utf8');
        const id = (t.match(/"appid"\s+"(\d+)"/) || [])[1], name = (t.match(/"name"\s+"([^"]+)"/) || [])[1];
        const dir = (t.match(/"installdir"\s+"([^"]+)"/) || [])[1];
        if (id && name && !SKIP.test(name)) { const full = dir && path.join(lib, 'common', dir); out.set(id, { id, name, vr: !NOT_VR.has(id) && isVrGame(full), dir: full }); }
      } catch {}
    }
  }
  gameCache = [...out.values()].sort((a, b) => (b.vr - a.vr) || a.name.localeCompare(b.name)); gameCacheAt = Date.now();
  return gameCache;
}
function gameArt(id) {
  const base = path.join(STEAM, 'appcache', 'librarycache');
  for (const n of [`${id}_header.jpg`, `${id}_library_600x900.jpg`]) { const f = path.join(base, n); if (fs.existsSync(f)) return f; }
  try { // newer Steam: librarycache/<id>/<hash>/header.jpg
    const stack = [path.join(base, id)];
    while (stack.length) {
      const d = stack.pop();
      for (const e of fs.readdirSync(d, { withFileTypes: true })) {
        const p = path.join(d, e.name);
        if (e.isDirectory()) stack.push(p); else if (/^(header|library_header)\.jpg$/.test(e.name)) return p;
      }
    }
  } catch {}
  return null;
}

const NOT_GAME = /^(UnityCrashHandler|unins|crashpad|CrashReport|vc_?redist|dxsetup|UE4PrereqSetup|EasyAntiCheat|BEService|.*Setup|.*Launcher.*Helper)/i;
function gameExe(g) {
  if (!g.dir) return null;
  const pick = dir => { try { return fs.readdirSync(dir).filter(f => /\.exe$/i.test(f) && !NOT_GAME.test(f)); } catch { return []; } };
  let exes = pick(g.dir).map(f => path.join(g.dir, f));
  if (!exes.length) for (const sub of ['bin', 'Bin', 'Binaries\\Win64', 'bin\\win64', 'x64'])
    exes = exes.concat(pick(path.join(g.dir, sub)).map(f => path.join(g.dir, sub, f)));
  if (exes.length === 1) return exes[0];
  const key = g.name.toLowerCase().replace(/[^a-z0-9]/g, '');
  return exes.find(e => path.basename(e, '.exe').toLowerCase().replace(/[^a-z0-9]/g, '') === key) || null;
}
let vBitrate = 50e6;   // current stream bitrate target (bits/s)
// Popular streamers run 100-200 Mbps; bitrate is the biggest quality lever. Wi-Fi decides how much we can really use:
// the relay measures each headset's backlog and backs off by itself, so high ceilings are safe.
const QUALITY = {   // eyeW/eyeH: game render size per eye (incl. timewarp margin) · qvs: encoder quality 0-100 · lowPower: Intel VDEnc
  perf:  { name: 'Smooth',     eyeW: 1216, eyeH: 1312, qvs: 30,  lowPower: 1, scale: 100, start: 45e6, max: 80e6 },
  bal:   { name: 'Balanced',   eyeW: 1440, eyeH: 1536, qvs: 40,  lowPower: 1, scale: 100, start: 60e6, max: 100e6 },
  auto:  { name: 'Auto',       eyeW: 1440, eyeH: 1536, qvs: 40,  lowPower: 1, scale: 100, start: 60e6, max: 120e6 },
  qual:  { name: 'Sharp text', eyeW: 1664, eyeH: 1776, qvs: 50,  lowPower: 1, scale: 100, start: 80e6, max: 130e6 },
  ultra: { name: 'Ultra',    eyeW: 1872, eyeH: 2000, qvs: 60, lowPower: 1, scale: 100, start: 100e6, max: 150e6 },   // encoder measured: 4064x2176 at 72 fps in low-power mode
};
let quality = 'auto';
const CFG_DIR = path.join(process.env.LOCALAPPDATA || os.homedir(), 'ArcLink');
// Auto picks the game's render size by learning what this PC can hold at 72 fps: one step up after a smooth session,
// one step down after a slow one, remembered per game. More pixels drawn is the only real cure for a blurry picture.
const RES = [[864, 928], [1024, 1104], [1216, 1312], [1440, 1536], [1664, 1776], [1872, 2000]];
const resFile = () => path.join(CFG_DIR, 'resolution.json');
let resLearn = {}; try { resLearn = JSON.parse(fs.readFileSync(resFile(), 'utf8')); } catch {}
let resManual = -1, resFor = '';   // resManual: size locked from the dashboard (-1 = learn)
const gameKey = name => String(name || '').replace(/^OpenComposite_/, '').toLowerCase();
function resLevel(name) { if (resManual >= 0) return resManual; const v = resLearn[gameKey(name)]; return Number.isInteger(v) ? v : 3; }   // a new game starts at 1440x1536; a slow session steps it down
const fpsSamples = [];
function learnRes(app) {
  if (resManual >= 0 || quality !== 'auto' || fpsSamples.length < 30) { fpsSamples.length = 0; return; }
  const s = fpsSamples.slice(10).sort((a, b) => a - b); fpsSamples.length = 0;
  const low = s[Math.floor(s.length * 0.1)], mid = s[Math.floor(s.length / 2)], k = gameKey(app), cur = resLevel(app);
  const next = low >= 68 && vBitrate >= QUALITY.auto.start * 0.9 ? Math.min(3, cur + 1) : mid < 66 ? Math.max(0, cur - 1) : cur;
  resLearn[k] = resLearn._last = Math.min(next, resManual >= 0 ? 9 : 3); try { fs.writeFileSync(resFile(), JSON.stringify(resLearn)); } catch {}
  console.log(`  Picture size for ${app}: ${RES[next].join('x')} per eye next time (game ran ${mid} fps, slowest ${low})`);
}
let hz = (() => { try { return JSON.parse(fs.readFileSync(path.join(CFG_DIR, 'quality.json'), 'utf8')).hz === 90 ? 90 : 72; } catch { return 72; } })();   // frame rate chosen in the headset
function writeQualityFile() {
  const Q = { ...QUALITY[quality] };
  if (quality === 'auto' || resManual >= 0) { const r = RES[resLevel(resFor)]; Q.eyeW = r[0]; Q.eyeH = r[1]; }
  try { fs.mkdirSync(CFG_DIR, { recursive: true }); fs.writeFileSync(path.join(CFG_DIR, 'quality.json'), JSON.stringify({ preset: quality, hz, eyeW: Q.eyeW, eyeH: Q.eyeH, qvs: Q.qvs, lowPower: Q.lowPower, scale: Q.scale, bitrate: Math.round(vBitrate) })); } catch {}
}
function sendEncoderSettings() { const Q = QUALITY[quality]; encoderCmd(Buffer.from([0x53, Q.qvs, Q.lowPower, Q.scale])); }
function setQuality(q) {
  if (!QUALITY[q]) return; quality = q; const Q = QUALITY[q]; chokeAt = 0;
  writeQualityFile();
  vMaxNow = Q.max; setBitrate(Math.max(Q.start, Math.min(Q.max, vBitrate)));
  sendEncoderSettings();                                   // applied live: the encoder restarts with the new mode within a frame or two
  console.log(`  Quality: ${Q.name} -> ${(vBitrate / 1e6).toFixed(0)} Mbps now (up to ${Q.max / 1e6}), encoder quality ${Q.qvs}, ${Q.lowPower ? 'low-power' : 'full-power'} encoder; games render ${Q.eyeW}x${Q.eyeH} per eye (every launch)`);
  broadcastVstat();
}
writeQualityFile();
let launched = null;
function quitGame(who) {   // ask the game to close; force it if it hasn't after 4 s
  console.log(`  Quit game requested from ${who}`);
  encoderCmd('Q'); const pids = [gamePid, launched && launched.pid].filter(Boolean);
  setTimeout(() => { for (const pid of pids) exec(`taskkill /f /t /pid ${pid}`, (e) => { if (!e) console.log(`  Closed game process ${pid}`); }); setXr(false, ''); }, 4000);
}
// Games need the Steam app running AND signed in (they ask it to check you own them). Start it the normal Windows way when it isn't.
function steamReady() { return new Promise(res => exec('reg query "HKCU\\Software\\Valve\\Steam\\ActiveProcess"', (e, out) => {
  const pid = /\bpid\s+REG_DWORD\s+0x([0-9a-f]+)/i.exec(out || ''), user = /ActiveUser\s+REG_DWORD\s+0x([0-9a-f]+)/i.exec(out || '');
  res(!!pid && parseInt(pid[1], 16) > 0 && !!user && parseInt(user[1], 16) > 0); })); }
async function ensureSteam() {
  if (await steamReady()) return true;
  console.log('  Steam is not running or not signed in - starting it in the background…');
  exec(`start "" "${path.join(STEAM, 'steam.exe')}" -silent`, { cwd: STEAM }, () => {});
  for (let i = 0; i < 120; i++) { await new Promise(r => setTimeout(r, 1000)); if (await steamReady()) { await new Promise(r => setTimeout(r, 3000)); console.log('  Steam is ready'); return true; } }
  console.log('  Steam did not sign in in time'); return false;
}
function keepOpenComposite() {
  const oc = path.join(__dirname, 'runtime', 'OpenComposite'), vrp = path.join(process.env.LOCALAPPDATA || '', 'openvr', 'openvrpaths.vrpath');
  if (!fs.existsSync(path.join(__dirname, 'runtime', 'openvrpaths.backup')) || !fs.existsSync(path.join(oc, 'bin', 'win64', 'vrclient_x64.dll'))) return;   // only if you turned it on
  try {
    const j = JSON.parse(fs.readFileSync(vrp, 'utf8'));
    if (Array.isArray(j.runtime) && j.runtime.length === 1 && path.resolve(j.runtime[0]) === path.resolve(oc)) return;
    j.runtime = [oc]; fs.writeFileSync(vrp, JSON.stringify(j, null, 2)); console.log('  SteamVR had taken over SteamVR-only games again - switched them back to ArcLink');
  } catch {}
}
let loadTimer = null, lastLoad = '';
function setLoading(name, stage) {
  if (name) lastLoad = name;   // the headset shows a loading screen for the game while it starts
  clearTimeout(loadTimer); if (name) loadTimer = setTimeout(() => setLoading('', 0), 180000);
  for (const c of clients.values()) if (c.ws.isNative) send(c.ws, { type: 'loading', name, stage });
}
async function launchGame(g) {
  setLoading(g.name, 0);
  keepOpenComposite();
  await ensureSteam();
  const exe = gameExe(g);
  console.log(`  Launching ${g.name}${exe ? ' directly' : ' through Steam'}`);
  resFor = g.name; writeQualityFile(); const Q = JSON.parse(fs.readFileSync(path.join(CFG_DIR, 'quality.json'), 'utf8'));
  const env = { ...process.env, SteamAppId: g.id, SteamGameId: g.id, SteamOverlayGameId: g.id, XR_RUNTIME_JSON: path.join(__dirname, 'runtime', 'arclink_xr.json'), ARCLINK_EYE_W: String(Q.eyeW), ARCLINK_EYE_H: String(Q.eyeH) };
  if (exe) { launched = spawn(exe, [], { cwd: path.dirname(exe), detached: true, stdio: 'ignore', env }); launched.unref(); }
  else exec(`start "" "steam://rungameid/${g.id}"`);
  // SteamVR doesn't work on this PC and fights ArcLink XR for the game: close it if Steam starts it.
  let n = 0; const t = setInterval(() => { exec('taskkill /f /im vrserver.exe /im vrmonitor.exe /im vrcompositor.exe /im vrdashboard.exe', () => {}); if (++n > 20) clearInterval(t); }, 3000);
}

// ---- Game status from the ArcLink XR runtime (UDP 9945) ----
let xr = { active: false, app: '' }, xrLast = 0, gamePid = 0, hapticSeen = false;
let vst = null, vstAt = 0;
const gpu = { d3: 0, enc: 0, vp: 0, top: [] };
const pidNames = new Map();
function refreshPidNames() { exec('tasklist /fo csv /nh', { maxBuffer: 1 << 24 }, (e, out) => { if (e || !out) return; pidNames.clear(); for (const l of out.split(/\r?\n/)) { const m = /^"([^"]+)","(\d+)"/.exec(l); if (m) pidNames.set(+m[2], m[1].replace(/\.exe$/i, '')); } }); }
setInterval(() => { if (xr.active) refreshPidNames(); }, 6000);
let gpuProc = null;
function startGpuSampler() {   // Windows performance counters: how busy is the graphics chip, per engine
  if (gpuProc) { try { gpuProc.kill(); } catch {} }
  let p; try { p = spawn('typeperf', ['\\GPU Engine(*)\\Utilization Percentage', '-si', '1'], { windowsHide: true }); } catch { return; }
  gpuProc = p; let buf = '', names = null;
  p.on('error', () => {});
  p.stdout.on('data', d => {
    buf += d; let i;
    while ((i = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, i).trim(); buf = buf.slice(i + 1); if (!line) continue;
      const cols = line.match(/"([^"]*)"/g); if (!cols) continue; const vals = cols.map(c => c.slice(1, -1));
      if (!names) { if (/GPU Engine/.test(line)) names = vals; continue; }
      const sum = {}, per = new Map();
      for (let k = 1; k < vals.length; k++) { const m = /engtype_(\w+)\)/.exec(names[k] || ''); const v = parseFloat(vals[k]); if (m && !isNaN(v)) { sum[m[1]] = (sum[m[1]] || 0) + v;
        if (m[1] === '3D') { const pm = /pid_(\d+)/.exec(names[k]); if (pm) per.set(+pm[1], (per.get(+pm[1]) || 0) + v); } } }
      const byName = new Map(); for (const [pid, v] of per) { const n = pidNames.get(pid) || ('pid ' + pid); byName.set(n, (byName.get(n) || 0) + v); }
      gpu.top = [...byName].filter(x => x[1] >= 2).sort((a, b) => b[1] - a[1]).slice(0, 6).map(([name, pct]) => ({ name, pct: Math.round(pct) }));
      gpu.d3 = Math.min(100, sum['3D'] || 0); gpu.enc = Math.min(100, Math.max(sum['VideoEncode'] || 0, 0)); gpu.vp = Math.min(100, sum['VideoProcessing'] || 0);
    }
  });
  p.on('exit', () => { if (gpuProc === p) gpuProc = null; });
}
setInterval(() => { if (xr.active) startGpuSampler(); }, 20000);   // re-read the process list so the game's own GPU use is included
function verdict() {
  const Q = QUALITY[quality];
  if (!xr.active || !vst || Date.now() - vstAt > 3000) return { level: 'idle', headline: desk ? 'Streaming your desktop' : 'No game running', detail: '' };
  const f = vst.gameFps, e = vst.encFps, rw = Math.round(vst.w / 2), rh = vst.h;
  const lag = vStats.lagLast || 0;
  const others = gpu.top.filter(t => !/beat saber|arclink|test_app/i.test(t.name) && t.pct >= 5);
  if (f < 66) return { level: 'bad', headline: `GPU is the limit: game at ${f.toFixed(0)} fps (chip ${gpu.d3.toFixed(0)}% busy)`,
    detail: (others.length ? `Other programs are using it too: ${others.slice(0, 4).map(t => `${t.name} ${t.pct}%`).join(', ')}. Close them while you play. ` : '') + `Also lower the game's own graphics, or pick Smooth.` };
  if (e < f * 0.9) return { level: 'bad', headline: `Encoder is the limit: ${e.toFixed(0)} of ${f.toFixed(0)} frames/s`,
    detail: `The video engine can't keep up while the game runs. Pick Smooth or Balanced.` };
  if (lag > 100) return { level: 'warn', headline: `Wi-Fi is the limit (${lag.toFixed(0)} ms behind)`,
    detail: `Use 5 GHz or 6 GHz Wi-Fi and sit closer to the router. ArcLink is lowering the bitrate to cope.` };
  return { level: 'ok', headline: `Smooth: game ${f.toFixed(0)} fps → stream ${e.toFixed(0)} fps`,
    detail: `Sharpness is capped by render size: the game draws ${rw}×${rh} per eye, your Quest panel is about 2064×2208. More sharpness needs more GPU than this PC has free.` };
}
function broadcastVstat() {
  const m = { type: 'vstat', preset: quality, presetName: QUALITY[quality].name, bitrate: vBitrate, ceiling: vMaxNow, mbps: vst ? vst.mbps : 0, fps: relayed,
    w: vst ? vst.w : 0, h: vst ? vst.h : 0, gameFps: vst ? vst.gameFps : 0, encFps: vst ? vst.encFps : 0, skipped: vst ? vst.skipped : 0,
    gpu: { d3: Math.round(gpu.d3), enc: Math.round(gpu.enc), vp: Math.round(gpu.vp), top: gpu.top }, backlog: Math.round(vStats.lagLast || 0),
    qvs: vst ? vst.qvs : 0, lowPower: vst ? vst.lowPower : 0, verdict: verdict(),
    viewers: [...clients.values()].filter(c => c.wantVideo).length, source: xr.active ? xr.app : (desk ? 'Desktop' : '') };
  send(host, m); for (const c of clients.values()) if (c.wantVideo) send(c.ws, m);
}
const status = dgram.createSocket('udp4');
status.on('message', b => {
  const t = b.toString();
  if (t.startsWith('STAT ')) { const a = t.split(' ').slice(1).map(Number); vst = { w: a[0], h: a[1], mbps: a[2], encFps: a[3], gameFps: a[4], skipped: a[5], grabbed: a[6], target: a[7], qvs: a[8], lowPower: a[9] }; vstAt = Date.now(); if (xr.active && vst.gameFps > 0) fpsSamples.push(vst.gameFps); return; }
  if (t.startsWith('HAP ') && !hapticSeen) { hapticSeen = true; console.log('  Game sent vibration: ' + t); }
  if (t.startsWith('HAP ')) { const [, hand, amp, ms] = t.split(' '); const c = clients.get(poseDriver); if (c) send(c.ws, { type: 'haptic', hand: hand === '1' ? 'right' : 'left', amp: +amp, ms: +ms }); return; }
  const on = t.startsWith('XR 1'); let app = on ? t.slice(5) : '';
  if (on && /^\d+\|/.test(app)) { gamePid = +app.split('|')[0]; app = app.slice(app.indexOf('|') + 1); }
  xrLast = Date.now();
  if (on !== xr.active || app !== xr.app) setXr(on, app);
});
status.on('error', e => console.log('  status port busy:', e.code));
status.bind(9945 + PSHIFT, '127.0.0.1');
setInterval(() => { if (xr.active && Date.now() - xrLast > 4000) setXr(false, ''); }, 1000); // game crashed or closed
// The laptop speakers would play the game a moment before the headset does, which sounds like an echo: mute them meanwhile.
const MIC_EXE = path.join(__dirname, 'runtime', 'arclink_mic.exe');
let muted = null;
function syncMute() {
  if (PSHIFT) return;   // test copy
  // Any time the headset app is playing the PC's sound (desktop too), or you hear everything twice.
  const want = [...clients.values()].some(c => c.ws && c.ws.isNative && c.wantVideo);
  if (want === muted) return; muted = want;
  require("child_process").execFile(MIC_EXE, [want ? '--mute' : '--unmute'], { windowsHide: true }, () => {});
  if (want) console.log('  Laptop speakers muted while the headset has the sound');
}
setInterval(syncMute, 1000);   // the first run also un-mutes after a crash
function setXr(active, app) {
  if (!active && xr.active) learnRes(xr.app);
  if (active && !xr.active) { resFor = app; setTimeout(startGpuSampler, 4000); vBitrate = QUALITY[quality].start; chokeAt = 0; writeQualityFile(); }
  if (!active) { vBitrate = QUALITY[quality].start; writeQualityFile(); }   // the next game starts at the preset's rate, not at whatever this one ended on
  if (!active) setTimeout(keepOpenComposite, 3000);
  xr = { active, app };
  try { os.setPriority(active ? os.constants.priority.PRIORITY_HIGH : os.constants.priority.PRIORITY_NORMAL); } catch {}   // relay keeps up while a game is running
  console.log(active ? `  Game started: ${app}` : '  Game stopped');
  if (!active) setLoading('', 0);
  const m = { type: 'xr', ...xr };
  send(host, m); for (const c of clients.values()) send(c.ws, m);
  ensureDesktop();   // games stream themselves; the desktop streamer steps aside
}

// ---- Direct game video from the ArcLink XR runtime (TCP 9948) -> headsets over the existing WebSocket ----
// Frame from runtime: [u32 len][u8 flags][3 pad][u16 w][u16 h][u32 frameNo] + Annex-B H.264.
// To headset (binary WS): [u8 'V'][u8 flags][u16 w][u16 h][u32 frameNo] + payload.
// If a headset's Wi-Fi can't keep up (send buffer grows), we drop frames until the next keyframe, ask for one,
// and lower the encoder bitrate; when everyone is keeping up we slowly raise it again.
const net = require('net');
const KEYS = { esc: [0x1B], enter: [0x0D], back: [0x08], tab: [0x09], alttab: [0x09, 1], win: [0x5B], voldown: [0xAE], volup: [0xAF] };   // [virtual key, 1 = Alt held]
// ---- setup checklist for the dashboard: everything ArcLink needs, checked live, fixable with one click
const RUN_KEY = 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run';
function setupStatus(cb) {
  exec('reg query HKLM\\SOFTWARE\\Khronos\\OpenXR\\1 /v ActiveRuntime', (e1, o1) => {
    exec(`reg query ${RUN_KEY} /v ArcLink`, (e2) => {
      const quest = [...clients.values()].some(c => c.ws && c.ws.isNative);
      const done = usb => fs.access('C:\\Windows\\System32\\drivers\\vbaudio_cable64_win10.sys', eC => exec('reg query HKLM\\SYSTEM\\CurrentControlSet\\Services\\VBAudioVACMME', eR => cb({ runtime: !e1 && (o1 || '').toLowerCase().includes(path.join(__dirname, 'runtime', 'arclink_xr.json').toLowerCase()), autostart: !e2, quest, viewers: clients.size, usb, installing: installing || gettingAdb,
           cable: !eR || !eC, portable: PORTABLE, apk: fs.existsSync(path.join(__dirname, 'public', 'ArcLink.apk')) })));
      if (!fs.existsSync(ADB)) return done('noadb');
      // usb: 'none' (nothing plugged in), 'locked' (plugged in, "Allow USB debugging" not accepted in the headset), 'ready'
      exec(`"${ADB}" devices`, { timeout: 4000 }, (e3, o3) => { const l = (o3 || '').split(/\r?\n/).slice(1).filter(x => x.trim()); done(l.some(x => /\tdevice/.test(x)) ? 'ready' : l.length ? 'locked' : 'none'); });
    });
  });
}
const PORTABLE = fs.existsSync(path.join(__dirname, 'portable.txt'));
const PACKAGED = fs.existsSync(path.join(__dirname, 'bin', 'node.exe'));
// adb is Google's tool that installs apps on a headset over USB: ArcLink's own downloaded copy, or an Android SDK one
function pickAdb() { const a = path.join(CFG_DIR, 'platform-tools', 'adb.exe'); return fs.existsSync(a) ? a : path.join(process.env.LOCALAPPDATA || '', 'Android', 'Sdk', 'platform-tools', 'adb.exe'); }
let ADB = pickAdb();
let installing = false, gettingAdb = false;
function getAdb(cb) {   // downloads it from Google (about 7 MB) and only keeps it if it is exactly Google's file
  if (gettingAdb) return; gettingAdb = true;
  const zip = path.join(CFG_DIR, 'platform-tools.zip');
  const fin = (ok, msg) => { gettingAdb = false; try { fs.unlinkSync(zip); } catch {} ADB = pickAdb(); cb({ ok, msg }); };
  try { fs.mkdirSync(CFG_DIR, { recursive: true }); } catch {}
  const go = retry => require('https').get('https://dl.google.com/android/repository/platform-tools_r37.0.3-win.zip', retry ? { family: 4 } : {}, res => {
    if (res.statusCode !== 200) { res.resume(); return fin(false, 'Download failed (' + res.statusCode + ').'); }
    const h = require('crypto').createHash('sha1'), f = fs.createWriteStream(zip);
    res.on('data', d => h.update(d)); res.pipe(f);
    f.on('finish', () => f.close(() => {
      if (h.digest('hex') !== 'b3fde5239ad89229d5a9178375b81c9887a24172') return fin(false, 'The download did not match Google\'s file, so it was not used.');
      exec(`tar -xf "${zip}" -C "${CFG_DIR}"`, e => fin(!e, e ? 'Could not unpack the tool.' : 'Ready. Plug your headset into this PC with USB.'));
    }));
  }).on('error', e => retry ? fin(false, 'Download failed (' + (e.message || e.code || 'no internet?') + '). Check the internet connection and try again.') : go(true));
  go(false);
}
function admin(flags, cb) {   // the steps that need a Windows permission prompt live in install\admin.ps1
  const q = s => s.replace(/'/g, "''");
  const a = `-NoProfile -ExecutionPolicy Bypass -File \\"${q(path.join(__dirname, 'install', 'admin.ps1'))}\\" -Dir \\"${q(__dirname)}\\" ${flags}`;
  exec(`powershell -NoProfile -Command "Start-Process powershell -Verb RunAs -Wait -WindowStyle Hidden -ArgumentList '${a}'"`, { timeout: 600000 }, () => cb && cb());
}
function installQuest(cb) {   // puts the Quest app on a headset plugged in by USB, replacing any older copy
  if (installing) return; installing = true;
  exec(`"${ADB}" install -r "${path.join(__dirname, 'public', 'ArcLink.apk')}"`, { timeout: 120000 }, (e, o, er) => {
    installing = false; const ok = !e && /Success/.test(o || '');
    cb({ ok, msg: ok ? 'Installed. Find ArcLink in the headset under Library, then Unknown sources.' : ((er || o || String(e)).trim().split(/\r?\n/).pop() || 'Install failed').slice(0, 200) });
  });
}
function setAutostart(on, cb) {
  const vbs = path.join(__dirname, 'ArcLink.vbs');
  const cmd = on ? `reg add ${RUN_KEY} /v ArcLink /t REG_SZ /d "wscript.exe \\"${vbs}\\"" /f` : `reg delete ${RUN_KEY} /v ArcLink /f`;
  exec(cmd, () => cb());
}
let encoder = null, lastBitrateChange = 0, slowSince = 0, relayed = 0, lastKeyReq = 0, chokeAt = 0, chokeTime = 0;
const VMIN = 6e6; let vMaxNow = 60e6, manualMbps = 0;   // manualMbps: bitrate locked from the dashboard
const vStats = { sent: 0, skipped: 0, lag: 0, lagLast: 0, lagMax: 0 };
setInterval(() => { if (vStats.sent || vStats.skipped) console.log(`  Stream: ${vStats.sent} frames sent, ${vStats.skipped} skipped, worst Wi-Fi backlog ${vStats.lag.toFixed(0)} ms, ${(vBitrate/1e6).toFixed(0)} Mbps`); vStats.sent = vStats.skipped = vStats.lag = 0; }, 5000);
// Desktop streamer (runtime/arclink_desktop.exe): runs while someone is watching and no game is streaming.
let desk = null;
let peek = false, gameSock = null;   // peek: the headset is looking at the PC desktop while a game keeps running
function setPeek(on) {
  on = !!on && !!encoder && (xr.active || encoder.kind === 'G');
  if (on === peek) return; peek = on; stopDesktop();
  if (!on && gameSock) { if (encoder && encoder !== gameSock) { const d = encoder; encoder = gameSock; d.destroy(); } else encoder = gameSock; gameSock = null; for (const c of clients.values()) c.waitKey = true; setBitrate(vBitrate); sendEncoderSettings(); encoderCmd('K'); }
  ensureDesktop(); console.log(on ? '  Headset is viewing the desktop during the game' : '  Headset is back in the game');
}
function ensureDesktop() {
  const want = (!xr.active || peek) && [...clients.values()].some(c => c.wantVideo);
  if (want && !desk) {
    const exe = path.join(__dirname, 'runtime', 'arclink_desktop.exe');
    if (!fs.existsSync(exe)) return;
    try { desk = spawn(exe, peek ? [String(process.pid), 'noaudio'] : [String(process.pid)], {   // during a game the game already sends sound
       cwd: path.dirname(exe), stdio: 'ignore', windowsHide: true }); }
    catch (e) { console.log('  Could not start desktop streaming:', e.code); desk = null; setTimeout(ensureDesktop, 2000); return; }
    desk.on('error', e => { console.log('  Desktop streamer error:', e.code); desk = null; });
    desk.on('exit', () => { desk = null; });
    console.log('  Desktop streaming started');
  } else if (!want && desk) { stopDesktop(); console.log('  Desktop streaming stopped'); }
}
function stopDesktop() {
  if (!desk) return; exec(`taskkill /f /pid ${desk.pid}`, () => {}); desk = null;
}
setInterval(() => { broadcastVstat(); relayed = 0; vStats.lagLast = vStats.lagMax; vStats.lagMax = 0; }, 1000);
// Video to the Quest app over UDP: a lost Wi-Fi packet costs one frame instead of freezing the stream while TCP resends it.
// Packet: [u32 frame][u16 piece][u16 pieces][up to 1400 bytes of the frame]. The headset asks for a keyframe when a frame is incomplete.
const vudp = dgram.createSocket('udp4'); vudp.on('error', () => {});
vudp.bind(0, () => { try { vudp.setSendBufferSize(4 << 20); } catch {} });
// Tracking from the Quest app comes back on the same link. A lost packet costs one pose instead of freezing your hands.
vudp.on('message', (b, r) => {
  for (const [id, c] of clients) if (c.udpPort === r.port && c.ip === r.address) {
    let m; try { m = JSON.parse(b.toString()); } catch { return; }
    if (m.type !== 'pose') return;
    if (!c.poseUdp) { c.poseUdp = true; send(c.ws, { type: 'poseok' }); console.log('  Tracking from ' + c.name + ' now over UDP'); }
    onPose(id, c, m); return;
  }
});
function onPose(id, c, m) {   // the first headset that's sending tracking drives the game; late packets are dropped
  if (m.n) { if (c.poseN && m.n <= c.poseN && c.poseN - m.n < 1000) return; c.poseN = m.n; }
  if (!poseDriver || !clients.has(poseDriver) || Date.now() - poseDriverAt > 1000) poseDriver = id;
  if (poseDriver === id) { poseDriverAt = Date.now(); if (m.h) forwardPose(m); }
}
let vSeq = 0;
const FEC_G = 6;   // one repair packet per 6 data packets: any single lost packet in a group is rebuilt on the headset, no keyframe needed
// Windows timers tick only ~66 times a second, so pacing uses setImmediate: it spins for the few ms a frame takes to leave.
let pacing = false, paceT = 0n, paceCredit = 0;
function paceDrain() {
  const now = process.hrtime.bigint(), dt = Number(now - paceT) / 1e6; paceT = now;
  paceCredit = Math.min(paceCredit + dt * Math.max(vBitrate * 4, 300e6) / 8000, 48000);   // bytes allowed to leave (bursts of at most 48 KB)
  let left = 0;
  for (const c of clients.values()) {
    const q = c.paceQ; if (!q || !q.length) continue;
    if (!c.udp) { q.length = 0; continue; }
    let k = 0; while (k < q.length && paceCredit > 0) { paceCredit -= q[k].length; vudp.send(q[k], c.udpPort, c.ip); k++; }
    if (k) q.splice(0, k);
    left += q.length;
  }
  pacing = left > 0; if (pacing) setImmediate(paceDrain);
}
function sendUdpFrame(c, out) {
  const seq = ++vSeq >>> 0, n = Math.ceil(out.length / 1400), q = c.paceQ || (c.paceQ = []);
  if (q.length > 1500) { q.length = 0; c.waitKey = true; vStats.skipped++; encoderCmd('K'); return; }   // the Wi-Fi cannot keep up: start clean from the next keyframe
  for (let g = 0; g * FEC_G < n; g++) {
    const lo = g * FEC_G, hi = Math.min(n, lo + FEC_G), par = Buffer.alloc(12 + 1400);
    par.writeUInt32LE(seq, 0); par.writeUInt16LE(0x8000 | g, 4); par.writeUInt16LE(n, 6); par.writeUInt32LE(out.length, 8);
    for (let i = lo; i < hi; i++) {
      const d = out.subarray(i * 1400, (i + 1) * 1400), h = Buffer.alloc(8); h.writeUInt32LE(seq, 0); h.writeUInt16LE(i, 4); h.writeUInt16LE(n, 6);
      q.push(Buffer.concat([h, d]));
      for (let k = 0; k < d.length; k++) par[12 + k] ^= d[k];
    }
    q.push(par);
  }
  if (!pacing) { pacing = true; paceT = process.hrtime.bigint(); paceCredit = 24000; paceDrain(); }
}
let lossAt = 0, lastKeyAsk = 0;
// First time the Quest app connects: do the PC-side setup by itself (one Windows prompt) instead of asking for button presses.
let autoSetupDone = false;
function autoSetup() {
  if (autoSetupDone) return; autoSetupDone = true;
  setupStatus(s => { const f = (s.runtime ? '' : ' -Runtime' + (PACKAGED ? ' -Firewall' : '')) + (s.cable ? '' : ' -Cable');
    if (f) { console.log('  Setting up this PC for VR games and the headset microphone (Windows will ask once)'); admin(f.trim(), () => setupStatus(t => send(host, { type: 'setup', ...t }))); } });
}
// Probe (frame 0) until the headset says UDP gets through; until then video stays on the TCP link.
setInterval(() => { for (const c of clients.values()) if (c.udpPort && !c.udp) { const h = Buffer.alloc(8); h.writeUInt16LE(1, 6); vudp.send(h, c.udpPort, c.ip); } }, 500);
function encoderCmd(b) { if (encoder && !encoder.destroyed) encoder.write(b); }
// The Intel encoder restarts (a ~0.2 s hitch and dropped frames) for every real bitrate change, so automatic changes are rare:
// never below 75% of the preset's start, and at most one every 30 s. Dashboard and preset changes apply at once.
function setBitrate(br, auto) {
  if (auto) { const floor = QUALITY[quality].start * 0.75; br = Math.max(br, floor); if (Date.now() - lastBitrateChange < 30000 || Math.abs(br - vBitrate) / vBitrate < 0.15) return; }
  vBitrate = Math.max(VMIN, Math.min(vMaxNow, Math.round(br))); lastBitrateChange = Date.now(); writeQualityFile();
  const b = Buffer.alloc(5); b.write('B'); b.writeUInt32LE(vBitrate, 1); encoderCmd(b);
}
net.createServer(sock => {
  sock.setNoDelay(true);
  let buf = Buffer.alloc(0), kind = null;
  sock.on('data', d => {
    if (!kind) {   // first byte: 'G' = game (ArcLink XR), 'D' = desktop streamer. A game always wins.
      kind = String.fromCharCode(d[0]); d = d.subarray(1);
      if (kind === 'D' && !peek && (xr.active || (encoder && encoder.kind === 'G'))) {   // a desktop streamer still alive during a game: it competes for the GPU encoder, so end it
        sock.rejected = true; sock.destroy(); stopDesktop(); exec('taskkill /f /im arclink_desktop.exe', () => {}); return; }
      if (kind === 'D' && peek && encoder && encoder.kind === 'G') gameSock = encoder;   // keep the game connected
      else if (encoder && encoder !== sock) encoder.destroy();
      if (kind === 'G') { peek = false; gameSock = null; }
      sock.kind = kind; encoder = sock; console.log(`  Direct video: ${kind === 'G' ? 'game' : 'desktop'} encoder connected`);
      for (const c of clients.values()) c.waitKey = true; setTimeout(() => encoderCmd('K'), 50);
      if (kind === 'G') { setLoading(lastLoad || 'Game', 1); setTimeout(() => setLoading('', 0), 2500); }
      setBitrate(vBitrate); sendEncoderSettings();
      if (!d.length) return;
    }
    if (encoder !== sock && gameSock !== sock) return;
    buf = buf.length ? Buffer.concat([buf, d]) : d;
    while (buf.length >= 16) {
      const len = buf.readUInt32LE(0); if (buf.length < 16 + len) break;
      const key = buf[4] & 1, out = Buffer.allocUnsafe(10 + len);
      out[0] = 0x56; out[1] = buf[4]; relayed++; buf.copy(out, 2, 8, 12); buf.copy(out, 6, 12, 16); buf.copy(out, 10, 16, 16 + len);
      buf = buf.subarray(16 + len);
      if (encoder !== sock) continue;   // desktop is being shown: read the game's frames and drop them
      // How far behind is each headset, in milliseconds of video still waiting to go over Wi-Fi?
      const now = Date.now(); let worst = 0;
      for (const c of clients.values()) {
        if (!c.wantVideo || c.ws.readyState !== 1) continue;
        const lagMs = c.udp ? 0 : c.ws.bufferedAmount * 8 / vBitrate * 1000; worst = Math.max(worst, lagMs);
        // Behind by more than ~150 ms: skip ordinary frames, but never a keyframe (that would loop forever).
        // (skipping forces a keyframe, which is big and can cause the next stall, so only skip when really behind)
        if (!key && lagMs > 110) { c.waitKey = true; vStats.skipped++; continue; }
        if (key && lagMs > 400) { c.waitKey = true; vStats.skipped++; continue; }   // hopelessly behind
        if (c.waitKey && !key) { vStats.skipped++; continue; }
        c.waitKey = false; if (c.udp) sendUdpFrame(c, out); else c.ws.send(out); vStats.sent++;
      }
      vStats.lag = Math.max(vStats.lag, worst); vStats.lagMax = Math.max(vStats.lagMax, worst);
      if ([...clients.values()].some(c => c.wantVideo && c.waitKey) && now - lastKeyReq > 1000) { encoderCmd('K'); lastKeyReq = now; }
      if (manualMbps) {} else if (worst > 70) { slowSince = now; if (now - lastBitrateChange > 1200) { chokeAt = vBitrate; chokeTime = now; setBitrate(vBitrate * 0.7, true); } }
      else if (now - slowSince > 4000 && now - lastBitrateChange > 3000 && vBitrate < vMaxNow) {
        const cap = chokeAt && now - chokeTime < 90000 ? chokeAt * 0.8 : vMaxNow;   // after 90 s calm, try higher again
        if (vBitrate * 1.25 <= cap) setBitrate(vBitrate * 1.25, true);
      }
    }
  });
  sock.on('close', () => { if (gameSock === sock) { gameSock = null; setPeek(false); return; } if (encoder !== sock) return; encoder = null; if (kind === 'G') peek = false; console.log('  Direct video: encoder gone'); });
  sock.on('error', () => {});
}).on('error', e => console.log('  direct video port busy:', e.code)).listen(9948 + PSHIFT, '127.0.0.1');

// ---- Game audio from the runtime (UDP 9947) -> PC dashboard ----
const audio = dgram.createSocket('udp4');
audio.on('message', b => {
  if (host && host.readyState === 1 && host.bufferedAmount < 1 << 20) host.send(b);
  const out = Buffer.concat([Buffer.from([0x41]), b]);
  for (const c of clients.values()) if (c.wantVideo && !c.local && c.ws.readyState === 1 && c.ws.bufferedAmount < 400e3) c.ws.send(out);
});
audio.on('error', e => console.log('  audio port busy:', e.code));
audio.bind(9947 + PSHIFT, '127.0.0.1');

// ---- Discovery: the ArcLink app on a headset/phone broadcasts "ARCLINK?" and we answer with our URL ----
const disco = dgram.createSocket({ type: 'udp4', reuseAddr: true });
disco.on('message', (b, r) => {
  if (b.toString() !== 'ARCLINK?') return;
  const pre = r.address.split('.').slice(0, 3).join('.');
  const ip = lanIPs().find(i => i.startsWith(pre + '.')) || lanIPs()[0];
  disco.send(`ARCLINK https://${ip}:${PORT} ${os.hostname()}`, r.port, r.address);
});
disco.on('error', () => {});
disco.bind(9946);

// ---- PC dashboard in its own browser window, so capture can start automatically when a game starts ----
const CDP_PORT = 9223;
function findBrowser() {
  const pf = process.env['ProgramFiles'], pf86 = process.env['ProgramFiles(x86)'], la = process.env.LOCALAPPDATA;
  const c = [`${pf}\\Google\\Chrome\\Application\\chrome.exe`, `${pf86}\\Google\\Chrome\\Application\\chrome.exe`, `${la}\\Google\\Chrome\\Application\\chrome.exe`,
             `${pf86}\\Microsoft\\Edge\\Application\\msedge.exe`, `${pf}\\Microsoft\\Edge\\Application\\msedge.exe`];
  return c.find(p => fs.existsSync(p));
}
function openDashboard() {
  const b = findBrowser(), url = `http://localhost:${PORT + 1}/host`;
  if (!b) return exec(`start "" "${url}"`);
  dashOpened = true;
  spawn(b, [`--app=${url}`, '--use-fake-ui-for-media-stream', '--autoplay-policy=no-user-gesture-required', `--user-data-dir=${path.join(os.homedir(), 'AppData', 'Local', 'ArcLink', 'browser')}`,
    `--remote-debugging-port=${CDP_PORT}`, '--remote-allow-origins=*',
    '--auto-select-desktop-capture-source=Entire screen', '--autoplay-policy=no-user-gesture-required',
    // never slow the dashboard down while a game has focus
    '--disable-background-timer-throttling', '--disable-renderer-backgrounding', '--disable-backgrounding-occluded-windows',
    '--window-size=1200,860', '--no-first-run', '--no-default-browser-check'], { detached: true, stdio: 'ignore' }).unref();
}
// Quit when the dashboard window is closed (only if we opened it).
let dashOpened = false, dashSeen = false, dashMiss = 0;
setInterval(async () => {
  if (!dashOpened) return;
  try {
    const t = await (await fetch(`http://127.0.0.1:${CDP_PORT}/json`)).json();
    const open = t.some(x => x.type === 'page' && x.url.includes('/host'));
    if (open) { dashSeen = true; dashMiss = 0; } else if (dashSeen && ++dashMiss >= 3) quit();   // ~6 s gone, not just a reload
  } catch { if (dashSeen && ++dashMiss >= 3) quit(); }
}, 2000);
function quit() { try { require('child_process').execFileSync(path.join(__dirname, 'runtime', 'arclink_mic.exe'), ['--restore']); } catch {} try { require('child_process').execFileSync(MIC_EXE, ['--unmute']); } catch {}   // give Windows its normal microphone back
  stopDesktop(); exec('taskkill /f /im arclink_desktop.exe', () => {}); console.log('  Dashboard closed - ArcLink stopped.'); process.exit(0); }
async function autoCapture() {
  try {
    const targets = await (await fetch(`http://127.0.0.1:${CDP_PORT}/json`)).json();
    const t = targets.find(x => x.type === 'page' && x.url.includes('/host'));
    if (!t) return console.log('  (open the dashboard with Start ArcLink.bat for automatic game capture)');
    const ws = new WebSocket(t.webSocketDebuggerUrl);
    ws.onopen = () => ws.send(JSON.stringify({ id: 1, method: 'Runtime.evaluate', params: { expression: 'arcAutoCapture()', userGesture: true, awaitPromise: true, returnByValue: true } }));
    ws.onmessage = e => { const r = JSON.parse(e.data); if (r.id === 1) { console.log('  Auto-capture:', JSON.stringify(r.result && r.result.result && r.result.result.value)); ws.close(); } };
  } catch { console.log('  (automatic capture needs the dashboard window opened by Start ArcLink.bat)'); }
}

// ---- Mod store (mods.js) ----
const mods = require('./mods').createStore({ cfgDir: CFG_DIR, games: steamGames });
async function sendMods(ws, force, msg) { send(ws, { type: 'mods', msg: msg || '', ...await mods.list(force) }); }
async function modAction(ws, m) {
  let msg; try { send(ws, { type: 'modmsg', msg: 'Working…' }); msg = await mods.act(m); } catch (e) { msg = 'Problem: ' + e.message.replace(/[{}\[\]"\\]/g, ' '); }
  console.log(`  Mods: ${msg}`); await sendMods(ws, false, msg);
}
// Installing mods runs new code on this PC, so only the dashboard on this PC (not another website) or the Quest app may ask.
function fromDashboard(ws, ip) {
  return (ip === '127.0.0.1' || ip === '::1' || lanIPs().includes(ip)) && new RegExp(`^https?://(localhost|127\\.0\\.0\\.1|${lanIPs().join('|').replace(/\./g, '\\.') || 'localhost'}):(${PORT}|${PORT + 1})$`).test(ws.origin || '');
}

// ---- Signaling ----
// host: the PC dashboard (one). clients: headsets (many). pose: optional listeners for tracking data.
const wss = new WebSocketServer({ noServer: true, perMessageDeflate: false });
for (const srv of [server, local]) srv.on('upgrade', (req, sock, head) => wss.handleUpgrade(req, sock, head, ws => { ws.origin = req.headers.origin; wss.emit('connection', ws, req); }));
let host = null, poseDriver = null, poseDriverAt = 0;
const clients = new Map(); // id -> { ws, name, ua, ip }
const poseListeners = new Set();
let nextId = 1;
const send = (ws, m) => ws && ws.readyState === 1 && ws.send(JSON.stringify(m));
// The PC dashboard relays the active device's pose here; we hand it to the XR runtime as one UDP packet of floats.
// Layout (44 x float32): head p3 q4 | fov tanL,R,U,D | ipd | left p3 q4 trig grip sx sy btnA btnB stickClick menu valid | right (same)
const Character = require('./character');
const characterFile = () => path.join(CFG_DIR, 'character.json');
let character = Character.clean({});
try { character = Character.clean(JSON.parse(fs.readFileSync(characterFile(), 'utf8'))); } catch {}
function setCharacter(v) {
  character = Character.clean(v);
  try { fs.writeFileSync(characterFile(), JSON.stringify(character)); } catch {}
  send(host, { type: 'character', value: character });
  for (const c of clients.values()) if (c.ws.isNative) send(c.ws, { type: 'character', value: character });
}
const CHAR_STEP = { height: 5, arm: 5, spread: 2, handUp: 2, handFwd: 2, tilt: 5, smooth: 10 };   // one press in the headset menu
// ---- headset microphone: played into VB-CABLE by a small native program, so no browser is in the way ----
let mic = null, micRetry = 0, micChunks = 0, micPeak = 0;
function playMic(raw) {
  micChunks++; for (let i = 4; i + 1 < raw.length; i += 16) micPeak = Math.max(micPeak, Math.abs(raw.readInt16LE(i)));
  if (!mic && Date.now() > micRetry) {
    const exe = path.join(__dirname, 'runtime', 'arclink_mic.exe'); micRetry = Date.now() + 5000;
    if (!fs.existsSync(exe)) return false;
    const p = mic = spawn(exe, [], { stdio: ['pipe', 'ignore', 'pipe'], windowsHide: true });
    p.stderr.on('data', d => console.log('  Mic: ' + String(d).trim()));
    p.stdin.on('error', () => {}); p.on('error', () => {}); p.on('close', () => { if (mic === p) mic = null; });
  }
  if (!mic) return false;
  if (mic.stdin.writableLength < 20000) mic.stdin.write(raw.subarray(4));
  return true;
}
setInterval(() => { if (micChunks) console.log(`  Mic: ${micChunks} pieces from the headset in 10 s, loudest ${Math.round(micPeak / 327.68)}%`); micChunks = micPeak = 0; }, 10000);
// Games started from Steam's own Play button: Steam brings up SteamVR, which grabs them. While the Quest app is
// connected, keep SteamVR closed and SteamVR-only games pointed at ArcLink.
setInterval(() => {
  if (![...clients.values()].some(c => c.ws.isNative)) return;
  exec('tasklist /nh /fi "imagename eq vrserver.exe"', (e, out) => {
    if (!/vrserver\.exe/i.test(out || '')) return keepOpenComposite();
    console.log('  Closing SteamVR so the game uses ArcLink');
    exec('taskkill /f /im vrserver.exe /im vrmonitor.exe /im vrcompositor.exe /im vrdashboard.exe /im vrstartup.exe', () => keepOpenComposite());
  });
}, 3000);
const lastHand = {};   // previous filtered pose per hand, for the jitter filter
function forwardPose(m) {
  const f = new Float32Array(44); let i = 0;
  const put = a => { for (const v of a) f[i++] = v; };
  const head = Character.adjustHead(m.h, character);
  put(head.p); put(head.q); put(m.fov || [-1, 1, 1, -1]); f[i++] = m.ipd || 0.063;
  for (const hand of ['left', 'right']) {
    const c = m.c && m.c[hand];
    if (!c) { i += 16; delete lastHand[hand]; continue; }
    const b = c.b || [], ax = c.ax || [];
    const pose = m.raw ? { p: [c.p[0], c.p[1] + character.height / 100, c.p[2]], q: c.q }   // Raw: the hand exactly where the headset saw it
      : lastHand[hand] = Character.steady(lastHand[hand], Character.adjustHand(m.h, c, hand === 'left' ? -1 : 1, character), character.smooth);
    put(pose.p); put(pose.q);
    // WebXR xr-standard gamepad: 0 trigger, 1 squeeze, 3 stick click, 4 A/X, 5 B/Y; axes 2,3 = stick
    if (m.ui) put([0, 0, 0, 0, 0, 0, 0, 0, 1]);   // ArcLink menu is open: controllers belong to the menu, not the game
    else put([b[0] || 0, b[1] || 0, ax[2] || 0, -(ax[3] || 0), b[4] || 0, b[5] || 0, b[3] || 0, b[6] || 0, 1]);
  }
  udp.send(Buffer.from(f.buffer), XR_PORT, '127.0.0.1', () => {});
}
const roster = () => [...clients].map(([id, c]) => ({ id, name: c.name, ua: c.ua, ip: c.ip, device: c.device, caps: c.caps, native: !!(c.ws && c.ws.isNative) }));
const pushRoster = () => send(host, { type: 'roster', clients: roster() });

wss.on('connection', (ws, req) => handleConn(ws, (req.socket.remoteAddress || '').replace('::ffff:', '')));
function handleConn(ws, ip) {
  let role = null, id = null;
  ws.on('message', (raw, isBin) => {
    if (isBin) {   // headset microphone: "MIC1" + 48 kHz mono sound, passed straight to the dashboard, which plays it
      if (role !== 'client' || raw.length <= 4 || raw.length >= 20000 || raw[0] !== 0x4D || raw[1] !== 0x49) return;
      const played = playMic(raw);
      if (host && host.readyState === 1 && host.bufferedAmount < 200000) { if (played !== host.micNative) send(host, { type: 'mic', native: host.micNative = played });
        if (!played) host.send(raw, { binary: true }); else if (Date.now() - (host.micAt || 0) > 150) { host.micAt = Date.now(); send(host, { type: 'micpeak', p: micPeak / 32768 }); } }   // one player only: two of them sound like an echo;
      return;
    }
    let m; try { m = JSON.parse(raw); } catch { return; }
    if (m.type === 'hello') {
      role = m.role;
      if (role === 'host') {
        if (host) send(host, { type: 'replaced' }), host.close();
        host = ws; pushRoster(); send(host, { type: 'xr', ...xr });
        for (const [cid, c] of clients) if (!c.ws.isNative) send(host, { type: 'join', id: cid });
      } else if (role === 'client') {
        id = String(nextId++);
        if (ws.isNative) { send(ws, { type: 'character', value: character }); autoSetup(); }
        clients.set(id, { ws, udpPort: Number(m.udp) || 0, name: m.name || `Device ${id}`, ua: m.ua || '', ip, device: m.device || 'vr', caps: m.caps || {}, local: ip === '127.0.0.1' || ip === '::1' || lanIPs().includes(ip) });
        // A viewer running on this PC must stay silent, or its sound gets recorded and sent again (echo loop).
        send(ws, { type: 'welcome', appv: (() => { try { return parseInt(JSON.parse(fs.readFileSync(path.join(__dirname, 'public', 'downloads', 'info.json'), 'utf8')).apk) || 0; } catch { return 0; } })(), appurl: `http://${lanIPs()[0] || ''}${installPort === 80 ? '' : ':' + installPort}/ArcLink.apk`, id, pc: os.hostname(), hostOnline: !!host, xr, local: ip === '127.0.0.1' || ip === '::1' || lanIPs().includes(ip) });
        pushRoster(); if (!ws.isNative) send(host, { type: 'join', id });   // the Quest app gets its video directly, so the dashboard needn't open a browser video link to it
      } else if (role === 'pose') poseListeners.add(ws);
      return;
    }
    if (role === 'host' && m.type === 'pose') { if (m.pose && m.pose.h && (!poseDriver || Date.now() - poseDriverAt > 1000)) forwardPose(m.pose); return; }
    if (role === 'host' && m.type === 'quality') { setQuality(m.preset); return; }
    if (role === 'host' && m.type === 'override') {   // manual settings from the dashboard
      if (m.res !== undefined) { resManual = Math.max(-1, Math.min(RES.length - 1, Number(m.res))); writeQualityFile(); }
      manualMbps = Math.max(0, Math.min(150, Number(m.mbps) || 0)); if (manualMbps) { vMaxNow = manualMbps * 1e6; setBitrate(vMaxNow); } else setQuality(quality);
      for (const c of clients.values()) if (c.ws.isNative) { if (m.upscale >= 0) send(c.ws, { type: 'set', key: 'up', v: m.upscale }); if (m.hud >= 0) send(c.ws, { type: 'set', key: 'hud', v: m.hud }); }
      send(ws, { type: 'override', value: { mbps: manualMbps, res: resManual } }); return; }
    if (role === 'host' && m.type === 'installurl') { send(ws, { type: 'installurl', url: `http://${lanIPs()[0] || 'this-pc'}${installPort === 80 ? '' : ':' + installPort}` }); return; }
    if (role === 'host' && m.type === 'character') { if (m.value) setCharacter(m.value); else send(ws, { type: 'character', value: character }); return; }
    if (role === 'host' && /^mod(s|action|source)$/.test(m.type)) {
      if (!fromDashboard(ws, ip)) return;
      if (m.type === 'mods') sendMods(ws, !!m.refresh);
      else if (m.type === 'modaction') modAction(ws, m);
      else { try { mods.setSource(m.url); sendMods(ws, true, 'Catalog saved.'); } catch (e) { sendMods(ws, false, 'Problem: ' + e.message); } }
      return; }
    if (role === 'host' && m.type === 'quitgame') { quitGame('the PC dashboard'); return; }
    if (role === 'host' && m.type === 'setup') { setupStatus(s => send(ws, { type: 'setup', ...s })); return; }
    if (role === 'host' && m.type === 'autostart') { setAutostart(!!m.on, () => setupStatus(s => send(ws, { type: 'setup', ...s }))); return; }
    if (role === 'host' && m.type === 'installquest') { installQuest(r => send(ws, { type: 'install', ...r })); return; }
    if (role === 'host' && m.type === 'fixruntime') { admin('-Runtime' + (PACKAGED ? ' -Firewall' : ''), () => setupStatus(s => send(ws, { type: 'setup', ...s }))); return; }
    if (role === 'host' && m.type === 'log') { console.log('  [dashboard] ' + String(m.msg).slice(0, 300)); return; }
    if (role === 'host' && m.type === 'installcable') { admin('-Cable', () => setupStatus(s => send(ws, { type: 'setup', ...s }))); return; }
    if (role === 'host' && m.type === 'getadb') { getAdb(r => send(ws, { type: 'install', ...r })); return; }
    if (role === 'host' && m.to) {
      const c = clients.get(m.to); if (!c) return;
      // Browsers hide LAN IPs behind mDNS (.local) names that headsets often can't resolve: swap in the real IP.
      for (const hip of pickHostIP(c.ip)) send(c.ws, { ...fixMdns(m, hip), from: 'host' });
    } else if (role === 'client') {
      if (m.type === 'crashlog') { try { fs.writeFileSync(path.join(os.tmpdir(), 'quest_crash.log'), String(m.text || '')); console.log('  Headset app log saved: ' + path.join(os.tmpdir(), 'quest_crash.log')); } catch {} return; }
      if (m.type === 'pose') { onPose(id, clients.get(id), m); return; }
      if (m.type === 'device') { clients.get(id).device = m.device; pushRoster(); return; }
      if (m.type === 'capture') { autoCapture(); return; }
      if (m.type === 'wantvideo') { const c = clients.get(id); c.wantVideo = !!m.on; if (m.on) { c.waitKey = true; encoderCmd('K'); } ensureDesktop(); return; }
      if (m.type === 'mouse' && encoder && encoder.kind === 'D') { const b = Buffer.alloc(6); b.write('M'); b.writeUInt16LE(Math.max(0, Math.min(65535, Math.round(m.x * 65535))), 1); b.writeUInt16LE(Math.max(0, Math.min(65535, Math.round(m.y * 65535))), 3); b[5] = m.b & 3; encoderCmd(b); return; }
      if (m.type === 'key' && encoder && encoder.kind === 'D' && KEYS[m.k]) { const [vk, mods = 0] = KEYS[m.k], b = Buffer.alloc(4); b.write('Y'); b.writeUInt16LE(vk, 1); b[3] = mods; encoderCmd(b); return; }
      if (m.type === 'osk') { exec('start "" osk.exe'); return; }
      if (m.type === 'wheel' && encoder && encoder.kind === 'D') { const b = Buffer.alloc(3); b.write('W'); b.writeInt16LE(Math.max(-1200, Math.min(1200, Math.round(m.d))), 1); encoderCmd(b); return; }
      if (m.type === 'quality') { setQuality(m.preset); return; }
      if (m.type === 'charstep') { const k = String(m.key); if (k === 'reset') setCharacter({}); else if (Object.hasOwn(CHAR_STEP, k)) setCharacter({ ...character, [k]: character[k] + (m.dir > 0 ? 1 : -1) * CHAR_STEP[k] }); return; }
      if (m.type === 'hz') { const v = m.hz === 90 ? 90 : 72; if (v !== hz) { hz = v; writeQualityFile(); console.log('  Frame rate for the next game: ' + hz + ' Hz'); } return; }
      if (m.type === 'peek') { setPeek(m.on); return; }
      if (m.type === 'quitgame') { setPeek(false); quitGame('headset'); return; }
      if (m.type === 'games') { send(ws, { type: 'games', games: steamGames().filter(g => g.vr).map(({ id, name }) => ({ id, name })), xr }); return; }
      if (m.type === 'mods' && ws.isNative) { sendMods(ws, !!m.refresh); return; }
      if (m.type === 'modaction' && ws.isNative) { modAction(ws, m); return; }
      if (m.type === 'art') {   // native app: cover art as [0x49][id length][id][image bytes]
        const f = gameArt(String(m.id)); if (!f) return;
        fs.readFile(f, (e, d) => { if (e || d.length > 2e6) return; const idb = Buffer.from(String(m.id)); ws.send(Buffer.concat([Buffer.from([0x49, idb.length]), idb, d])); });
        return; }
      if (m.type === 'launch') { const g = steamGames().find(x => x.id === String(m.id)); if (g) launchGame(g); return; }
      if (m.type === 'needkey') { const c = clients.get(id); if (c) c.waitKey = true; if (Date.now() - (lastKeyAsk || 0) > 300) { lastKeyAsk = Date.now(); encoderCmd('K'); }
        if (c && c.udp && !manualMbps && Date.now() - lossAt > 1500) { lossAt = slowSince = Date.now(); chokeAt = vBitrate; chokeTime = lossAt; vStats.lost = (vStats.lost || 0) + 1; setBitrate(vBitrate * 0.88, true); }   // lost Wi-Fi packets: ease off
        return; }
      if (m.type === 'udpok') { const c = clients.get(id); if (c && c.udpPort) { c.udp = true; c.waitKey = true; encoderCmd('K'); console.log('  Video to ' + c.name + ' now over UDP'); } return; }
      if (m.type === 'ping') { send(ws, { type: 'pong', t: m.t }); return; }
      send(host, { ...fixMdns(m, ip), from: id });
    }
  });
  ws.on('close', () => {
    if (role === 'host' && host === ws) { host = null; for (const c of clients.values()) send(c.ws, { type: 'host-left' }); }
    if (role === 'client') { clients.delete(id); send(host, { type: 'leave', id }); pushRoster(); ensureDesktop(); }
    if (role === 'pose') poseListeners.delete(ws);
  });
}

// ---- Native ArcLink app for Quest (TCP 9949): same messages as the website, without the browser in the way ----
// Frames both ways: [u32 length][u8 kind][payload]; kind 'J' = JSON text, 'B' = binary (video 0x56 / audio 0x41).
net.createServer(sock => {
  sock.setNoDelay(true);
  const ee = new (require('events'))();
  const ws = Object.assign(ee, {
    readyState: 1, isNative: true,
    get bufferedAmount() { return sock.writableLength; },
    send(d) {
      if (ws.readyState !== 1) return;
      const bin = typeof d !== 'string', body = bin ? d : Buffer.from(d), h = Buffer.alloc(5);
      h.writeUInt32LE(body.length + 1, 0); h[4] = bin ? 0x42 : 0x4A; sock.write(h); sock.write(body);
    },
    close() { sock.destroy(); },
  });
  handleConn(ws, (sock.remoteAddress || '').replace('::ffff:', ''));
  let buf = Buffer.alloc(0);
  sock.on('data', d => {
    buf = buf.length ? Buffer.concat([buf, d]) : d;
    while (buf.length >= 4) {
      const len = buf.readUInt32LE(0); if (len > 1 << 20) { sock.destroy(); return; }
      if (buf.length < 4 + len) break;
      const body = buf.subarray(5, 4 + len), kind = buf[4]; buf = buf.subarray(4 + len);
      if (kind === 0x42) ee.emit('message', Buffer.from(body), true); else ee.emit('message', body.toString(), false);
    }
  });
  const gone = () => { if (ws.readyState === 1) { ws.readyState = 3; ee.emit('close'); } };
  sock.on('close', gone); sock.on('error', gone);
}).on('error', e => console.log('  native app port busy:', e.code)).listen(9949 + PSHIFT, '0.0.0.0');

server.on('error', e => {
  if (e.code === 'EADDRINUSE') { console.log('  ArcLink is already running.'); if (!process.env.NO_OPEN) openDashboard(); setTimeout(() => process.exit(0), 1500); }
  else throw e;
});
local.on('error', () => {});
local.listen(PORT + 1, '127.0.0.1');
server.listen(PORT, '0.0.0.0', () => {
  const ips = lanIPs();
  console.log('\n  ArcLink is running');
  console.log(`  PC dashboard : http://localhost:${PORT + 1}/host`);
  for (const ip of ips) console.log(`  Headset URL  : https://${ip}:${PORT}`);
  console.log('  (Accept the certificate warning once on each device.)\n');
  if (!process.env.NO_OPEN) openDashboard();
});
