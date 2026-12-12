// The project overview, written as conversations. Figures are from docs/report/.
import { Bars, Header, Layers, Sequence, Table } from './figures.jsx';
import Sim from './Sim.jsx';

export const TOPICS = [
  {
    id: 'start', title: 'Start here', about: 'What we built and why', speaker: 'p2p_share', color: '#4A6C8F',
    questions: [
      {
        q: 'What is p2p_share?', wide: true,
        a: <>
          <h1>A group chat with no server</h1>
          <p>Every person runs the same C++ program. The peers talk straight to each other over UDP, chat, and keep each other's files. Crash one below and see what happens to the pieces it held.</p>
          <Sim />
        </>,
      },
      {
        q: 'What did the project have to do?',
        a: <Table head={['Requirement', 'Handled by']} rows={[
          ['Find peers and keep track of members', 'Membership'], ['Group chat in order, no duplicates', 'Chat and transport'],
          ['Reliable transfer over UDP', 'Transport'], ['Files spread over the group', 'Storage'],
          ['A new peer gets its share', 'Membership and storage'], ['Download from several peers', 'Downloads'],
          ['Survive a peer failing', 'Downloads and membership'], ['Bonus: repair lost copies', 'Storage'], ['Bonus: private messages', 'Chat'],
        ]} />,
      },
      { q: 'How is the program organised?', a: <><p>In layers. Each one only uses the layers below it, so each could be built and tested alone.</p><Layers /></> },
      {
        q: 'Who built which part?',
        a: <Table head={['Member', 'Part']} rows={[
          ['Hamna Arshad', 'Membership and chat'], ['Muhammad Rehan Saqib', 'Reliable transport'],
          ['Afaq Khan', 'Distributed storage'], ['Syed Hamdan Hassan', 'Protocol, downloads, command line'],
        ]} />,
      },
    ],
  },
  {
    id: 'transport', title: 'Transport', about: 'Making UDP reliable', speaker: 'Transport', color: '#B0479A',
    questions: [
      { q: 'What does a packet look like?', a: <><p>A datagram carries one message: a small header and at most 1100 bytes of data.</p><Header /></> },
      {
        q: 'What happens when a packet is lost?',
        a: <>
          <p>I use selective repeat. Up to 16 packets per peer can be waiting for an acknowledgement. One that gets none within 200 ms is sent again. After 10 resends the peer counts as unreachable.</p>
          <p>Say packets 1, 2 and 3 go out and 2 is lost. The receiver acknowledges 1 and 3, holds 3 back, and hands over 2 then 3 once the resend of 2 arrives.</p>
        </>,
      },
      {
        q: 'How much does loss slow you down?',
        a: <>
          <Bars unit="KiB/s" rows={[['5 % lost', 104.3], ['10 % lost', 66.6], ['20 % lost', 36.2]]} caption="Speed while sending 1 MiB on one machine, mean of 5 runs. No run failed. Without loss it was 128542 KiB/s." />
        </>,
      },
      { q: 'Can a file transfer block the chat?', a: <p>No. Chat uses stream 0 and file data uses stream 1. Each has its own sequence numbers and window, so a lost file packet never holds up a message.</p> },
    ],
  },
  {
    id: 'membership', title: 'Membership and chat', about: 'Who is here', speaker: 'Membership', color: '#2F6FD0',
    questions: [
      {
        q: 'How does a new peer join?',
        a: <>
          <p>It only needs the address of one member.</p>
          <Sequence steps={[['New peer', 'sends JOIN to that member'], ['Member', 'replies WELCOME with the member list, then the file list'], ['New peer', 'sends JOIN to everyone else'], ['Everyone', 'sends a heartbeat every second'], ['Holders', 'send the new peer its share of chunks']]} />
        </>,
      },
      {
        q: 'How do you notice a crash?',
        a: <>
          <p>A member that is silent for 5 s is removed. If a message is waiting for it, the transport gives up sooner. Leaving with <code>quit</code> tells everyone at once.</p>
          <Bars unit="ms" rows={[['Crash, quiet group', 4345], ['Crash, while chatting', 2283], ['Normal quit', 54]]} caption="Median time until the other 3 peers drop the fourth, 20 runs, no loss." />
        </>,
      },
      {
        q: 'Do messages arrive if packets are lost?',
        a: <>
          <p>Yes, once each and in each sender's order. Loss shows up as delay, not as missing text.</p>
          <Table head={['Packets lost', 'Delivered', 'Median delay', 'Slowest']} rows={[['0 %', '1500 of 1500', '0.1 ms', '2.4 ms'], ['5 %', '1500 of 1500', '0.2 ms', '410 ms'], ['10 %', '1500 of 1500', '0.2 ms', '621 ms'], ['20 %', '1500 of 1500', '5.5 ms', '819 ms']]} />
        </>,
      },
    ],
  },
  {
    id: 'storage', title: 'Storage', about: 'Where files live', speaker: 'Storage', color: '#1F8A70',
    questions: [
      { q: 'Where does a shared file go?', a: <p>I cut it into 16 KB chunks and put each on 2 different peers, side by side in the sorted member list. With 3 or more peers, nobody holds the whole file. Every chunk has a CRC32 checksum, so a damaged copy is never served.</p> },
      { q: 'What if a holder crashes?', a: <p>The surviving holder of each affected chunk copies it to the least loaded peer, so there are 2 copies again. Two peers dying at the very same moment can still take both copies of some chunks.</p> },
      { q: 'How much does each peer store?', a: <Bars unit="KiB" rows={[['3 peers', 688], ['4 peers', 512], ['5 peers', 416], ['6 peers', 352], ['8 peers', 256]]} caption="Most loaded peer for a 1024 KiB file with 2 copies of each chunk." /> },
    ],
  },
  {
    id: 'downloads', title: 'Downloads', about: 'Many sources at once', speaker: 'Downloads', color: '#C4572B',
    questions: [
      { q: 'How do you download a file?', a: <p>I ask for up to 8 chunks at a time, at most 4 from one peer, always choosing the least busy holder. A damaged, refused or late chunk is asked from another holder. At the end the whole file's checksum is checked.</p> },
      { q: 'Do more sources help?', a: <Bars unit="MiB/s" rows={[['2 sources', 9.4], ['3 sources', 13.4], ['4 sources', 15.4], ['5 sources', 15.3]]} caption="16 MiB file, all peers on one machine. The gain stops at 4 because they share one processor." /> },
      { q: 'What if a source dies halfway?', a: <p>Its unanswered requests move to other holders and the download carries on. In our tests every file still arrived correct, and the failure cost about 2 extra seconds.</p> },
    ],
  },
  {
    id: 'limits', title: 'Tests and limits', about: 'What works, what does not', speaker: 'p2p_share', color: '#4A6C8F',
    questions: [
      { q: 'How was it tested?', a: <p>There are 23 test programs run by <code>ctest</code>. One starts four real peers with 5 % loss, adds a fifth later and kills a holder while that one downloads.</p> },
      {
        q: 'What went wrong along the way?',
        a: <Table head={['Problem', 'Fix']} rows={[
          ['The send window sent packets that had to be thrown away', 'Limit the range of sequence numbers'],
          ['Quitting during a share lost chunks', 'Warn first, and resume on sharing again'],
          ['A holder leaving mid-share left chunks uncopied', 'Send them to another peer'],
          ['The sharer saw chunks as stored too early', 'Count a copy once the holder confirms it'],
          ['Two peers could use one port', 'Refuse the second one'],
        ]} />,
      },
      { q: 'What can it not do yet?', a: <ul><li>Find peers by itself on a network. You give one address.</li><li>Encrypt or check who a peer is.</li><li>Survive two holders of a chunk failing at once.</li><li>Share files over 143 MB.</li><li>Adjust its 200 ms resend timer to the network.</li></ul> },
    ],
  },
];
