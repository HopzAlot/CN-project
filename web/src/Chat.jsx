import { useEffect, useRef, useState } from 'react';
import Avatar from './Avatar.jsx';
import FileCard from './FileCard.jsx';
import { hue, post } from './api.js';

const time = (at) => new Date(at).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });

export function inChat(m, to) {
  if (!to) return m.kind === 'chat' || m.kind === 'system' || (m.kind === 'mine' && !m.to);
  return (m.kind === 'private' && m.from === to) || (m.kind === 'mine' && m.to === to);
}

export default function Chat({ session, state, messages, to, onAgain }) {
  const [text, setText] = useState('');
  const [error, setError] = useState('');
  const [sharing, setSharing] = useState('');
  const bottom = useRef(null);
  const picker = useRef(null);
  const peer = state.peers.find((p) => p.name === to);
  const online = state.status === 'online' && (!to || peer);
  const shown = messages.filter((m) => inChat(m, to));
  const files = to || state.status !== 'online' ? [] : state.files;

  useEffect(() => { bottom.current?.scrollIntoView({ block: 'end' }); }, [shown.length, files.length, to]);
  useEffect(() => { setError(''); }, [to]);

  async function send(e) {
    e.preventDefault();
    if (!text.trim()) return;
    const draft = text;
    setText('');
    setError('');
    try {
      await post(`/api/sessions/${session}/chat`, { text: draft, to: peer?.id });
    } catch (err) {
      setText(draft);
      setError(`Not sent: ${err.message}`);
    }
  }

  async function share(e) {
    const file = e.target.files[0];
    e.target.value = '';
    if (!file) return;
    setError('');
    setSharing(file.name);
    try {
      await post(`/api/sessions/${session}/upload?name=${encodeURIComponent(file.name)}`, null, file);
    } catch (err) {
      setError(`Not shared: ${err.message}`);
    }
    setSharing('');
  }

  return (
    <>
      <div className="stream" aria-live="polite">
        {!shown.length && !files.length && (
          <p className="empty">{to ? `Only you and ${to} see messages here.` : state.peers.length ? 'Say salam to the group, or share a file.' : 'You are the only one here. Open another tab to add a peer.'}</p>
        )}
        {shown.map((m) => {
          if (m.kind === 'system') return <p key={m.n} className="system">{m.text}</p>;
          if (m.kind === 'mine') return <p key={m.n} className="bubble mine">{m.text}<time>{time(m.at)}</time></p>;
          return (
            <div key={m.n} className="answer">
              <Avatar name={m.from} />
              <div className="bubble theirs"><b style={{ color: hue(m.from) }}>{m.from}</b>{m.text}<time>{m.history ? 'earlier' : time(m.at)}</time></div>
            </div>
          );
        })}
        {files.length > 0 && (
          <div className="shared">
            <h2>Shared with the group</h2>
            {files.map((f) => <FileCard key={f.id} file={f} session={session} state={state} onError={setError} />)}
          </div>
        )}
        <div ref={bottom} />
      </div>
      <div className="dock column">
        {sharing && <p className="hint">Sharing {sharing}…</p>}
        {error && <p className="error" role="alert">{error}</p>}
        {state.status !== 'online' ? (
          <div className="row">
            <span>{state.status === 'crashed' ? 'This peer crashed without saying goodbye.' : 'This peer left the group.'}</span>
            <button type="button" className="primary" onClick={onAgain}>Go online again</button>
          </div>
        ) : (
          <form className="composer" onSubmit={send}>
            {!to && <button type="button" className="quiet" disabled={!!sharing} onClick={() => picker.current.click()}>Share a file</button>}
            <input type="file" ref={picker} onChange={share} hidden />
            <input value={text} onChange={(e) => setText(e.target.value)} disabled={!online} aria-label="Message"
              placeholder={to ? (peer ? `Private message to ${to}` : `${to} has left`) : 'Message the group'} autoComplete="off" />
            <button className="primary" disabled={!online}>Send</button>
          </form>
        )}
      </div>
    </>
  );
}
