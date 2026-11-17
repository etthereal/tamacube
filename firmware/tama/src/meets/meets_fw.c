/* The firmware builds the emulator knows: where each keeps what the core hooks into (see MeetsFw in meets_core.h).
 * Rows come from tools/findhooks.py, which finds the same code again in another build by matching it against the English v058. */
#include "meets_core.h"

static const MeetsFw TABLE[] = {
    /*  id          name                         fill_g      fill_pal    companion   comp_var    gate_main   gate_wait   gate_tick   fbptr       objt        pal_r       pal_g       pal_b       pal_lo      layout */
    {0xd1f95943u, "en v058 (magic)",      0xf8006132u, 0xf80061d8u, 0x2012e332u, 0xf800bdc8u, 0x201420c8u, 0x20157472u, 0x2018973cu, 0xf800be78u, 0xf800e3b8u, 0xf800ddb8u, 0xf800dfb8u, 0xf800e1b8u, 0xf800f784u, 0},
    {0x41c02d97u, "en v057 (fairy)",      0xf8006132u, 0xf80061d8u, 0x2012c922u, 0xf800bdc8u, 0x201406b8u, 0x20155a3eu, 0x20187cfcu, 0xf800be78u, 0xf800e3b8u, 0xf800ddb8u, 0xf800dfb8u, 0xf800e1b8u, 0xf800f784u, 0},
    {0x6fd0bf1au, "jp v030 (fairy)",      0xf800623eu, 0xf80062e4u, 0x2012ac92u, 0xf800bdc0u, 0x2013e9d8u, 0x2015370eu, 0x201893d8u, 0xf800be70u, 0xf800e3ecu, 0xf800ddecu, 0xf800dfecu, 0xf800e1ecu, 0xf800f7b8u, 0},
    {0xc317a6a2u, "jp v031 (magic)",      0xf800623eu, 0xf80062e4u, 0x2012c6a2u, 0xf800bdc0u, 0x201403e8u, 0x20155152u, 0x2018ae28u, 0xf800be70u, 0xf800e3ecu, 0xf800ddecu, 0xf800dfecu, 0xf800e1ecu, 0xf800f7b8u, 0},
    {0x11379985u, "jp v056 (sanrio)",     0xf80061cau, 0xf8006270u, 0x2012bfd6u, 0xf800bdc0u, 0x2013fad4u, 0x20154af6u, 0x20191560u, 0xf800be70u, 0xf800e3f0u, 0xf800ddf0u, 0xf800dff0u, 0xf800e1f0u, 0xf800f7bcu, 0},
    /* newer builds: the object table's fields sit 4 bytes lower, and the compositor is compiled differently */
    {0x75489f91u, "en v063 (wondergarden)", 0xf8006032u, 0xf80060d8u, 0x2012dfd6u, 0xf800bdc8u, 0x20141458u, 0x20156a06u, 0x2018ce38u, 0xf800be78u, 0xf800e3c0u, 0xf800ddc0u, 0xf800dfc0u, 0xf800e1c0u, 0xf800f78cu, 1},
    {0xc2f5b269u, "jp v047 (fantasy)",      0xf8006032u, 0xf80060d8u, 0x20132abeu, 0xf800bdc0u, 0x20146074u, 0x2015b5c6u, 0x201911bcu, 0xf800be70u, 0xf800e374u, 0xf800dd74u, 0xf800df74u, 0xf800e174u, 0xf800f740u, 1},
    {0xd50b7753u, "jp v055 (pastel)",       0xf8006032u, 0xf80060d8u, 0x20139e76u, 0xf800bdc0u, 0x2014d22cu, 0x20162342u, 0x20193a24u, 0xf800be70u, 0xf800e374u, 0xf800dd74u, 0xf800df74u, 0xf800e174u, 0xf800f740u, 1},
    {0xfd684092u, "jp v062 (sweets)",       0xf8006032u, 0xf80060d8u, 0x201306fau, 0xf800bdc0u, 0x20143ca0u, 0x20158ddeu, 0x201908f8u, 0xf800be70u, 0xf800e374u, 0xf800dd74u, 0xf800df74u, 0xf800e174u, 0xf800f740u, 1},
};

/* FNV-1a over the first megabyte of the flash image: code only (the Tamagotchi's save lives at the end), so it does not change while you play. */
static uint32_t fingerprint(const MeetsCore *c)
{
    uint32_t h = 2166136261u;
    for (int g = 0; g < 16; g++) {
        const uint8_t *p = c->rom[g];
        for (uint32_t i = 0; i < MEETS_GRAN_SIZE; i++) h = (h ^ (p ? p[i] : 0xFFu)) * 16777619u;
    }
    return h;
}

const MeetsFw *meets_fw_find(MeetsCore *c)
{
    const uint32_t id = fingerprint(c);
    for (unsigned i = 0; i < sizeof TABLE / sizeof TABLE[0]; i++) if (TABLE[i].id == id) return &TABLE[i];
    return NULL;
}
