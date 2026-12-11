// "Your character": changes to the tracking before it reaches the game, set from the PC dashboard.
// Applied on top of the headset app's own height and arm settings. Poses are {p:[x,y,z], q:[x,y,z,w]}.
const LIMITS = {           // [min, max, normal]
  height: [-100, 100, 0],  // cm, head and hands
  arm: [50, 200, 100],     // % reach from the shoulders
  spread: [-30, 30, 0],    // cm, hands further apart
  handUp: [-30, 30, 0],    // cm
  handFwd: [-30, 30, 0],   // cm, in the direction you face
  tilt: [-90, 90, 0],      // degrees, hands point up (+) or down (-)
  smooth: [0, 100, 0],     // hand jitter filter strength
};
function clean(v) {
  const out = {};
  for (const [k, [min, max, def]] of Object.entries(LIMITS)) {
    const n = Number(v && v[k]);
    out[k] = v && v[k] !== undefined && Number.isFinite(n) ? Math.max(min, Math.min(max, n)) : def;
  }
  return out;
}

const qmul = (a, b) => [
  a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
  a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
  a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
  a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]];

// Jitter filter. Slow movement is steadied; anything over 2 cm in one update passes straight through, so fast
// swings (Gorilla Tag jumps, Beat Saber cuts) get no added delay.
function steady(prev, pose, strength) {
  if (!prev || !strength) return pose;
  const d = Math.hypot(...pose.p.map((v, i) => v - prev.p[i]));
  const still = 1 - 0.8 * strength / 100;                       // how much of a tiny movement gets through
  const a = Math.min(1, still + (1 - still) * d / 0.02);
  const sign = pose.q.reduce((s, v, i) => s + v * prev.q[i], 0) < 0 ? -1 : 1;
  const q = pose.q.map((v, i) => prev.q[i] * sign + (v - prev.q[i] * sign) * a);
  const len = Math.hypot(...q) || 1;
  return { p: pose.p.map((v, i) => prev.p[i] + (v - prev.p[i]) * a), q: q.map(v => v / len) };
}

function adjustHead(head, c) { return { p: [head.p[0], head.p[1] + c.height / 100, head.p[2]], q: head.q }; }

// head is the unadjusted head pose; side is -1 for left, 1 for right.
function adjustHand(head, hand, side, c) {
  const [x, y, z, w] = head.q;
  const yaw = Math.atan2(2 * (w * y + x * z), 1 - 2 * (y * y + x * x));
  const right = [Math.cos(yaw), 0, -Math.sin(yaw)], fwd = [-Math.sin(yaw), 0, -Math.cos(yaw)];
  const shoulder = [head.p[0], head.p[1] - 0.2, head.p[2]];
  const p = hand.p.map((v, i) => shoulder[i] + (v - shoulder[i]) * c.arm / 100
    + right[i] * side * c.spread / 200 + fwd[i] * c.handFwd / 100);
  p[1] += (c.height + c.handUp) / 100;
  const h = c.tilt * Math.PI / 360;
  return { p, q: qmul(hand.q, [Math.sin(h), 0, 0, Math.cos(h)]) };
}

module.exports = { LIMITS, clean, steady, adjustHead, adjustHand };
