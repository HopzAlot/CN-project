import { useEffect, useRef, useState } from 'react';
import Avatar from './Avatar.jsx';
import Chat, { inChat } from './Chat.jsx';
import Join from './Join.jsx';
import Panel from './Panel.jsx';
import Tour from './Tour.jsx';
import { useSession } from './api.js';
import { TOPICS } from './topics.jsx';

const read = () => window.location.hash.slice(1) || 'start';

export default function App() {
  const [page, setPage] = useState(read);      // a topic id, 'chat' or 'chat:<peer>'
  const [asked, setAsked] = useState(() => Object.fromEntries(TOPICS.map((t) => [t.id, [0]])));
  const [menu, setMenu] = useState(false);
  const [info, setInfo] = useState(false);
  const [seen, setSeen] = useState({});
  const { key, state, messages, link, use } = useSession();
  const stage = useRef(null);

  useEffect(() => {
    const onHash = () => setPage(read());
    window.addEventListener('hashchange', onHash);
    return () => window.removeEventListener('hashchange', onHash);
  }, []);
  useEffect(() => {
    setMenu(false);
    setInfo(false);
    stage.current?.querySelector('.stream')?.scrollTo(0, 0);
  }, [page]);

  const go = (p) => { window.location.hash = p; };
  const live = page === 'chat' || page.startsWith('chat:');
  const to = page.startsWith('chat:') ? page.slice(5) : null;
  const topic = live ? null : TOPICS.find((t) => t.id === page) || TOPICS[0];
  const joined = key && state && state.status !== 'starting';

  // names we can talk to: members now, plus anyone we have a private conversation with
  const people = joined
    ? [...new Set([...state.peers.map((p) => p.name), ...messages.filter((m) => m.kind === 'private').map((m) => m.from)])]
    : [];
  const last = messages.at(-1);
  const pulse = last && (last.kind === 'chat' || last.kind === 'private' || last.kind === 'mine') && Date.now() - last.at < 1500
    ? { n: last.n, from: last.from, to: last.kind === 'private' ? state?.name : last.to }
    : null;

  const unread = (name) => messages.filter((m) => m.n > (seen[name || ''] || 0) && m.kind !== 'mine' && m.kind !== 'system' && inChat(m, name)).length;
  useEffect(() => {
    if (live && last) setSeen((s) => ({ ...s, [to || '']: last.n }));
  }, [live, to, last?.n]);
  useEffect(() => { setSeen({}); }, [key]);

  const title = live ? (to || 'Group chat') : topic.title;
  const subtitle = live
    ? (joined ? (state.status !== 'online' ? 'Offline' : to ? 'Private' : `${state.peers.length + 1} online`) : 'Real peers on this computer')
    : topic.about;

  function Item({ id, label, note, name, color, count, dark }) {
    return (
      <button type="button" className={`item ${page === id ? 'on' : ''}`} aria-current={page === id ? 'page' : undefined} onClick={() => go(id)}>
        <Avatar name={name || label} color={color} dark={dark} />
        <span className="item-text"><b>{label}</b><small>{note}</small></span>
        {count > 0 && <span className="count">{count}</span>}
      </button>
    );
  }

  return (
    <div className={`app ${live && joined ? 'with-panel' : ''}`}>
      <nav className={`rail ${menu ? 'open' : ''}`} aria-label="Conversations">
        <p className="brand">p2p_share</p>
        <h2>Live</h2>
        {Item({ id: 'chat', label: 'Group chat', note: joined ? (state.status === 'online' ? `you are ${state.name}` : 'offline') : 'go online', name: '#', color: '#F2B705', dark: true, count: unread(null) })}
        {people.map((n) => <div key={n}>{Item({ id: `chat:${n}`, label: n, note: state.peers.some((p) => p.name === n) ? 'private chat' : 'offline', count: unread(n) })}</div>)}
        <h2>The project</h2>
        {TOPICS.map((t) => <div key={t.id}>{Item({ id: t.id, label: t.title, note: t.about, color: t.color })}</div>)}
      </nav>
      {menu && <button type="button" className="shade" aria-label="Close menu" onClick={() => setMenu(false)} />}

      <main ref={stage}>
        <header>
          <button type="button" className="quiet menu" onClick={() => setMenu(true)}>Chats</button>
          <div>
            <p className="title">{title}</p>
            <p className="hint">{subtitle}</p>
          </div>
          {live && joined && <button type="button" className="quiet info" aria-expanded={info} onClick={() => setInfo(!info)}>{info ? 'Back to chat' : 'Group info'}</button>}
        </header>
        {!link && <p className="error banner">Lost the bridge. Check that npm start is still running.</p>}
        {!live && (
          <Tour topic={topic} asked={asked[topic.id]} onNext={go} onChat={() => go('chat')}
            onAsk={(ids) => setAsked((a) => ({ ...a, [topic.id]: [...a[topic.id], ...ids] }))} />
        )}
        {live && !key && <Join onJoined={use} />}
        {live && key && !joined && <p className="empty">Connecting…</p>}
        {live && joined && <Chat session={key} state={state} messages={messages} to={to} onAgain={() => { use(null); go('chat'); }} />}
      </main>

      {live && joined && <div className={`side ${info ? 'open' : ''}`}><Panel session={key} state={state} pulse={pulse} /></div>}
    </div>
  );
}
