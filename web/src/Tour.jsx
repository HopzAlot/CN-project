import { useEffect, useRef, useState } from 'react';
import Avatar from './Avatar.jsx';
import { TOPICS } from './topics.jsx';

// One topic of the overview: pick a question, get an answer, like in a chat.
export default function Tour({ topic, asked, onAsk, onNext, onChat }) {
  const end = useRef(null);
  const [fresh, setFresh] = useState(null);
  const left = topic.questions.map((_, i) => i).filter((i) => !asked.includes(i));
  const next = TOPICS[TOPICS.indexOf(topic) + 1];

  useEffect(() => { setFresh(null); }, [topic]);
  useEffect(() => {
    if (fresh !== null) end.current?.scrollIntoView({ behavior: 'smooth', block: 'start' });
  }, [fresh]);

  const ask = (ids) => { setFresh(ids[0]); onAsk(ids); };

  return (
    <>
      <div className="stream">
        {asked.map((i) => {
          const { q, a, wide } = topic.questions[i];
          return (
            <section key={`${topic.id}-${i}`} ref={fresh === i ? end : null} className="exchange">
              {!(topic.id === 'start' && i === 0) && <p className="bubble mine">{q}</p>}
              <div className={`answer ${wide ? 'wide' : ''}`}>
                <Avatar name={topic.speaker} color={topic.color} />
                <div className="bubble theirs">{a}</div>
              </div>
            </section>
          );
        })}
      </div>
      <div className="dock">
        {left.map((i) => <button type="button" key={i} className="chip" onClick={() => ask([i])}>{topic.questions[i].q}</button>)}
        {left.length > 1 && <button type="button" className="chip plain" onClick={() => ask(left)}>Answer all of these</button>}
        {!left.length && next && <button type="button" className="primary" onClick={() => onNext(next.id)}>Next: {next.title}</button>}
        {(!left.length || topic.id === 'start') && <button type="button" className="chip plain" onClick={onChat}>Try it in the live chat</button>}
      </div>
    </>
  );
}
