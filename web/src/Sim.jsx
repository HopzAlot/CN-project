import { useState } from 'react';
import { around } from './Ring.jsx';

// A picture of the placement rules in src/storage: chunk i goes to two neighbours, a lost copy is
// made again by the survivor on the least loaded peer, and a joining peer takes its share.
const NAMES = ['Hamna', 'Rehan', 'Afaq', 'Hamdan', 'Guest'];
const COLORS = ['#2F6FD0', '#B0479A', '#1F8A70', '#C4572B', '#6B5BD2'];
const CHUNKS = 10;
const W = 560, H = 500, R = 172;
const POS = NAMES.map((_, i) => around(i, NAMES.length, W / 2, H / 2 + 6, R));

const start = () => ({
  alive: NAMES.map(() => true),
  holders: Array.from({ length: CHUNKS }, (_, i) => [i % NAMES.length, (i + 1) % NAMES.length]),
  moves: {},
  note: 'Each of the 10 chunks sits on 2 peers. Press a peer to crash it.',
  turn: 0,
});

function crash(s, dead) {
  const alive = s.alive.map((a, i) => a && !dead.includes(i));
  const holders = s.holders.map((h) => h.filter((p) => alive[p]));
  const load = NAMES.map((_, p) => holders.filter((h) => h.includes(p)).length);
  const moves = {};
  let copies = 0;
  holders.forEach((h, c) => {
    if (h.length !== 1) return;
    const free = NAMES.map((_, p) => p).filter((p) => alive[p] && !h.includes(p)).sort((a, b) => load[a] - load[b] || a - b);
    if (!free.length) return;
    const to = free[0];
    moves[`${c}-${to}`] = h[0];
    holders[c] = [...h, to];
    load[to] += 1;
    copies += 1;
  });
  const lost = holders.filter((h, c) => !h.length && s.holders[c].length).length;   // newly lost
  const who = dead.map((d) => NAMES[d]).join(' and ');
  const note = lost
    ? `${who} crashed at the same moment. Chunks with both copies there are lost: ${lost}.`
    : `${who} crashed. The survivors made ${copies} new copies and no chunk was lost.`;
  return { alive, holders, moves, note, turn: s.turn + 1 };
}

function join(s, p) {
  const alive = s.alive.map((a, i) => a || i === p);
  const order = NAMES.map((_, i) => i).filter((i) => alive[i]);
  const holders = s.holders.map((h) => [...h]);
  const moves = {};
  let got = 0;
  holders.forEach((h, c) => {
    const n = order.length;
    if (h.length && [order[c % n], order[(c + 1) % n]].includes(p)) {
      moves[`${c}-${p}`] = h[0];
      h.push(p);
      got += 1;
    }
  });
  return { alive, holders, moves, note: `${NAMES[p]} joined and was sent ${got} chunks. The old holders keep theirs.`, turn: s.turn + 1 };
}

function slot(p, k, n) {
  // chunk squares sit in rows of five under their peer
  const row = Math.floor(k / 5), inRow = Math.min(5, n - row * 5);
  return [POS[p][0] + (k % 5 - (inRow - 1) / 2) * 19, POS[p][1] + 46 + row * 19];
}

export default function Sim() {
  const [s, set] = useState(start);
  const held = NAMES.map((_, p) => s.holders.map((h, c) => (h.includes(p) ? c : -1)).filter((c) => c >= 0));
  const available = s.holders.filter((h) => h.length).length;
  const up = s.alive.filter(Boolean).length;
  const press = (p) => set(s.alive[p] ? (up > 1 ? crash(s, [p]) : s) : join(s, p));
  const pair = NAMES.map((_, p) => p).find((p) => s.alive[p] && s.alive[(p + 1) % 5]);

  return (
    <figure className="sim">
      <svg viewBox={`0 0 ${W} ${H + 40}`} role="group" aria-label="Simulation of chunk copies across five peers">
        {POS.map((a, i) => POS.slice(i + 1).map((b, j) => {
          const on = s.alive[i] && s.alive[i + j + 1];
          return <line key={`${i}-${j}`} className={on ? '' : 'off'} x1={a[0]} y1={a[1]} x2={b[0]} y2={b[1]} />;
        }))}
        <text className="sim-centre" x={W / 2} y={H / 2 + 2}>{available} of {CHUNKS}</text>
        <text className="sim-centre-note" x={W / 2} y={H / 2 + 24}>chunks available</text>
        {NAMES.map((name, p) => (
          <g key={name} className={`node ${s.alive[p] ? '' : 'dead'}`} role="button" tabIndex="0"
            aria-label={s.alive[p] ? `Crash ${name}` : `Let ${name} join again`}
            onClick={() => press(p)} onKeyDown={(e) => (e.key === 'Enter' || e.key === ' ') && (e.preventDefault(), press(p))}>
            <circle cx={POS[p][0]} cy={POS[p][1]} r="30" fill={COLORS[p]} />
            <text className="ring-letter" x={POS[p][0]} y={POS[p][1] + 7}>{s.alive[p] ? name[0] : '×'}</text>
            <text className="ring-name" x={POS[p][0]} y={POS[p][1] - 40}>{name}</text>
          </g>
        ))}
        {held.map((chunks, p) => chunks.map((c, k) => {
          const [x, y] = slot(p, k, chunks.length);
          const src = s.moves[`${c}-${p}`];
          const move = src === undefined ? undefined : { '--dx': `${POS[src][0] - x}px`, '--dy': `${POS[src][1] - y}px` };
          return (
            <g key={`${c}-${p}-${src === undefined ? 'still' : s.turn}`} className={move ? 'chunk moving' : 'chunk'} style={move}>
              <rect x={x - 8} y={y - 8} width="16" height="16" rx="3" />
              <text x={x} y={y + 4}>{c}</text>
            </g>
          );
        }))}
      </svg>
      <figcaption>
        <p aria-live="polite">{s.note}</p>
        <div className="row">
          <button type="button" className="quiet" disabled={up < 3} onClick={() => set(crash(s, [pair, (pair + 1) % 5]))}>Crash two neighbours at once</button>
          <button type="button" className="quiet" onClick={() => set(start())}>Start over</button>
          <span className="hint">This is a simulation. The live group is under Chat.</span>
        </div>
      </figcaption>
    </figure>
  );
}
