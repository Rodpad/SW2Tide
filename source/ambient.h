// Ambient fullscreen visualisers: slow, trippy scenes that react to the music.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { AMBIENT_PLASMA, AMBIENT_WARP, AMBIENT_WAVE, AMBIENT_AURORA, AMBIENT_RIPPLES, AMBIENT_TERRAIN, AMBIENT_FIREFLIES, AMBIENT_JELLIES, AMBIENT_COMETS, AMBIENT_GOMMAGE, AMBIENT_COUNT };

// Draws one frame of a scene over the whole screen. tint is the cover's average colour;
// fresh is true on the first frame after the scene was picked.
void ambientDraw(int scene, bool playing, uint32_t tint, bool fresh, float dt);
