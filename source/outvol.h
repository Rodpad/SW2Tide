// The console's own volume, for the phone page (Luke, 18 Dec): only where it can be changed
// from here. Not the TV's (its remote does that), nor any output that refuses.
#pragma once
#include <stdbool.h>

// The volume now and its top value (0..max); false when this output's volume can't be set.
bool outvolGet(int *vol, int *max);
bool outvolSet(int vol);
