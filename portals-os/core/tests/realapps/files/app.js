// uses what npm installed
const express = require('express'), _ = require('lodash'), http = require('http'), fs = require('fs')
console.log('lodash', _.chunk([1, 2, 3, 4, 5], 2).length, _.camelCase('hello big world'))
console.log('hooks', fs.readFileSync('hook.txt', 'latin1').replace(/\r?\n/g, ' ').trim())
const app = express(); app.use(express.json()); app.post('/sum', (q, r) => r.json({ sum: _.sum(q.body) }))
const s = app.listen(0, '127.0.0.1', () => {
  const q = http.request({ port: s.address().port, host: '127.0.0.1', path: '/sum', method: 'POST', headers: { 'content-type': 'application/json' } }, r => {
    let t = ''; r.on('data', d => t += d).on('end', () => { console.log('express', r.statusCode, t); s.close() }) })
  q.end('[1,2,39]')
})
