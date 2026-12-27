#pragma once

// SQUIROLL_FREEGUARD=1: hold freed heap blocks back, filled with a pattern, and
// report any block that is written to after it was freed, together with the code
// that freed it. Diagnostic only; nothing is hooked when unset.
namespace free_guard {
void install();
void scan(const char* phase);   // check every held block (sim thread, per phase)
}
