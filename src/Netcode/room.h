#pragma once

#ifndef ROOM_H
#define ROOM_H 1

#include <stdint.h>
#include <string>
#include <vector>

// Host codes and the games list, over Weyvelength (deps/weyvelength).
//
// The host makes a room on the room server and gets a code; whoever enters it is
// introduced to the host and gets a direct link (libjuice, through a relay when
// two routers allow nothing else). The game knows nothing about it: every remote
// player has a UDP socket on 127.0.0.1 here, and the game connects to that as if
// the other player ran on this PC. So character select, rollback (net_tunnel) and
// viewers all use the game's own connection code.
//
// All calls are for the game thread and return at once. Each session runs on a
// thread of its own.
namespace room {

enum State {
    Off = 0,
    Connecting = 1,   // reaching the room server (again, after it went away)
    Open = 2,         // host: the code is valid. client: in the room, linking to the host
    Linked = 3,       // client: port() leads to the host
    Failed = 4,       // error() says why
};

struct Game {
    std::string code;
    std::string name;   // Shift-JIS, like all text in the game
    bool playing;
    bool viewers;       // the host allows viewers
};

// game_port: the UDP port the game listens on.
void host(const char* name, uint16_t game_port, bool listed, bool viewers);
void join(const char* name, const char* code);
void close();
void set_port(uint16_t game_port);
void set_playing();     // host: the match has started

State state();
std::string code();
const char* error();    // key of a text in network.nut: room_server, room_code, room_closed, room_link
uint16_t port();
bool playing();         // client: the host's match has started, so watch it
bool relayed();         // some player is reached through a relay server

// The games list: call every frame while it is on screen.
void browse();
void stop_browsing();
bool games(std::vector<Game>& out);   // false until the first answer
bool browse_failed();

}

#endif
