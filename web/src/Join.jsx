import { useEffect, useState } from 'react';
import { post } from './api.js';

export default function Join({ onJoined, ended }) {
  const [info, setInfo] = useState(null);
  const [name, setName] = useState('');
  const [join, setJoin] = useState(null);
  const [loss, setLoss] = useState(0);
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);

  useEffect(() => {
    const load = () => fetch('/api/info').then((r) => r.json()).then(setInfo).catch(() => setInfo({ offline: true }));
    load();
    const t = setInterval(load, 3000);
    return () => clearInterval(t);
  }, []);

  // until the user types, offer the group that is already running on this computer
  const address = join ?? info?.local?.[0]?.join ?? '';

  async function submit(e) {
    e.preventDefault();
    setBusy(true);
    setError('');
    try {
      const { key } = await post('/api/sessions', { name, join: address, loss });
      onJoined(key);
    } catch (err) {
      setError(err.message);
      setBusy(false);
    }
  }

  return (
    <div className="stream">
      <form className="join" onSubmit={submit}>
        <h1>{ended || 'Go online'}</h1>
        <p>This tab becomes one real peer on this computer. Open more tabs to add more peers.</p>
        {info?.offline && <p className="error">The bridge is not running. In the web folder run <code>npm start</code>.</p>}
        {info && info.built === false && <p className="error">The peer program is not built. Build the C++ project first.</p>}
        <label>Your name
          <input value={name} onChange={(e) => setName(e.target.value)} maxLength="20" pattern="[A-Za-z0-9_\-]+" required autoComplete="off" placeholder="hamna" />
        </label>
        <label>Address of someone in the group
          <input value={address} onChange={(e) => setJoin(e.target.value)} placeholder="Leave empty to start a new group" autoComplete="off" />
        </label>
        {info?.local?.length > 0 && <p className="hint">Running here: {info.local.map((l) => `${l.name} at ${l.join}`).join(', ')}</p>}
        <fieldset>
          <legend>Lose some packets on purpose, to see reliability at work</legend>
          {[0, 5, 20].map((v) => (
            <label key={v} className="pick"><input type="radio" name="loss" checked={loss === v} onChange={() => setLoss(v)} />{v ? `${v} %` : 'None'}</label>
          ))}
        </fieldset>
        {error && <p className="error" role="alert">{error}</p>}
        <button className="primary" disabled={busy}>{busy ? 'Joining…' : address ? 'Join the group' : 'Start a group'}</button>
      </form>
    </div>
  );
}
