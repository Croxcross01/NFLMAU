// Play-by-play: the game writes a line of text for each play (sub_883E1080 short: "TD; J.Allen pass to S.Diggs for 23",
// sub_883E0260 long: "J. Allen pass to S. Diggs for 23 yards."), given the play number (r4) and a text buffer (r5).
// Arcade keeps no player stats of its own, so stats.cpp adds them up from these lines.
#include "kernel.h"
#include <string>

int g_statsHookLinked = 1;   // stats.cpp refers to this so the library member is linked
void StatsPlayText(int kind, uint32_t play, const std::string& text);

static std::string Text(uint8_t* base, uint32_t a) {
    std::string s;
    if (a < 0x10000 || a >= 0xE0000000u) return s;
    for (int i = 0; i < 160; i++) { char c = (char)base[a + i]; if (!c) break; s += (c >= 32 && c < 127) ? c : ' '; }
    return s;
}
extern "C" PPC_FUNC(__imp__sub_883E1080);
extern "C" PPC_FUNC(__imp__sub_883E0260);
PPC_FUNC(sub_883E1080) {
    uint32_t play = ctx.r4.u32, buf = ctx.r5.u32;
    __imp__sub_883E1080(ctx, base);
    StatsPlayText(1, play, Text(base, buf));
}
PPC_FUNC(sub_883E0260) {
    uint32_t play = ctx.r4.u32, buf = ctx.r5.u32;
    __imp__sub_883E0260(ctx, base);
    StatsPlayText(2, play, Text(base, buf));
}
