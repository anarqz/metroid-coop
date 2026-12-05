/* coop_impl.h - between the co-op plugin (coop_plugin.c: mods/coop/plugin/coop.dll, loaded by the game) and the
   co-op module (dread_coop.c: mods/coop/impl/dread_coop_impl.dll, hot-reloaded by the plugin). GPL-3.0-or-later.
   The plugin registers the hooks and UI with the game once and forwards every call to the current module's table. */
#ifndef COOP_IMPL_H
#define COOP_IMPL_H
#include <stdint.h>
#include "cpu.h"
#include "plugin/swr_plugin.h"

#define COOP_IMPL_VERSION 7

enum { GATE_PLAY = 0 /* main menu PLAY: opens SAMUS FILES */, GATE_SLOT = 1 /* a SAMUS FILES slot pressed */ };
typedef struct CoopImpl {
    uint32_t size, version;
    void (*unload)(void);                 /* before the module is replaced (hot reload) or the game closes */
    /* guest hooks (guest main thread) */
    void (*frame)(CPU* c);                /* once per logic frame, after CGame::Update */
    void (*shot)(CPU* c);                 /* beam shot creation F_88588E8, on entry */
    void (*missile)(CPU* c);              /* missile launch F_885430C, on entry */
    void (*spawn_test)(CPU* c);           /* spawn group tick, after its area test */
    void (*marker_draw)(CPU* c);          /* minimap marker, before its draws */
    void (*selficon)(CPU* c);             /* minimap: the local Samus icon */
    int (*replaying)(void);               /* 1 while a peer's missile is replayed on the puppet */
    int (*is_puppet)(uint64_t e);
    uint64_t (*target)(uint64_t e);       /* enemy target: the puppet when nearer, else 0 */
    uint64_t (*is_puppet_life)(uint64_t l);
    uint64_t (*ff_hit)(uint64_t cpu);     /* shot step: 1 = the shot hit the other player and ends */
    uint64_t (*marker_del)(uint64_t id);
    uint64_t (*marker_delall)(uint64_t cpu);
    uint64_t (*marker_hover)(uint64_t cpu);
    uint64_t (*label_text)(uint64_t cpu);  /* GUI label SetText F_91F1468(label, string*, force): 1 = done here */
    uint64_t (*ctext_text)(uint64_t cpu);  /* GUI text SetText F_8B8B8B0(text, string*): 1 = done here */
    uint64_t (*map_caption)(uint64_t cpu); /* map menu caption update F_8B45434(menu): the text at menu+1232 may be swapped */
    uint64_t (*trigger)(uint64_t cpu);     /* scenario trigger dispatcher F_8A63E80(comp, kind, entity): 1 = does not fire */
    /* host */
    int (*input)(SwrPad* pad);            /* each controller poll: 1 = the game sees no input */
    void (*tab)(const SwrUi* ui);         /* the ONLINE tab (render thread) */
    void (*hud)(const SwrUi* ui);         /* over the game (render thread) */
    int (*key)(int key);                  /* a key while the menu is closed (window thread): 1 = taken */
    /* (version 6) menu gates (guest main thread), which = GATE_*: 1 = the function returns at once (the press is ignored) */
    uint64_t (*gate)(uint64_t cpu, int which);
    /* (version 7) life ProcessDamage(life, CDamageInfo*) on entry, which = DMG_*: the module may change the damage */
    void (*damage)(uint64_t cpu, int which);
} CoopImpl;
enum { DMG_ENEMY = 0 /* CEnemyLife F_916017C */, DMG_PLAYER = 1 /* CPlayerLife F_916AF30, not a puppet's */ };

/* the module's one export */
typedef const CoopImpl* (*CoopImplGet)(const SwrPluginApi* api);
#endif
