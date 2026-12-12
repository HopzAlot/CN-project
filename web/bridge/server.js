// Local bridge between the browser and the C++ peer. It listens on 127.0.0.1 only and needs
// nothing but Node. Every browser tab gets its own peer process.
import { createReadStream, createWriteStream, existsSync } from 'node:fs';
import { mkdir, rename, rm, stat } from 'node:fs/promises';
import { createServer } from 'node:http';
import { createSocket } from 'node:dgram';
import { pipeline } from 'node:stream/promises';
import { Transform } from 'node:stream';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { Session } from './session.js';

const here = path.dirname(fileURLToPath(import.meta.url));
const repo = path.resolve(here, '../..');
const dist = path.resolve(here, '../dist');
const ROOT = process.env.P2P_ROOT || repo;
const PORT = Number(process.env.WEB_PORT || 8080);
const MAX_FILE = 143130624;      // the peer's limit: 8736 chunks of 16 KB
const IDLE_MS = 120000;          // a peer nobody is watching leaves the group

export function findPeerBinary() {
  if (process.env.PEER_BIN) return path.resolve(process.env.PEER_BIN);
  const exe = process.platform === 'win32' ? 'peer.exe' : 'peer';
  const places = ['build/Release', 'build', 'build-release', 'build/Debug', 'out/build/x64-Release'];
  return places.map((p) => path.join(repo, p, exe)).find((p) => existsSync(p));
}

const sessions = new Map();
const running = () => [...sessions.values()].filter((s) => ['starting', 'online'].includes(s.state.status));

function udpFree(port) {
  return new Promise((resolve) => {
    const s = createSocket('udp4');
    s.once('error', () => resolve(false));
    s.bind(port, () => s.close(() => resolve(true)));
  });
}

async function pickPort(wanted) {
  if (wanted) {
    if (!(await udpFree(wanted))) throw new Error(`UDP port ${wanted} is already in use`);
    return wanted;
  }
  for (let p = 5001; p < 5100; p++)
    if (!running().some((s) => s.state.port === p) && (await udpFree(p))) return p;
  throw new Error('no free UDP port between 5001 and 5099');
}

function send(res, code, body) {
  res.writeHead(code, { 'content-type': 'application/json', 'cache-control': 'no-store' });
  res.end(JSON.stringify(body));
}

async function readJson(req) {
  let text = '';
  for await (const chunk of req) {
    text += chunk;
    if (text.length > 10000) throw new Error('request too large');
  }
  return text ? JSON.parse(text) : {};
}

// a line break would reach the peer as a second command
const hasControl = (s) => /[\x00-\x08\x0a-\x1f\x7f]/.test(s);

export function safeName(name) {
  const clean = String(name).replace(/[^A-Za-z0-9 ._()-]/g, '_').replace(/^[ .]+|[ .]+$/g, '');
  return clean.slice(-100) || 'file';
}

async function createSession(body) {
  const name = String(body.name || '');
  if (!/^[A-Za-z0-9_-]{1,20}$/.test(name) || /^\d+$/.test(name))
    throw new Error('name: 1 to 20 letters, digits, - or _, and not only digits');
  if (running().some((s) => s.state.name === name)) throw new Error(`${name} is already running on this computer`);
  const join = String(body.join || '').trim();
  if (join && !/^(\d{1,3}\.){3}\d{1,3}:\d{1,5}$/.test(join)) throw new Error('join needs IP:PORT, like 192.168.1.5:5001');
  const loss = Math.min(50, Math.max(0, Math.trunc(Number(body.loss) || 0)));
  const bin = findPeerBinary();
  if (!bin) throw new Error('peer program not found: build the C++ project first (see web/README.md)');
  const port = await pickPort(Math.trunc(Number(body.port) || 0));

  const session = new Session({ bin, name, port, join, loss, root: ROOT });
  sessions.set(session.key, session);
  try {
    await session.ready;
  } catch (err) {
    sessions.delete(session.key);
    throw err;
  }
  watchIdle(session);
  return session;
}

function watchIdle(session) {
  clearTimeout(session.idle);
  if (session.listeners.size === 0) session.idle = setTimeout(() => session.leave(true), IDLE_MS).unref();
}

function events(req, res, session) {
  res.writeHead(200, { 'content-type': 'text/event-stream', 'cache-control': 'no-store', connection: 'keep-alive' });
  const push = (event, data) => res.write(`event: ${event}\ndata: ${JSON.stringify(data)}\n\n`);
  push('history', session.messages);
  push('state', session.state);
  session.listeners.add(push);
  clearTimeout(session.idle);
  req.on('close', () => {
    session.listeners.delete(push);
    watchIdle(session);
  });
}

async function upload(req, res, session, url) {
  const name = safeName(url.searchParams.get('name') || '');
  const folder = path.join(session.dir, 'uploads');
  await mkdir(folder, { recursive: true });
  const target = path.join(folder, name);
  const temp = `${target}.part`;
  let size = 0;
  const limit = new Transform({
    transform(chunk, _enc, done) {
      size += chunk.length;
      done(size > MAX_FILE ? new Error('the file is over the 143 MB limit') : null, chunk);
    },
  });
  try {
    await pipeline(req, limit, createWriteStream(temp));
    if (size === 0) throw new Error('the file is empty');
    await rename(temp, target);
  } catch (err) {
    await rm(temp, { force: true });
    return send(res, 400, { error: err.message });
  }
  const refused = await session.command(`share ${target}`);
  return refused ? send(res, 409, { error: refused }) : send(res, 200, { name });
}

