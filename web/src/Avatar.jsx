import { hue } from './api.js';

export default function Avatar({ name, color, size = 36, dark }) {
  return (
    <span className="avatar" aria-hidden="true" style={{ width: size, height: size, background: color || hue(name), fontSize: size * 0.44, ...(dark && { color: '#16242F' }) }}>
      {name.slice(0, 1).toUpperCase()}
    </span>
  );
}
