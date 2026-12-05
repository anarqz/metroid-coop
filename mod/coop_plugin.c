/* coop.dll / coop.so: the MetroidCoop plugin (runtime plugin API, swr_plugin.h). GPL-3.0-or-later.
   Installed as <game>_data/mods/coop/plugin/coop.dll beside mod.json (the hook points). It registers the hooks, the
   ONLINE menu tab, the HUD and an input filter once, and forwards each call to the co-op module
   mods/coop/impl/dread_coop_impl.dll (coop_impl.h). The module is loaded from a copy and loaded again when the file
   changes, so it can be rebuilt while the games run (hot reload, checked twice a second on the guest frame).

   Threads: guest hooks on guest threads, UI on the render thread, input on the main thread. A reader/writer lock keeps
   the module loaded while any of them is inside it; the reload takes it exclusively. */
#include "plat.h"   /* Windows or Linux */
#include <stdio.h>
#include <string.h>
#include "coop_impl.h"

static const SwrPluginApi* A;
static SRWLOCK g_lk = SRWLOCK_INIT;
static void* g_mod; static const CoopImpl* I;
static FILETIME g_stamp; static int g_n;
static __thread int t_depth;   /* hooks nest (the module calls guest code): reload only from the outermost */

static uint64_t rd64(uint64_t a) { return (a >= 0x1000ull && a < 0x2000000000ull) ? *(uint64_t*)(A->guest_mem + a) : 0; }
static void impl_path(char* out, size_t n, const char* file) { snprintf(out, n, "%simpl/%s", A->mod_dir, file); }

static void unload_impl(void) {   /* caller holds g_lk exclusively */
    if (I && I->unload) I->unload();
    I = 0;
    if (g_mod) plat_dlclose(g_mod);
    g_mod = 0;
}
static void reload_check(void) {
    char src[MAX_PATH], dst[MAX_PATH];
    impl_path(src, sizeof src, "dread_coop_impl" PLAT_LIB);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(src, GetFileExInfoStandard, &fa) || !CompareFileTime(&fa.ftLastWriteTime, &g_stamp)) return;
    AcquireSRWLockExclusive(&g_lk);
    unload_impl();
    char nm[32]; snprintf(nm, sizeof nm, "live%d" PLAT_LIB, g_n++ & 1);
    impl_path(dst, sizeof dst, nm);
    if (CopyFileA(src, dst, FALSE)) {
        g_mod = plat_dlopen(dst);
        CoopImplGet get = g_mod ? (CoopImplGet)plat_dlsym(g_mod, "coop_impl_get") : 0;
        const CoopImpl* t = get ? get(A) : 0;
        if (t && t->version == COOP_IMPL_VERSION && t->size >= sizeof(CoopImpl)) { I = t; A->log("module loaded (%s)", g_n > 1 ? "reloaded" : "first load"); }
        else { A->log("module %s: not a matching dread_coop_impl" PLAT_LIB, g_mod ? "rejected" : "could not be loaded"); if (g_mod) plat_dlclose(g_mod); g_mod = 0; }
        g_stamp = fa.ftLastWriteTime;
    }
    ReleaseSRWLockExclusive(&g_lk);
}

#define ENTER AcquireSRWLockShared(&g_lk); t_depth++
#define LEAVE t_depth--; ReleaseSRWLockShared(&g_lk)

/* ---- guest hooks (mod.json) ---- */
static int h_frame(CPU* c) {
    static unsigned tick;
    if (t_depth == 0 && (tick++ % 30 == 0 || !I)) reload_check();
    ENTER; if (I) I->frame(c); LEAVE;
    return SWR_HOOK_CONTINUE;
}
#define CALL_HOOK(name, field) static int name(CPU* c) { ENTER; if (I) I->field(c); LEAVE; return SWR_HOOK_CONTINUE; }
CALL_HOOK(h_shot, shot)
CALL_HOOK(h_missile, missile)
CALL_HOOK(h_spawn, spawn_test)
CALL_HOOK(h_mkdraw, marker_draw)
CALL_HOOK(h_selficon, selficon)

