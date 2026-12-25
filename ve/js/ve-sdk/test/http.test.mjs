import assert from 'node:assert/strict';
import { test } from 'node:test';
import { VeHttpClient } from '../dist/index.js';

test('pushRest accepts the empty response from a successful merge push', async (t) => {
  const fetch = t.mock.method(globalThis, 'fetch', async () => new Response('', { status: 200 }));
  const client = new VeHttpClient('http://localhost:12000/');

  assert.equal(await client.pushRest('/test/tree', '{"a":1}'), undefined);

  const [url, init] = fetch.mock.calls[0].arguments;
  assert.equal(url, 'http://localhost:12000/data/test/tree');
  assert.equal(init.method, 'PUT');
  assert.equal(init.headers['Content-Type'], 'application/json');
  assert.equal(init.body, '{"a":1}');
});

test('pushRest reports HTTP failures even when the body is not JSON', async (t) => {
  t.mock.method(globalThis, 'fetch', async () => new Response('node not found', { status: 404 }));
  const client = new VeHttpClient('http://localhost:12000');

  await assert.rejects(client.pushRest('missing', '{}'), /HTTP 404 \/data\/missing: node not found/);
});

test('reorder sends Envelope v2.2 reorder op for both {from, to} and {order}', async (t) => {
  const fetch = t.mock.method(
    globalThis,
    'fetch',
    async () => new Response(JSON.stringify({ code: 0, data: { path: 'list', changed: true } }), { status: 200 }),
  );
  const client = new VeHttpClient('http://localhost:12000');

  const r1 = await client.reorder('list', { from: 0, to: 2 });
  assert.deepEqual(r1, { path: 'list', changed: true });
  assert.deepEqual(JSON.parse(fetch.mock.calls[0].arguments[1].body), {
    op: 'reorder',
    params: { path: 'list', from: 0, to: 2 },
  });

  const r2 = await client.reorder('list', { order: ['c', 'a'] });
  assert.deepEqual(r2, { path: 'list', changed: true });
  assert.deepEqual(JSON.parse(fetch.mock.calls[1].arguments[1].body), {
    op: 'reorder',
    params: { path: 'list', order: ['c', 'a'] },
  });
});
