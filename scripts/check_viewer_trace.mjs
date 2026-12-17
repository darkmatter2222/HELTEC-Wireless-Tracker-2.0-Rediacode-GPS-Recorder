// Run the shared viewer client with a stub transport and no live service.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
const source = readFileSync(new URL('../web/vega-tracker-viewer/src/api.js', import.meta.url), 'utf8')
  .replace('import.meta.env.VITE_API_URL', 'undefined');
const api = await import('data:text/javascript;base64,' + Buffer.from(source).toString('base64'));
const records = [];
console.warn = console.debug = (...args) => records.push(args);
let count = 0;
globalThis.fetch = async (url, options) => {
  count++;
  const id = options.headers.get('X-Request-ID');
  assert.match(id, /^[a-f0-9]{32}$/);
  if (count === 1) {
    assert.equal(options.method, 'PATCH');
    assert.equal(options.headers.get('Content-Type'), 'application/json');
    assert.ok(options.body.includes('PRIVATE'));
    return new Response('{}', {headers: {'X-Request-ID': id}});
  }
  if (count === 2) return new Response('failure', { status: 503 });
  throw new Error('offline');
};
await api.renameSession('PRIVATE', 'PRIVATE');
await assert.rejects(api.fetchAreaSessions({minLat:'PRIVATE'}), /503/);
await assert.rejects(api.fetchSessions(), /offline/);
assert.equal(count, 3);
assert.equal(records.length, 3);
assert.equal(new Set(records.map(r => r[1].trace)).size, 3);
assert.ok(!JSON.stringify(records).includes('PRIVATE'));
console.log('PASS viewer success, HTTP failure, transport failure, privacy');
