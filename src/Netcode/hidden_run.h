#pragma once

// SQUIROLL_HIDDEN=1: automated runs that must not disturb whoever is using the
// PC. The window stays off every monitor and never takes focus, fullscreen is
// refused, sound is muted and Discord is left alone. Rendering still runs, so
// timing and rollback behave as in a normal match.
namespace hidden_run {
bool enabled();
void install();   // before the game creates its window
}
