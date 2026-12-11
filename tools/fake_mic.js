// Pretends to be the Quest app sending its microphone: a 440 Hz tone as "MIC1" frames for a few seconds.
// Usage: node fake_mic.js <pc-ip> [seconds]
const net = require('net');
const ip = process.argv[2] || '127.0.0.1', secs = Number(process.argv[3]) || 6;
const frame = (kind, body) => { const h = Buffer.alloc(5); h.writeUInt32LE(body.length + 1, 0); h[4] = kind; return Buffer.concat([h, body]); };
const s = net.connect(9949, ip, () => {
  s.write(frame(0x4A, Buffer.from(JSON.stringify({ type: 'hello', role: 'client', device: 'vr', name: 'Fake mic' }))));
  let n = 0, sent = 0;
  const t = setInterval(() => {
    const b = Buffer.alloc(4 + 960 * 2); b.write('MIC1');
    for (let i = 0; i < 960; i++) b.writeInt16LE(Math.round(Math.sin((n++) * 2 * Math.PI * 440 / 48000) * 12000), 4 + i * 2);
    s.write(frame(0x42, b)); sent++;
  }, 20);
  setTimeout(() => { clearInterval(t); console.log('sent', sent, 'mic frames'); s.destroy(); }, secs * 1000);
});
s.on('data', () => {}); s.on('error', e => console.log('error', e.message));
