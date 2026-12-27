#pragma once
#include <stdint.h>

// Every texture, sound and script the game loads opens the 1 GB th155.pak again
// and reads at least 64 KB: over 2,000 times for one stage, a third of the
// loading pause. Here the pak files stay open and are read in larger blocks;
// what the game gets back is the same.
//
// SQUIROLL_PAK=old   the game's own file calls (to compare times)
// SQUIROLL_PAK=check read both ways and log any difference
namespace pak_files {

void install();

}
