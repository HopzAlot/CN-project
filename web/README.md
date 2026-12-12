# p2p_share web

A React chat window for the C++ peer, plus an overview of the project.

    browser (React)  <-- HTTP on localhost -->  bridge (Node)  <-- stdin / stdout -->  peer (C++)  <-- UDP -->  other peers

A browser cannot send UDP, so a small local program (`bridge/`) runs the real `peer` for each
browser tab. The C++ code is unchanged.

## Run it

Needs Node 20.19 or newer (https://nodejs.org) and the C++ project built first.

From the repository root:

    cmake -S . -B build
    cmake --build build --config Release
    cd web
    npm install
    npm run build
    npm start

Open http://localhost:8080. Open more tabs to add more peers on the same computer.

The peer program is looked for in `build/`. If yours is elsewhere, set `PEER_BIN` to its path.

## Several computers

Each person runs `npm start` on their own computer and opens their own localhost page. The first
starts a group, the others type the address shown under "Your address" (for example
`192.168.1.5:5001`). Allow `peer` through the firewall if Windows asks.

## Demo, about five minutes

1. "Start here": crash a peer in the picture and watch its chunks move.
2. Open four tabs and go online as four peers. Chat, then send a private message.
3. Share a file in one tab, download it in another and save it.
4. Press "Crash this peer" in a third tab. After about 5 s the others drop it, the file stays
   fully available and can still be downloaded.
5. Add a peer with 20 % loss and send messages: they all arrive, and "Sent again" goes up.

Wait a few seconds after a peer joins before sharing a file.

## Develop and test

    npm start          the bridge, on port 8080 (WEB_PORT changes it)
    npm run dev        in a second terminal: the app with live reload
    npm test           parser tests, and five real peers through the bridge

The bridge reads what `app/main.cpp` prints (`bridge/parser.js`). If an output format changes
there, change the parser too.

## Limits

- Each tab starts a real peer. A closed tab's peer leaves after two minutes.
- The bridge only answers pages on the same computer.
- The pictures in the overview are explanations. The numbers in them come from `docs/report/`.
