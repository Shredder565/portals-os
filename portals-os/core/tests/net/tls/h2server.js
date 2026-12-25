// h2server.js CERTDIR PORT READYFILE [CLIENT-CA] - an HTTP/2 server for the tests: Node's http2 module (nghttp2), not our code.
// Routes: /big?n=N  /post (echo)  /headers  /trailers  /reset?n=N (dies after N bytes)  /goaway  /slow?ms=N  /chars  /many
const http2 = require('http2'), fs = require('fs'), zlib = require('zlib')
const [, , dir, port, ready, ca] = process.argv
let sessions = 0
const s = http2.createSecureServer({ key: fs.readFileSync(dir + '/leaf-ec.key'), cert: fs.readFileSync(dir + '/leaf-ec-chain.pem'), allowHTTP1: true,
  ...(ca ? { requestCert: true, rejectUnauthorized: true, ca: fs.readFileSync(ca) } : {}), settings: { initialWindowSize: 20000, maxConcurrentStreams: 50 } })
s.on('session', x => { x.id = ++sessions; x.on('error', () => {}) })
s.on('stream', (st, h) => {
  const u = new URL(h[':path'], 'https://x'), n = +(u.searchParams.get('n') || 1000), id = { 'x-session': st.session.id, 'x-stream': st.id, 'x-peer': st.session.socket.getPeerCertificate?.()?.subject?.CN || '' }
  st.on('error', () => {})
  const body = b => { st.respond({ ':status': 200, 'content-length': b.length, 'x-body-crc32': crc(b), ...id }); st.end(b) }
  const p = u.pathname
  if (p === '/big') { const b = Buffer.alloc(n); for (let i = 0; i < n; i++) b[i] = i * 31 >> 3; return body(b) }
  if (p === '/post') { const q = []; st.on('data', d => q.push(d)); return st.on('end', () => body(Buffer.concat(q))) }
  if (p === '/headers') return body(Buffer.from(Object.entries(h).map(([k, v]) => k + ': ' + v + '\n').join('')))
  if (p === '/trailers') { st.respond({ ':status': 200, ...id }, { waitForTrailers: true }); st.on('wantTrailers', () => st.sendTrailers({ 'x-end': 'yes' })); return st.end('with trailers') }
  if (p === '/reset') { st.respond({ ':status': 200, ...id }); st.write(Buffer.alloc(n)); return setTimeout(() => st.destroy(new Error('on purpose')), 200) }
  if (p === '/goaway') { const x = st.session; body(Buffer.from('bye')); return setTimeout(() => x.goaway(0), 50) }
  if (p === '/slow') return setTimeout(() => body(Buffer.from('slow')), +u.searchParams.get('ms'))
  if (p === '/chars') { let c = ''; for (let i = 32; i < 127; i++) c += String.fromCharCode(i); for (let i = 128; i < 256; i++) c += String.fromCharCode(i); st.respond({ ':status': 200, 'x-chars': 'aeiost'.repeat(100) + c + '.', 'x-again': 'v'.repeat(300), ...id }); return st.end('ok') }
  if (p === '/many') { const o = { ':status': 200, ...id }; for (let i = 0; i < 200; i++) o['x-h' + i] = 'value ' + i + ' ' + 'z'.repeat(i); st.additionalHeaders({ ':status': 103, link: '</a.css>' }); st.respond(o); return st.end('ok') }
  st.respond({ ':status': 404 }); st.end('no')
})
function crc(b) { return (zlib.crc32(b) >>> 0).toString(16).padStart(8, '0') }
s.on('request', (q, r) => { if (q.httpVersionMajor === 1) r.end('HTTP/1.1 here\n') })
process.on('uncaughtException', e => console.error('h2server:', e.code || e.message))      // (a client that gives a stream up)
s.listen(+port, '127.0.0.1', () => fs.writeFileSync(ready, 'x'))
