Host codes and the games list (src/Netcode/room.cpp) use the client half of
[Weyvelength](https://github.com/HeatXD/Weyvelength): a small room server that
introduces players to each other, and libjuice for the direct link between them.

Copied from https://github.com/Armonte/Weyvelength at 219ae78 (`Client/`,
`Shared/`), with libjuice 6d0356d. asio comes from `deps/GekkoNet`.

Changes made here are marked `[squiroll]`:
- A player link survives losing the connection to the room server, so a server
  restart does not end a match.
- Connecting to the room server gives up after 8 s.
- Player links use IPv4 only.
- A player asking for new links over and over is answered at most every 2 s.
- `weyve_set_wake`: the poll loop can sleep until a packet arrives.
