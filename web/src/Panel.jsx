import { useState } from 'react';
import Ring from './Ring.jsx';
import { post } from './api.js';

export default function Panel({ session, state, pulse }) {
  const [warning, setWarning] = useState('');
  const online = state.status === 'online';
  const t = state.transport;

  async function leave(force) {
    const { warning: w } = await post(`/api/sessions/${session}/leave`, { force }).catch(() => ({}));
    setWarning(w || '');
  }

  return (
    <aside className="panel" aria-label="Group information">
      <h2>Your group</h2>
      <Ring me={state.name} peers={online ? state.peers : []} pulse={pulse} />
      <dl>
        <dt>Your address</dt><dd>{state.address || 'finding it…'}</dd>
        <dt>Chunks you keep</dt><dd>{state.chunksOnDisk}</dd>
        <dt>Packets sent</dt><dd>{t?.sent ?? 0}</dd>
        <dt>Sent again</dt><dd>{t?.resent ?? 0}</dd>
        {state.stats && <><dt>Downloads moved to another peer</dt><dd>{state.stats.failovers}</dd></>}
        {state.loss > 0 && <><dt>Losing on purpose</dt><dd>{state.loss} %</dd></>}
      </dl>
      <a className="button" href="/#chat" target="_blank" rel="noopener">Add a peer in a new tab</a>
      {online && (
        <>
          <button type="button" className="quiet" onClick={() => leave(false)}>Leave the group</button>
          <button type="button" className="danger" onClick={() => post(`/api/sessions/${session}/crash`)}>Crash this peer</button>
          {warning && (
            <p className="error">{warning.replace(', type quit again to leave anyway', '')}
              <button type="button" className="quiet" onClick={() => leave(true)}>Leave anyway</button>
            </p>
          )}
        </>
      )}
    </aside>
  );
}
