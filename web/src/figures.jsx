export function Bars({ rows, unit, caption }) {
  const max = Math.max(...rows.map((r) => r[1]));
  return (
    <figure className="bars">
      {rows.map(([label, value]) => (
        <div className="bar-row" key={label}>
          <span>{label}</span>
          <span className="bar"><i style={{ width: `${(value / max) * 100}%` }} /></span>
          <span className="num">{value} {unit}</span>
        </div>
      ))}
      <figcaption>{caption}</figcaption>
    </figure>
  );
}

export function Table({ head, rows }) {
  return (
    <div className="scroll">
      <table>
        <thead><tr>{head.map((h) => <th key={h}>{h}</th>)}</tr></thead>
        <tbody>{rows.map((r) => <tr key={r.join()}>{r.map((c, i) => <td key={i}>{c}</td>)}</tr>)}</tbody>
      </table>
    </div>
  );
}

export function Layers() {
  return (
    <div className="layers">
      <div>Command line and node</div>
      <div className="split"><span>Chat</span><span>Membership</span><span>Storage</span><span>Downloads</span></div>
      <div className="hot">Reliable transport</div>
      <div>Protocol</div>
      <div>Sockets and CRC32</div>
      <p>UDP, one socket per peer</p>
    </div>
  );
}

export function Header() {
  const fields = [['version', 1], ['type', 1], ['stream', 1], ['flags', 1], ['sender id', 4], ['sequence', 4], ['length', 2]];
  return (
    <figure>
      <div className="bytes">{fields.map(([name, n]) => <span key={name} style={{ flexGrow: n + 1 }}><b>{n}</b>{name}</span>)}</div>
      <figcaption>The 14 byte header in front of every datagram. Numbers are sizes in bytes.</figcaption>
    </figure>
  );
}

export function Sequence({ steps }) {
  return <ol className="sequence">{steps.map(([who, what]) => <li key={what}><b>{who}</b> {what}</li>)}</ol>;
}
