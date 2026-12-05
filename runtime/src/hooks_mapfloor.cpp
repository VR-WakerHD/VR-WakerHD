// The GamePad dungeon map's floor list without its floor data (tools/recomp/hooks_mapfloor.txt 0267DCD0).
//
// The map window connects its list to the floors' data as it is set up (026593DC: the list's +0x4B8, with its floor,
// +0x4BC). The list's functions leave out what needs the data while it has none (0267D4D0, 0267D698, 0267D7E4, 0267DA4C,
// 0267E6F8, 0267E934), but its step to another floor (0267DCD0: +0x4BC changed from +0x4BD) does not: it starts the
// change (0267E56C, 0267E498), which reads the data. A player's game ended there (2026-11-27, a save slot loaded into the
// Tower of the Gods: a read of address 0xC in 0267E498). Here the step waits, as the rest of the list does: +0x4BD keeps
// the floor shown, so the change is made once the data is there. With the data nothing is different.
#include "runtime.h"
#include "guest_addr.h"

extern "C" void f_0267DCD0_orig(Cpu* c);

// the list's step to another floor(list)
extern "C" void hook_0267DCD0(Cpu* c) {
    const uint32_t list = c->r[3];
    if (ld32(list + 0x4B8)) return f_0267DCD0_orig(c);
    if (ld8(list + 0x4BC) == ld8(list + 0x4BD)) return;  // (the same floor: nothing to do, as in the game)
    static int lines = 0;
    static uint32_t last = 0;
    if (list != last && lines < 20) {
        last = list;
        ++lines;
        // (why it has none: the coordinator's inputs to 0268936C, by which the map's setup and update choose)
        const uint32_t ui = ld32(GD(0x101F8344)), m = ui ? ld32(ui + 0x218) : 0;
        LOG("[map] the dungeon map's floor list %08X has no floor data: floor %u waits (shown %u); map kind %d/%d, mode %d, "
            "flags %u %u %u", list, unsigned(ld8(list + 0x4BC)), unsigned(ld8(list + 0x4BD)), m ? int(ld32(m + 0x50)) : -1,
            m ? int(ld32(m + 0x54)) : -1, m ? int(ld32(m + 0x60)) : -1, m ? unsigned(ld8(m + 0x58)) : 0,
            m ? unsigned(ld8(m + 0x59)) : 0, m ? unsigned(ld8(m + 0x5A)) : 0);
    }
}
