#pragma once

namespace sentinel::desktop {

/**
 * Make a crash end this process at once, with its reason on standard error at most. The helper is a
 * windowless child of the desktop app: a dialog would have no window to belong to, and while it
 * waited the app could not see that the helper has gone. It leaves child processes' settings alone.
 */
void endSilentlyOnCrash();

}  // namespace sentinel::desktop
