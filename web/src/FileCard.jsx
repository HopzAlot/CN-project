import { post } from './api.js';

export default function FileCard({ file, session, state, onError }) {
  const d = state.download;
  const mine = d && d.name === file.name ? d : null;
  const busy = d && (d.state === 'running' || d.state === 'checking');
  const online = state.status === 'online';
  const whole = file.available === file.total;
  const get = () => post(`/api/sessions/${session}/download`, { id: file.id }).catch((e) => onError(e.message));
  return (
    <div className="file">
      <span className="file-name">{file.name}</span>
      <span className="hint">{file.size}, {file.available} of {file.total} chunks have a copy</span>
      <span className={`bar ${whole ? 'ok' : 'warn'}`}><i style={{ width: `${(file.available / file.total) * 100}%` }} /></span>
      {mine?.state === 'running' && <span className="hint">Downloading {mine.done} of {mine.total} chunks</span>}
      {mine?.state === 'running' && <span className="bar"><i style={{ width: `${(mine.done / mine.total) * 100}%` }} /></span>}
      {mine?.state === 'checking' && <span className="hint">Checking the file…</span>}
      {mine?.state === 'failed' && <span className="error">Download failed: {mine.reason}</span>}
      {mine?.state === 'done'
        ? <a className="button" href={`/api/sessions/${session}/downloads/${encodeURIComponent(file.name)}`} download>Save the downloaded file</a>
        : <button type="button" className="quiet" disabled={!online || busy} onClick={get}>Download</button>}
    </div>
  );
}
