import { hue } from './api.js';

export function around(i, n, cx, cy, r) {
  const a = -Math.PI / 2 + (2 * Math.PI * i) / n;
  return [cx + r * Math.cos(a), cy + r * Math.sin(a)];
}

// The live group: every peer linked to every other, nothing in the middle.
export default function Ring({ me, peers, pulse }) {
  const names = [me, ...peers.map((p) => p.name)];
  const at = names.map((_, i) => around(i, names.length, 130, 112, names.length > 1 ? 76 : 0));
  const from = pulse ? names.indexOf(pulse.from) : -1;
  const targets = from < 0 ? [] : pulse.to ? [names.indexOf(pulse.to)] : names.map((_, i) => i).filter((i) => i !== from);
  return (
    <svg className="ring" viewBox="0 0 260 224" role="img" aria-label={`Group of ${names.length}: ${names.join(', ')}`}>
      {at.map((a, i) => at.slice(i + 1).map((b, j) => <line key={`${i}-${j}`} x1={a[0]} y1={a[1]} x2={b[0]} y2={b[1]} />))}
      {targets.filter((t) => t >= 0).map((t) => (
        <circle key={`${pulse.n}-${t}`} className="packet" r="5" cx={at[from][0]} cy={at[from][1]}
          style={{ '--dx': `${at[t][0] - at[from][0]}px`, '--dy': `${at[t][1] - at[from][1]}px` }} />
      ))}
      {names.map((name, i) => (
        <g key={name + i} transform={`translate(${at[i][0]} ${at[i][1]})`}>
          <circle r="19" fill={hue(name)} />
          <text className="ring-letter" dy="5">{name.slice(0, 1).toUpperCase()}</text>
          <text className="ring-name" dy="34">{i === 0 ? `${name} (you)` : name}</text>
        </g>
      ))}
    </svg>
  );
}
