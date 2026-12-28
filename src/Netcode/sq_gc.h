#pragma once
#ifndef SQ_GC_H
#define SQ_GC_H 1

// Collects the scripts' unreachable objects between two matches.
//
// Loading a character makes new script classes with Actor2D.DerivedClass(), which
// adds a reference to each that the game never gives back. Every match so left 5.5 MB
// behind. The original has the whole process heap for that; sq_arena has 64 MB, and
// the eighth match in a row ended the game for both players and all viewers.
namespace sq_gc {
void install();           // after the th155 image is loaded; idempotent
void collect(void* vm);   // sim thread, no rollback session running
}

#endif
