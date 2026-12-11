// Test tool: pretends to be the native ArcLink Quest app on TCP 9949 (same bytes the APK sends/receives).
// Usage: node fake_quest_app.js <pc-ip> <seconds> [out.h264]
const net = require('net'), fs = require('fs');
const [ip = '127.0.0.1', secs = '15', dump] = process.argv.slice(2);
const s = net.connect(9949, ip); s.setNoDelay(true);
const frame = (kind, body) => { const b = Buffer.from(body), h = Buffer.alloc(5); h.writeUInt32LE(b.length + 1, 0); h[4] = kind.charCodeAt(0); s.write(Buffer.concat([h, b])); };
const J = o => frame('J', JSON.stringify(o));
const st = { video: 0, keys: 0, meta: 0, sbs: 0, bytes: 0, audio: 0, json: {}, games: null, size: '', vstat: null, haptic: 0 };
const out = dump ? fs.createWriteStream(dump) : null;
let buf = Buffer.alloc(0);
s.on('connect', () => {
  J({ type: 'hello', role: 'client', name: 'Quest (ArcLink app)', device: 'vr', ua: 'ArcLink native', caps: { H264: 'hw' } });
  J({ type: 'wantvideo', on: true }); J({ type: 'games' });
  let t = 0;
  setInterval(() => { t += 1 / 72; const yaw = Math.sin(t) * 0.4;
    J({ type: 'pose', h: { p: [0, 1.6, 0], q: [0, Math.sin(yaw / 2), 0, Math.cos(yaw / 2)] }, fov: [-1, 1, 1, -1], ipd: 0.063, ui: 0,
        c: { left: { p: [-0.2, 1.3, -0.3], q: [0, 0, 0, 1], b: [0, 0, 0, 0, 0, 0, 0], ax: [0, 0, 0, 0] }, right: { p: [0.2, 1.3, -0.3], q: [0, 0, 0, 1], b: [0.5, 0, 0, 0, 0, 0, 0], ax: [0, 0, 0, 0] } } }); }, 1000 / 72);
});
s.on('data', d => {
  buf = Buffer.concat([buf, d]);
  while (buf.length >= 5) {
    const len = buf.readUInt32LE(0); if (buf.length < 4 + len) break;
    const kind = String.fromCharCode(buf[4]), body = buf.subarray(5, 4 + len); buf = buf.subarray(4 + len);
    if (kind === 'J') { const m = JSON.parse(body.toString()); st.json[m.type] = (st.json[m.type] || 0) + 1; if (m.type === 'games') st.games = m.games.length; if (m.type === 'vstat') st.vstat = { preset: m.preset, mbps: m.mbps, fps: m.encFps, verdict: m.verdict && m.verdict.headline }; if (m.type === 'haptic') st.haptic++; }
    else if (body[0] === 0x56) { st.video++; st.bytes += body.length; const f = body[1]; if (f & 1) st.keys++; if (f & 4) st.meta++; if (f & 2) st.sbs++;
      st.size = body.readUInt16LE(2) + 'x' + body.readUInt16LE(4); if (out) out.write(body.subarray(f & 4 ? 70 : 10)); }
    else if (body[0] === 0x41) st.audio++;
  }
});
s.on('error', e => { console.log('ERROR', e.message); process.exit(1); });
setTimeout(() => { st.mbps = +(st.bytes * 8 / secs / 1e6).toFixed(1); st.fps = +(st.video / secs).toFixed(1); console.log(JSON.stringify(st)); if (out) out.end(); s.destroy(); setTimeout(() => process.exit(0), 200); }, secs * 1000);
