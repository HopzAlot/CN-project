// Turns the lines printed by the C++ peer into events. The formats are those of app/main.cpp
// and PeerNode's notices, so a change there needs a change here.

const PROMPTS = /^(?:> )+/;
const CHAT = /^(\S+?)( \(private\))?: (.*)$/;
const HISTORY = /^\[history\] (\S+?): (.*)$/;
const SELF = /^you: (\S+)\s+id (\d+)\s+(\S+):(\d+)$/;
const PEER = /^(\S+)\s+id (\d+)\s+(\S+):(\d+)$/;
const FILE = /^(\d+)\s+(.+?)\s+(\d+(?:\.\d)? (?:B|KB|MB))\s+(\d+)\/(\d+) chunks available$/;
const COUNTS = /^peers (\d+), files (\d+), chunks on disk (\d+)$/;
const STATS = /^download stats: (\d+) requests, (\d+) timeouts, (\d+) errors, (\d+) failovers$/;
const TRANSPORT = /^transport: (\d+) datagrams sent, (\d+) retransmissions, (\d+) delivered$/;
const REPLY = /^(not sent|not shared|not started): (.*)$/;

export function cleanLine(raw) {
  return raw.replace(/\r$/, '').replace(PROMPTS, '');
}

function download(line) {
  let m;
  if ((m = line.match(/^download: (.+), (\d+) of (\d+) chunks$/)))
    return { state: 'running', name: m[1], done: +m[2], total: +m[3] };
  if ((m = line.match(/^download: (.+), all chunks received, checking the file$/)))
    return { state: 'checking', name: m[1] };
  if ((m = line.match(/^last download: (.+) done$/))) return { state: 'done', name: m[1] };
  if ((m = line.match(/^last download: (.+?) failed: (.*)$/))) return { state: 'failed', name: m[1], reason: m[2] };
  if (line === 'no download yet') return { state: 'idle' };
  return null;
}

// known: Set of member names, so that only a real member's line is read as chat
export function parseLine(line, known) {
  let m;
  if (line === '' || line === '>') return null;
  if ((m = line.match(/^\* (.*)$/))) return { type: 'notice', text: m[1] };
  // the sender of an earlier message may have left, so it need not be a known member
  if ((m = line.match(HISTORY))) return { type: 'chat', from: m[1], private: false, text: m[2], history: true };
  if ((m = line.match(CHAT)) && known.has(m[1])) return { type: 'chat', from: m[1], private: !!m[2], text: m[3] };
  if ((m = line.match(SELF))) return { type: 'self', name: m[1], id: m[2], ip: m[3], port: +m[4] };
  if ((m = line.match(PEER))) return { type: 'peer', name: m[1], id: m[2], ip: m[3], port: +m[4] };
  if ((m = line.match(FILE)))
    return { type: 'file', id: m[1], name: m[2], size: m[3], available: +m[4], total: +m[5] };
  if ((m = line.match(COUNTS))) return { type: 'counts', chunksOnDisk: +m[3] };
  if ((m = line.match(STATS)))
    return { type: 'stats', requests: +m[1], timeouts: +m[2], errors: +m[3], failovers: +m[4] };
  if ((m = line.match(TRANSPORT))) return { type: 'transport', sent: +m[1], resent: +m[2], delivered: +m[3] };
  const d = download(line);
  if (d) return { type: 'download', ...d };
  if ((m = line.match(REPLY))) return { type: 'refused', text: m[2] };
  if (line === 'nobody else is online' || line === 'no files shared yet' || /^name .+, id \d+, port \d+$/.test(line))
    return null;
  return { type: 'log', text: line };
}
