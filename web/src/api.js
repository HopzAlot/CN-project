import { useCallback, useEffect, useState } from 'react';

export async function post(url, body, raw) {
  const res = await fetch(url, { method: 'POST', headers: { 'x-p2p': '1' }, body: raw ?? JSON.stringify(body ?? {}) })
    .catch(() => null);
  if (!res) throw new Error('The bridge is not running. Start it with: npm start');
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error(data.error || `request failed (${res.status})`);
  return data;
}

function saved() {
  try { return sessionStorage.getItem('p2p-key'); } catch { return null; }
}
function save(key) {
  try { key ? sessionStorage.setItem('p2p-key', key) : sessionStorage.removeItem('p2p-key'); } catch { /* private mode */ }
}

// The peer that belongs to this browser tab, kept up to date over server-sent events.
export function useSession() {
  const [key, setKey] = useState(saved);
  const [state, setState] = useState(null);
  const [messages, setMessages] = useState([]);
  const [link, setLink] = useState(true);

  const use = useCallback((next) => {
    save(next);
    setKey(next);
    setState(null);
    setMessages([]);
  }, []);

  useEffect(() => {
    if (!key) return undefined;
    const source = new EventSource(`/api/sessions/${key}/events`);
    source.addEventListener('history', (e) => { setLink(true); setMessages(JSON.parse(e.data)); });
    source.addEventListener('state', (e) => setState(JSON.parse(e.data)));
    source.addEventListener('message', (e) => {
      const m = JSON.parse(e.data);
      setMessages((all) => (all.some((x) => x.n === m.n) ? all : [...all, m]));
    });
    let gone = false;
    source.onerror = () => {
      setLink(false);
      // Reloading the page also raises this, so forget the peer only if the bridge says it is gone
      if (source.readyState !== EventSource.CLOSED) return;
      fetch(`/api/sessions/${key}`).then((r) => { if (r.status === 404 && !gone) use(null); }).catch(() => {});
    };
    return () => { gone = true; source.close(); };
  }, [key, use]);

  return { key, state, messages, link, use };
}

export const HUES = ['#2F6FD0', '#B0479A', '#1F8A70', '#C4572B', '#6B5BD2', '#8A6D1D'];
const TEAM = { hamna: '#2F6FD0', rehan: '#B0479A', afaq: '#1F8A70', hamdan: '#C4572B' };
export function hue(name) {
  const fixed = TEAM[name.toLowerCase()];
  if (fixed) return fixed;
  let h = 0;
  for (const c of name) h = (h * 31 + c.charCodeAt(0)) >>> 0;
  return HUES[h % HUES.length];
}
