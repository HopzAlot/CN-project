// One running C++ peer. Commands go to its stdin one at a time; each is followed by "status",
// whose last line ("transport: ...") marks the end of the answer.
import { spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { createInterface } from 'node:readline';
import path from 'node:path';
import { cleanLine, parseLine } from './parser.js';

const POLL_MS = 700;
const KEEP_MESSAGES = 300;

export class Session {
  constructor({ bin, name, port, join, loss, root }) {
    this.key = randomBytes(16).toString('hex');
    this.dir = path.join(root, `p2p_${name}`);
    this.listeners = new Set();
    this.messages = [];
    this.seq = 0;
    this.known = new Set();
    this.queue = [];
    this.current = null;
    this.state = {
      name, port, loss, status: 'starting', id: null, address: null, peers: [], files: [],
      chunksOnDisk: 0, download: { state: 'idle' }, stats: null, transport: null,
    };
    this.draft = { peers: [], files: [] };

    const args = ['--name', name, '--port', String(port), '--dir', this.dir];
    if (join) args.push('--join', join);
    if (loss) args.push('--loss', String(loss));
    this.proc = spawn(bin, args, { cwd: root, stdio: ['pipe', 'pipe', 'pipe'] });

    let errText = '';
    this.ready = new Promise((resolve, reject) => {
      this.onReady = resolve;
      this.proc.on('error', reject);
      this.proc.on('exit', () => {
        if (this.state.status === 'starting') reject(new Error(errText.trim() || 'the peer did not start'));
      });
    });
    this.proc.stderr.on('data', (d) => (errText += d));
    this.proc.stdin.on('error', () => {});   // the peer may die while we write
    createInterface({ input: this.proc.stdout }).on('line', (l) => this.onLine(cleanLine(l)));
    this.exited = new Promise((resolve) => this.proc.on('close', resolve));
    this.proc.on('close', () => this.onClose());
  }

  onLine(line) {
    const online = line.match(/ is online on port (\d+), id (\d+)\./);
    if (online && this.state.status === 'starting') {
      this.state.status = 'online';
      this.state.id = online[2];
      this.poll();
      this.timer = setInterval(() => this.poll(), POLL_MS);
      this.onReady();
      return;
    }
    const e = parseLine(line, this.known);
    if (!e) return;
    switch (e.type) {
      case 'chat':
        this.add({ kind: e.private ? 'private' : 'chat', from: e.from, text: e.text, history: e.history });
        break;
      case 'notice': {
        const joined = e.text.match(/^(\S+) joined the group$/);
        if (joined) this.known.add(joined[1]);
        this.add({ kind: 'system', text: e.text });
        break;
      }
      case 'self':
        this.draft = { peers: [], files: [] };
        this.state.address = `${e.ip}:${e.port}`;
        break;
      case 'peer':
        this.known.add(e.name);
        this.draft.peers.push({ name: e.name, id: e.id, address: `${e.ip}:${e.port}` });
        break;
      case 'file':
        this.draft.files.push({ id: e.id, name: e.name, size: e.size, available: e.available, total: e.total });
        break;
      case 'counts':
        this.state.chunksOnDisk = e.chunksOnDisk;
        this.state.download = { state: 'idle' };
        break;
      case 'download': {
        const { type, ...d } = e;
        this.state.download = d;
        break;
      }
      case 'stats': {
        const { type, ...s } = e;
        this.state.stats = s;
        break;
      }
      case 'transport':
        this.state.transport = { sent: e.sent, resent: e.resent, delivered: e.delivered };
        this.finish();
        break;
      case 'refused':
        if (this.current) this.current.refused = e.text;
        break;
      default:
        if (this.current && /^(sharing|downloading) /.test(e.text)) break;
        if (e.text.startsWith('upload not finished') && this.quitting) this.quitting(e.text);
    }
  }

  add(message) {
    const full = { n: ++this.seq, at: Date.now(), ...message };
    this.messages.push(full);
    if (this.messages.length > KEEP_MESSAGES) this.messages.shift();
    this.emit('message', full);
  }

  emit(event, data) {
    for (const send of this.listeners) send(event, data);
  }

  poll() {
    if (this.current?.poll || this.queue.some((j) => j.poll)) return;
    this.enqueue({ text: 'list\nfiles\n', poll: true });
  }

  enqueue(job) {
    this.queue.push(job);
    this.next();
  }

  next() {
    if (this.current || !this.queue.length || this.state.status !== 'online') return;
    this.current = this.queue.shift();
    this.proc.stdin.write(`${this.current.text}status\n`);
  }

  finish() {
    const job = this.current;
    this.current = null;
    if (job?.poll) {
      this.state.peers = this.draft.peers;
      this.state.files = this.draft.files;
    }
    job?.done?.(job.refused);
    const json = JSON.stringify(this.state);
    if (json !== this.lastState) {
      this.lastState = json;
      this.emit('state', this.state);
    }
    this.next();
  }

  // resolves with null, or with the reason the peer gave for refusing
  command(text) {
    if (this.state.status !== 'online') return Promise.resolve('this peer is no longer running');
    return new Promise((resolve) => {
      this.enqueue({ text: `${text}\n`, done: (refused) => resolve(refused ?? null) });
      this.exited.then(() => resolve('this peer is no longer running'));
    });
  }

  // returns a warning instead of leaving while our own upload is unfinished
  async leave(force) {
    if (this.state.status !== 'online') return null;
    this.leaving = true;
    const warned = new Promise((resolve) => (this.quitting = resolve));
    this.proc.stdin.write(force ? 'quit\nquit\n' : 'quit\n');
    const warning = await Promise.race([warned, this.exited.then(() => null)]);
    this.quitting = null;
    if (warning) this.leaving = false;
    return warning;
  }

  crash() {
    if (this.state.status === 'online') this.crashed = true;
    this.proc.kill('SIGKILL');
  }

  onClose() {
    clearInterval(this.timer);
    if (this.state.status === 'starting') return;
    this.state.status = this.leaving ? 'left' : 'crashed';
    this.state.peers = [];
    this.current = null;
    this.queue = [];
    this.emit('state', this.state);
  }
}
