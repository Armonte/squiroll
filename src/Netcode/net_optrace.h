#pragma once

// SQUIROLL_NET_TRACE=1: check the reference count of the game's socket token on
// every asynchronous receive. Diagnostic only; nothing is hooked when unset.
namespace net_optrace {
void install();
void dump();   // print the most recent operations (crash path, no allocation)
}