async function downloadFile(res, session, name) {
  const file = path.join(session.dir, 'downloads', path.basename(name));
  const info = await stat(file).catch(() => null);
  if (!info?.isFile()) return send(res, 404, { error: 'not downloaded yet' });
  res.writeHead(200, {
    'content-type': 'application/octet-stream',
    'content-length': info.size,
    'content-disposition': `attachment; filename*=UTF-8''${encodeURIComponent(path.basename(name))}`,
  });
  await pipeline(createReadStream(file), res).catch(() => {});
}

async function api(req, res, url) {
  const parts = url.pathname.split('/').filter(Boolean).slice(1);
  if (req.method === 'GET' && parts[0] === 'info') {
    return send(res, 200, {
      built: !!findPeerBinary(),
      local: running().filter((s) => s.state.status === 'online')
        .map((s) => ({ name: s.state.name, join: `127.0.0.1:${s.state.port}` })),
    });
  }
  if (parts[0] !== 'sessions') return send(res, 404, { error: 'not found' });
  if (req.method === 'POST' && parts.length === 1) {
    const session = await createSession(await readJson(req));
    return send(res, 201, { key: session.key });
  }
  const session = sessions.get(parts[1]);
  if (!session) return send(res, 404, { error: 'that peer is gone' });
  const action = parts[2];
  if (req.method === 'GET' && action === 'events') return events(req, res, session);
  if (req.method === 'GET' && action === 'downloads') return downloadFile(res, session, decodeURIComponent(parts[3] || ''));
  if (req.method !== 'POST') return send(res, 405, { error: 'method not allowed' });
  if (action === 'upload') return upload(req, res, session, url);

  const body = await readJson(req);
  if (action === 'chat') {
    const text = String(body.text || '');
    const to = String(body.to || '');
    if (hasControl(text)) return send(res, 400, { error: 'the message has a line break' });
    if (!text.trim()) return send(res, 400, { error: 'the message is empty' });
    const peer = session.state.peers.find((p) => p.id === to);
    if (to && !peer) return send(res, 409, { error: 'that peer has left' });
    const refused = await session.command(peer ? `msg ${peer.id} ${text}` : `chat ${text}`);
    if (refused) return send(res, 409, { error: refused });
    session.add({ kind: 'mine', from: session.state.name, to: peer?.name, text: text.trimStart() });
    return send(res, 200, {});
  }
  if (action === 'download') {
    const id = String(body.id || '');
    if (!/^\d+$/.test(id)) return send(res, 400, { error: 'unknown file' });
    const refused = await session.command(`download ${id}`);
    return refused ? send(res, 409, { error: refused }) : send(res, 200, {});
  }
  if (action === 'leave') return send(res, 200, { warning: await session.leave(!!body.force) });
  if (action === 'crash') {
    session.crash();
    return send(res, 200, {});
  }
  return send(res, 404, { error: 'not found' });
}

const TYPES = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript', '.css': 'text/css', '.svg': 'image/svg+xml', '.woff2': 'font/woff2', '.woff': 'font/woff' };

async function serveApp(res, url) {
  let file = path.join(dist, path.normalize(url.pathname));
  if (!file.startsWith(dist) || !(await stat(file).catch(() => null))?.isFile()) file = path.join(dist, 'index.html');
  if (!existsSync(file)) {
    res.writeHead(503, { 'content-type': 'text/plain' });
    return res.end('The web app is not built yet. In the web folder run: npm run build');
  }
  res.writeHead(200, { 'content-type': TYPES[path.extname(file)] || 'application/octet-stream' });
  createReadStream(file).pipe(res);
}

// Only pages served by this bridge may talk to it. Another website open in the same browser
// must not be able to make this computer share a file.
export function allowed(req) {
  const host = (req.headers.host || '').replace(/:\d+$/, '');
  if (!['localhost', '127.0.0.1'].includes(host)) return false;
  return req.method === 'GET' || req.headers['x-p2p'] === '1';
}

export function startServer(port = PORT) {
  const server = createServer(async (req, res) => {
    try {
      if (!allowed(req)) return send(res, 403, { error: 'forbidden' });
      const url = new URL(req.url, 'http://localhost');
      if (url.pathname.startsWith('/api/')) await api(req, res, url);
      else await serveApp(res, url);
    } catch (err) {
      if (!res.headersSent) send(res, 400, { error: err.message });
      else res.end();
    }
  });
  server.requestTimeout = 0;
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, '127.0.0.1', () => resolve(server));
  });
}

export function stopAll() {
  for (const s of sessions.values()) s.proc.kill();
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  await startServer();
  console.log(`p2p_share web is on http://localhost:${PORT}`);
  if (!findPeerBinary()) console.log('Warning: peer program not found. Build the C++ project first.');
  process.on('exit', stopAll);
  for (const sig of ['SIGINT', 'SIGTERM']) process.on(sig, () => process.exit(0));
}
