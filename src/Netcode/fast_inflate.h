#pragma once
#include <stdint.h>

// The game unpacks every texture, palette and sound with zlib 1.2.8 on the main
// thread; for a stage that is over 2,000 files and most of the loading pause.
// This replaces that one function with libdeflate, which gives the same bytes.
//
// SQUIROLL_INFLATE=old   the game's own code (to compare times)
// SQUIROLL_INFLATE=check run both on every call and log any difference
namespace fast_inflate {

void install();

struct Work { uint32_t calls, bytes; uint64_t ticks; };
Work take_work();   // since the last call, for late-frame logs

}
