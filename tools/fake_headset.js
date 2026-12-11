// Fake headset for testing ArcLink XR without a real one.
// Sends the same 44-float tracking packet the ArcLink server sends (UDP 127.0.0.1:9944) at 90 Hz.
// Control it by writing JSON to tools/fake_headset.json (re-read every frame):
//   { "head": {"yaw":0,"pitch":0}, "right": {"x":0.2,"y":1.3,"z":-0.3,"yaw":0,"pitch":0,"trigger":0},
//     "left": {...}, "play": false }
// "play": true swings both sabers and turns the head like real Beat Saber gameplay.
const dgram = require('dgram'), fs = require('fs'), path = require('path');
const sock = dgram.createSocket('udp4');
const CFG = path.join(__dirname, 'fake_headset.json');
const d2r = Math.PI / 180;
function quat(yaw, pitch, roll = 0) { // YXZ: yaw around Y, then pitch around X
  const cy = Math.cos(yaw / 2), sy = Math.sin(yaw / 2), cp = Math.cos(pitch / 2), sp = Math.sin(pitch / 2), cr = Math.cos(roll / 2), sr = Math.sin(roll / 2);
  return [cy * sp * cr + sy * cp * sr, sy * cp * cr - cy * sp * sr, cy * cp * sr - sy * sp * cr, cy * cp * cr + sy * sp * sr];
}
let cfg = {}, t0 = Date.now(), lastRead = 0;
setInterval(() => {
  const now = Date.now(), t = (now - t0) / 1000;
  if (now - lastRead > 100) { lastRead = now; try { cfg = JSON.parse(fs.readFileSync(CFG, 'utf8')); } catch {} }
  const play = !!cfg.play;
  const h = cfg.head || {};
  // gameplay: head sways +-25 deg yaw at ~0.6 Hz and nods, like watching notes; sabers slash fast
  const yaw = (h.yaw || 0) * d2r + (play ? 25 * d2r * Math.sin(t * 3.7) : 0);
  const pitch = (h.pitch || 0) * d2r + (play ? 8 * d2r * Math.sin(t * 2.3) : 0);
  const f = new Float32Array(44); let i = 0;
  const put = a => { for (const v of a) f[i++] = v; };
  put([0, 1.7, 0]); put(quat(yaw, pitch));
  put([-1.0, 0.9, 0.9, -1.1]); f[i++] = 0.064;
  for (const side of ['left', 'right']) {
    const c = cfg[side] || {}, s = side === 'left' ? -1 : 1;
    let x = c.x ?? 0.22 * s, y = c.y ?? 1.25, z = c.z ?? -0.35, cyaw = (c.yaw || 0) * d2r, cpitch = (c.pitch || 0) * d2r;
    if (play) { const ph = t * 6 + (s > 0 ? 0 : Math.PI); y += 0.35 * Math.sin(ph); x += 0.25 * Math.cos(ph); cpitch += 70 * d2r * Math.sin(ph); }
    put([x, y, z]); put(quat(cyaw, cpitch));
    put([c.trigger || 0, c.grip || 0, 0, 0, c.a || 0, c.b || 0, 0, 0, 1]);
  }
  sock.send(Buffer.from(f.buffer), 9944, '127.0.0.1');
}, 11);
console.log('fake headset running (edit tools/fake_headset.json to steer it)');