static int is_puppet(uint64_t e) { int r; ENTER; r = I && e ? I->is_puppet(e) : 0; LEAVE; return r; }
/* camera events and scenario triggers do not act for the puppet (it replays the other player's animations) */
static int h_skip_x1(CPU* c) { return is_puppet(rd64(c->x[1])) ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
/* scenario triggers: not for the puppet, nor ones another player already set off (the module decides) */
static int h_trigger(CPU* c) { uint64_t r; ENTER; r = I ? I->trigger((uint64_t)(uintptr_t)c) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }

static int h_target(CPU* c) {   /* enemy target getter: the nearer of the local player and the puppet */
    uint64_t r; ENTER; r = I ? I->target(c->x[0]) : 0; LEAVE;
    if (!r) return SWR_HOOK_CONTINUE;
    c->x[0] = r; return SWR_HOOK_RETURN;
}
static int h_ffhit(CPU* c) {    /* shot step: a local shot crossing the other player ends there */
    uint64_t r; ENTER; r = I ? I->ff_hit((uint64_t)(uintptr_t)c) : 0; LEAVE;
    if (!r) return SWR_HOOK_CONTINUE;
    c->x[0] = 1; return SWR_HOOK_RETURN;
}
static int puppet_life(CPU* c) { uint64_t r; ENTER; r = I && c->x[0] ? I->is_puppet_life(c->x[0]) : 0; LEAVE; return r != 0; }
static void damage(CPU* c, int which) { ENTER; if (I) I->damage((uint64_t)(uintptr_t)c, which); LEAVE; }
static int h_puplife(CPU* c) {   /* player ProcessDamage: a puppet takes none; the local player's may be scaled */
    if (!puppet_life(c)) { damage(c, DMG_PLAYER); return SWR_HOOK_CONTINUE; }
    c->x[0] = 6; return SWR_HOOK_RETURN;
}
static int h_enemydmg(CPU* c) { damage(c, DMG_ENEMY); return SWR_HOOK_CONTINUE; }   /* enemy ProcessDamage */
static int h_pupkill(CPU* c) { return puppet_life(c) ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }                         /* Kill */
static int h_mkdel(CPU* c) { uint64_t r; ENTER; r = I ? I->marker_del(c->x[1]) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
static int h_mkdelall(CPU* c) { uint64_t r; ENTER; r = I ? I->marker_delall((uint64_t)(uintptr_t)c) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
static int h_ctext(CPU* c) { uint64_t r; ENTER; r = I ? I->ctext_text((uint64_t)(uintptr_t)c) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
static int h_caption(CPU* c) { ENTER; if (I) I->map_caption((uint64_t)(uintptr_t)c); LEAVE; return SWR_HOOK_CONTINUE; }
static int h_label(CPU* c) { uint64_t r; ENTER; r = I ? I->label_text((uint64_t)(uintptr_t)c) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
/* main menu: while joined to a host, PLAY and the save slots open the join screen instead (the module decides) */
static int gate(CPU* c, int which) { uint64_t r; ENTER; r = I ? I->gate((uint64_t)(uintptr_t)c, which) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
static int h_play(CPU* c) { return gate(c, GATE_PLAY); }
static int h_slot(CPU* c) { return gate(c, GATE_SLOT); }
static int h_mkhover(CPU* c) { uint64_t r; ENTER; r = I ? I->marker_hover((uint64_t)(uintptr_t)c) : 0; LEAVE; return r ? SWR_HOOK_RETURN : SWR_HOOK_CONTINUE; }
/* missile Fire F_8853C4C: while a peer's missile is replayed, CanFire counts as true and no ammo is used */
static int replaying(void) { int r; ENTER; r = I ? I->replaying() : 0; LEAVE; return r; }
static int h_canfire(CPU* c) { if (!replaying()) return SWR_HOOK_CONTINUE; c->x[0] = 1; return SWR_HOOK_SKIP; }
static int h_ammo(CPU* c) { (void)c; return replaying() ? SWR_HOOK_SKIP : SWR_HOOK_CONTINUE; }

/* ---- host ---- */
static int on_input(SwrPad* p, void* u) { (void)u; int r; ENTER; r = I ? I->input(p) : 0; LEAVE; return r; }
static void tab(const SwrUi* ui, void* u) {
    (void)u; ENTER;
    if (I) I->tab(ui);
    else { ui->section("ONLINE CO-OP"); ui->warn_text("The co-op module (mods/coop/impl/dread_coop_impl" PLAT_LIB ") is not loaded yet: it loads with the first game frame."); }
    LEAVE;
}
static void hud(const SwrUi* ui, void* u) { (void)u; ENTER; if (I) I->hud(ui); LEAVE; }
static int on_key(int k, void* u) { (void)u; int r; ENTER; r = I ? I->key(k) : 0; LEAVE; return r; }
static void at_exit(void* u) { (void)u; AcquireSRWLockExclusive(&g_lk); unload_impl(); ReleaseSRWLockExclusive(&g_lk); }

static const struct { const char* name; SwrHookFn fn; } HOOKS[] = {
    {"frame", h_frame}, {"shot", h_shot}, {"missile", h_missile}, {"canfire", h_canfire}, {"ammo", h_ammo},
    {"spawn_test", h_spawn}, {"target", h_target}, {"ff_hit", h_ffhit}, {"puppet_life", h_puplife}, {"puppet_kill", h_pupkill},
    {"cam_event1", h_skip_x1}, {"cam_event2", h_skip_x1}, {"cam_event3", h_skip_x1}, {"cam_event4", h_skip_x1},
    {"trigger1", h_skip_x1}, {"trigger2", h_skip_x1}, {"trigger3", h_trigger},
    {"selficon", h_selficon}, {"marker_draw", h_mkdraw}, {"marker_del", h_mkdel}, {"marker_delall", h_mkdelall},
    {"marker_hover", h_mkhover}, {"label_text", h_label}, {"ctext_text", h_ctext}, {"map_caption", h_caption},
    {"slot_press", h_slot},
};

PLAT_EXPORT int swr_plugin_init(const SwrPluginApi* api, uint32_t version, const char** message) {
    (void)version;
    if (!api || !SWR_HAS(api, SwrPluginApi, on_key)) { *message = "Online co-op needs a newer game build."; return 1; }
    if (strcmp(api->game_version, "2.1.0")) { *message = "Online co-op needs Metroid Dread 2.1.0."; return 1; }
    A = api;
    {   /* the module's log, metroidcoop.log: keep the last 4 runs (metroidcoop.log -> .1.log ... .3.log -> .4.log) */
        char from[MAX_PATH], to[MAX_PATH];
        for (int i = 4; i > 0; i--) {
            if (i > 1) snprintf(from, sizeof from, "%smetroidcoop.%d.log", api->mod_dir, i - 1);
            else snprintf(from, sizeof from, "%smetroidcoop.log", api->mod_dir);
            snprintf(to, sizeof to, "%smetroidcoop.%d.log", api->mod_dir, i);
            MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
        }
        snprintf(from, sizeof from, "%scoop_log.txt", api->mod_dir); DeleteFileA(from);   /* the old name */
    }
    int missing = 0;
    for (size_t i = 0; i < sizeof HOOKS / sizeof HOOKS[0]; i++) if (api->hook(HOOKS[i].name, HOOKS[i].fn)) missing++;
    if (missing) {   /* the game code was built without this mod's hooks: nothing would work */
        *message = "Online co-op: the game code is missing the mod's hooks. Start the game from the Play screen once so it rebuilds.";
        return 1;
    }
    api->hook("play_press", h_play);   /* optional: mod.json may not name it yet */
    api->hook("enemy_damage", h_enemydmg);
    api->on_input(on_input, 0);
    api->on_exit(at_exit, 0);
    api->menu_tab("ONLINE", tab, 0);
    api->hud(hud, 0);
    api->on_key(on_key, 0);
    api->log("ready (%u hooks)", (unsigned)(sizeof HOOKS / sizeof HOOKS[0]));
    return 0;
}
