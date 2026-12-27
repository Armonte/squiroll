#pragma once

#ifndef NET_TUNNEL_H
#define NET_TUNNEL_H 1

#include <stdint.h>
#include <stddef.h>

#include <winsock2.h>

struct GekkoNetAdapter;
struct GekkoNetAddress;

// Carries GekkoNet's traffic over the UDP connection th155 already has open to
// the opponent.
//
// Rollback used to open a second socket on fixed ports and talk to the
// configured peer_ip. That only works between two copies on one PC: online, the
// NAT mapping belongs to the game's own socket, so a second socket has no route
// in, and neither peer knows the other's external address for it.
//
// The game's receive loop runs on its own IOCP thread and keeps running while
// rollback owns the frame loop (its heartbeat depends on it), so reading the
// socket here directly would race it. Received packets are taken from
// packet_parser_hook instead, which sees every datagram first.
namespace net_tunnel {

// ---- UDP thread (packet_parser_hook) ----

// Records that a normal game packet arrived from the connected opponent.
// is_parent: it came from the peer we connected to (we are the client).
// Otherwise it came from child slot 0 (we are the host).
void note_peer(SOCKET sock, const sockaddr* addr, int addr_len, bool is_parent);

// Takes one PACKET_TYPE_ROLLBACK datagram. Anything that is malformed or not
// from the opponent of the open tunnel is dropped.
void receive(const sockaddr* from, int from_len, const uint8_t* data, size_t size);

// Set whenever receive() has taken a packet.
HANDLE arrival_event();

// Any thread: the game is closing this socket.
void socket_closed(SOCKET sock);

// ---- Game thread ----

// Binds the tunnel to the current opponent. false if there is no live
// connection for this side (local_idx 0 = host, 1 = client).
bool open(uint8_t local_idx);
void close();

GekkoNetAdapter* adapter();
// The address GekkoNet knows the opponent by. The real one stays in here.
GekkoNetAddress peer_address();

}

#endif
