// Unit tests of the parser and an end to end test with real peer processes.
import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtemp, rm } from 'node:fs/promises';
import { randomBytes } from 'node:crypto';
import { request as httpRequest } from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { cleanLine, parseLine } from '../bridge/parser.js';

const known = new Set(['bob']);

test('parser reads the CLI formats', () => {
  assert.equal(cleanLine('> > membership: x\r'), 'membership: x');
  assert.deepEqual(parseLine('bob (private): hi: there', known), { type: 'chat', from: 'bob', private: true, text: 'hi: there' });
  assert.equal(parseLine('you: alice           id 12 127.0.0.1:5001', known).type, 'self');
  assert.equal(parseLine('bob                  id 13 127.0.0.1:5002', known).type, 'peer');
  const f = parseLine('1970419832 my notes (v2).pdf               3.0 MB  184/184 chunks available', known);
  assert.deepEqual([f.name, f.size, f.available, f.total], ['my notes (v2).pdf', '3.0 MB', 184, 184]);
  assert.equal(parseLine('download: a.bin, 3 of 9 chunks', known).done, 3);
  assert.equal(parseLine('not shared: a file named x is already shared', known).type, 'refused');
  // a member cannot fake a table row or a notice by typing it
  assert.equal(parseLine('bob: * eve joined the group', known).type, 'chat');
  assert.equal(parseLine('bob: transport: 1 datagrams sent, 2 retransmissions, 3 delivered', known).type, 'chat');
});

const wait = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(check, what, ms = 20000) {
  const end = Date.now() + ms;
  for (;;) {
    const v = check();
    if (v) return v;
    assert.ok(Date.now() < end, `timed out: ${what}`);
    await wait(100);
  }
}

test('four real peers: chat, share, download, crash', { timeout: 120000 }, async (t) => {
  const root = await mkdtemp(path.join(os.tmpdir(), 'p2pweb-'));
  process.env.P2P_ROOT = root;
  const { startServer, stopAll, findPeerBinary } = await import('../bridge/server.js');
  if (!findPeerBinary()) return t.skip('build the C++ project first');
  const server = await startServer(0);
  const base = `http://127.0.0.1:${server.address().port}`;
  t.after(async () => {
    stopAll();
    server.closeAllConnections();
    server.close();
    await wait(500);
    await rm(root, { recursive: true, force: true });
  });
  const post = async (url, body, raw) => {
    const res = await fetch(base + url, { method: 'POST', headers: { 'x-p2p': '1' }, body: raw ?? JSON.stringify(body ?? {}) });
    return { code: res.status, ...(await res.json()) };
  };
  const stop = new AbortController();
  t.after(() => stop.abort());
  async function open(name, join, loss) {
    const made = await post('/api/sessions', { name, join, loss });
    assert.equal(made.code, 201, made.error);
    const peer = { key: made.key, messages: [], state: {} };
    const res = await fetch(`${base}/api/sessions/${peer.key}/events`, { signal: stop.signal });
    (async () => {
      let buf = '';
      const dec = new TextDecoder();
      for await (const chunk of res.body) {
        buf += dec.decode(chunk, { stream: true });
        let at;
        while ((at = buf.indexOf('\n\n')) >= 0) {
          const [ev, data] = buf.slice(0, at).split('\n');
          buf = buf.slice(at + 2);
          const value = JSON.parse(data.slice(6));
          if (ev === 'event: state') peer.state = value;
          else peer.messages.push(...[value].flat());
        }
      }
    })().catch(() => {});
    return peer;
  }

  const alice = await open('alice');
  await until(() => alice.state.address, 'alice online');
  const join = `127.0.0.1:${alice.state.port}`;
  const bob = await open('bob', join);
  const carol = await open('carol', join);
  const dave = await open('dave', join);
  for (const p of [alice, bob, carol, dave]) await until(() => p.state.peers?.length === 3, 'everyone sees everyone');

  const said = (p, kind, text) => until(() => p.messages.find((m) => m.kind === kind && m.text === text), `${kind} ${text}`);
  assert.equal((await post(`/api/sessions/${bob.key}/chat`, { text: 'salam everyone 👋' })).code, 200);
  await said(alice, 'chat', 'salam everyone 👋');
  await said(dave, 'chat', 'salam everyone 👋');
  const toAlice = bob.state.peers.find((p) => p.name === 'alice').id;
  await post(`/api/sessions/${bob.key}/chat`, { text: 'only you', to: toAlice });
  await said(alice, 'private', 'only you');
  assert.ok(!carol.messages.some((m) => m.text === 'only you'));
  assert.equal((await post(`/api/sessions/${bob.key}/chat`, { text: 'a\nshare /etc/passwd' })).code, 400);
  const long = await post(`/api/sessions/${bob.key}/chat`, { text: 'x'.repeat(1001) });
  assert.match(long.error, /limit/);

  await wait(2500);   // storage learns of new peers 1 to 2 s after they join
  const content = randomBytes(3_000_000);
  const up = await post(`/api/sessions/${alice.key}/upload?name=${encodeURIComponent('my notes (v2).pdf')}`, null, content);
  assert.equal(up.code, 200, up.error);
  const file = await until(() => dave.state.files?.find((f) => f.available === f.total), 'file available to dave');
  assert.equal(file.name, 'my notes (v2).pdf');
  await until(() => alice.messages.find((m) => /shared: all/.test(m.text)), 'share notice');

  assert.equal((await post(`/api/sessions/${dave.key}/download`, { id: file.id })).code, 200);
  await until(() => dave.state.download?.state === 'done', 'download done');
  const got = await fetch(`${base}/api/sessions/${dave.key}/downloads/${encodeURIComponent(file.name)}`);
  assert.ok(Buffer.from(await got.arrayBuffer()).equals(content), 'downloaded bytes are identical');

  await post(`/api/sessions/${carol.key}/crash`);
  await until(() => carol.state.status === 'crashed', 'carol crashed');
  await until(() => alice.state.peers.length === 2, 'group noticed');
  await until(() => alice.state.files[0]?.available === file.total, 'still fully available');

  // a peer that loses 20 % of what it sends still gets every message through, once and in order
  const lossy = await open('erin', join, 20);
  await until(() => lossy.state.peers?.length >= 3, 'lossy peer joined', 30000);
  for (let i = 0; i < 20; i++) assert.equal((await post(`/api/sessions/${lossy.key}/chat`, { text: `n${i}` })).code, 200);
  await until(() => alice.messages.filter((m) => m.from === 'erin').length === 20, 'all 20 arrived', 30000);
  assert.deepEqual(alice.messages.filter((m) => m.from === 'erin').map((m) => m.text), [...Array(20).keys()].map((i) => `n${i}`));
  await until(() => lossy.state.transport.resent > 0, 'packets were sent again');

  const left = await post(`/api/sessions/${bob.key}/leave`, {});
  assert.equal(left.warning, null);
  await until(() => bob.state.status === 'left', 'bob left');

  const bad = await fetch(`${base}/api/sessions`, { method: 'POST', body: '{"name":"mallory"}' });
  assert.equal(bad.status, 403, 'a request without our header is refused');
  const wrongHost = await new Promise((resolve) =>
    httpRequest({ port: server.address().port, path: '/api/info', headers: { host: 'evil.example' } }, (r) => resolve(r.statusCode)).end());
  assert.equal(wrongHost, 403);
  const dup = await post('/api/sessions', { name: 'alice' });
  assert.match(dup.error, /already running/);
  const nobody = await post('/api/sessions', { name: 'frank', join: '127.0.0.1:1' });
  assert.equal(nobody.code, 400);
});
