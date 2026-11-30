#pragma once

#include <algorithm>

// MaxFPS=-1: the cap for a frame-generated game on a variable-refresh screen.
// The output (twice the rendered rate) stays a little under the refresh rate,
// refresh - refresh^2 / 3600, so the screen can follow every frame. Returns 0
// (no cap) without frame generation, or for a refresh rate that cannot be right.
inline int ResolveAutoFrameCap(int refreshHz, bool frameGeneration, int minimum, int maximum) {
    if (!frameGeneration || refreshHz < 60 || refreshHz > 1000) {
        return 0;
    }
    const int output = refreshHz - (refreshHz * refreshHz + 3599) / 3600;
    return std::max(minimum, std::min(maximum, output / 2));
}
