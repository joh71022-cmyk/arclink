// node tools/test_character.js
const assert = require('assert');
const C = require('../character');
const near = (a, b) => a.forEach((v, i) => assert(Math.abs(v - b[i]) < 1e-6, `${a} != ${b}`));
const head = { p: [0, 1.7, 0], q: [0, 0, 0, 1] }, hand = { p: [0.2, 1.2, -0.3], q: [0, 0, 0, 1] };
const normal = C.clean({});

near(C.adjustHand(head, hand, 1, normal).p, hand.p);                       // normal settings change nothing
near(C.adjustHand(head, hand, 1, normal).q, hand.q);
near(C.adjustHead(head, C.clean({ height: 50 })).p, [0, 2.2, 0]);
near(C.adjustHand(head, hand, 1, C.clean({ height: 50 })).p, [0.2, 1.7, -0.3]);
near(C.adjustHand(head, hand, 1, C.clean({ arm: 200 })).p, [0.4, 0.9, -0.6]);
near(C.adjustHand(head, hand, 1, C.clean({ spread: 20 })).p, [0.3, 1.2, -0.3]);   // right hand goes right
near(C.adjustHand(head, hand, -1, C.clean({ spread: 20 })).p, [0.1, 1.2, -0.3]);  // other side goes left
assert.strictEqual(C.clean({ height: 9999 }).height, 100);
assert.strictEqual(C.clean({ arm: 'x' }).arm, 100);

const prev = { p: [0, 0, 0], q: [0, 0, 0, 1] };
const jitter = C.steady(prev, { p: [0.002, 0, 0], q: [0, 0, 0, 1] }, 100);
assert(jitter.p[0] < 0.001, 'small jitter is damped');
near(C.steady(prev, { p: [0.1, 0, 0], q: [0, 0, 0, 1] }, 100).p, [0.1, 0, 0]);    // fast swing is not delayed
near(C.steady(prev, { p: [0.002, 0, 0], q: [0, 0, 0, 1] }, 0).p, [0.002, 0, 0]);  // off
console.log('PASS character');
