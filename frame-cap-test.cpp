#include "frame_cap.h"

#include <cstdio>

int main() {
    struct Case { int hz; bool fg; int expected; };
    const Case cases[] = {
        {175, true, 83}, {174, true, 82}, {144, true, 69}, {120, true, 58}, {60, true, 30},
        {240, true, 112}, {360, true, 162}, {175, false, 0}, {0, true, 0}, {1, true, 0}, {59, true, 0}, {5000, true, 0},
    };
    for (const Case& c : cases) {
        const int got = ResolveAutoFrameCap(c.hz, c.fg, 30, 300);
        if (got != c.expected) {
            printf("frame cap: %d Hz fg=%d gave %d, expected %d\n", c.hz, c.fg, got, c.expected);
            return 1;
        }
        if (got > 30 && got * 2 >= c.hz) {
            printf("frame cap: %d Hz leaves no room\n", c.hz);
            return 1;
        }
    }
    puts("Frame-cap tests passed.");
    return 0;
}
