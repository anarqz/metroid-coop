/* dread_coop_impl.dll / .so: Metroid Dread co-op module (MetroidCoop). GPL-3.0-or-later.
   Loaded (and hot-reloaded) by the co-op plugin mods/coop/plugin/coop.dll (coop_plugin.c), which forwards the game's
   hooks (mod.json), the ONLINE menu tab, the HUD and the controller filter to the table coop_impl_get() returns
   (coop_impl.h). The frame hook runs once per logic frame on the game's main thread, right after CGame::Update
   (F_8006A60), outside Lua. Addresses: Dread v2.1.0, main at 0x8005000.

   What it does: reads the local Samus (position, facing, form), sends it to the peer over UDP every frame, and shows
   the peer as a second Samus actor (a "samus" charclass entity named CoopPeer) placed where the peer is. Settings:
   mods/coop/settings.ini (name, port, peer=ip:port, player, friendly_fire, ...), set from the ONLINE tab.
   Log: mods/coop/metroidcoop.log (verbose in Debug mode). */
#include "plat.h"   /* Windows or Linux */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "coop_impl.h"   /* cpu.h, swr_plugin.h */

static const SwrPluginApi* A;   /* the game's plugin API (coop_impl_get) */

/* ---- game addresses (v2.1.0) ---- */
#define GOT_GAME        0x9CBF088ull   /* [[ ]] = game object */
#define GOT_RUNSTRING_L 0x9CBF098ull
#define GOT_IDS         0x9CC0B30ull   /* [ ] = static CStrId table; +0x1F08 "samus", +0x18A0 "morphball" */
#define GOT_ACTORMGR    0x9CD0050ull   /* [[ ]] = charclass/actor manager */
#define GOT_SPAWNFLAGS  0x9CD0048ull   /* [[ ]] = u32 default spawn flags */
#define GOT_FINDFLAGS   0x9CD0040ull   /* [[ ]] = u32 flags for name lookup */
#define FN_RUNSTRING    0x90A1880ull   /* (const char* lua, on_error) */
#define FN_SPAWN        0x919938Cull   /* (M, const char** name, CStrId* charclass, u32* flags, 0) */
#define FN_FIND         0x8DF0A8Cull   /* (G, u64* crc64(name), u32* flags) -> entity */
#define FN_CRC64        0x8006570ull   /* (const char*, len) */
#define FN_POSTCREATE   0x82378DCull   /* (entity): every component's vtable+0x48, as the player spawn does */
#define FN_ENABLE       0x8237864ull   /* (entity, bool): entity+0x1B4 */
#define FN_ATTACH       0x91A7770ull   /* (container, entity): add to container lists, entity+0x1A8 = container */
#define GOT_PAD         0x9CBF100ull   /* [[[ ]]] = pad device */
#define G_PLAYER_DEFAULT 0x2998
#define G_PLAYER_MORPH   0x29A0
#define G_PLAYER_CURRENT 0x29B8
#define G_MODE           0x498
#define E_VT_SETPOS      0xD0
#define E_VT_SETANG      0xD8
#define E_POS_X 0x44
#define E_POS_Y 0x54
#define E_POS_Z 0x64
#define E_ANG   0x78

#define PUPPET_NAME pup_name(0)   /* the current other player's entities: CoopPeer<id>, CoopPeerBall<id> */
#define BALL_NAME   pup_name(1)

/* ---- log: mods/coop/metroidcoop.log (the plugin keeps the last 4 runs as metroidcoop.1..4.log). Debug mode
   (setting debug=1, Mods > Online Co-op > Options) adds the periodic state lines (logv_). ---- */
static FILE* g_log; static int g_debug;
#define logv_(...) do { if (g_debug) logf_(__VA_ARGS__); } while (0)
static void logf_(const char* fmt, ...) {
    va_list a; if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

/* ---- guest memory and calls ---- */
static u8* M;
/* reads of guest memory: an address outside the guest's space (a stale or garbage pointer) reads 0 instead of
   crashing the game */
#define GADDR_OK(a) ((a) >= 0x1000ull && (a) < 0x2000000000ull)
static inline u64 rd64(u64 a) { return GADDR_OK(a) ? *(u64*)(M + a) : 0; }
static inline u32 rd32(u64 a) { return GADDR_OK(a) ? *(u32*)(M + a) : 0; }
static inline float rdf(u64 a) { return GADDR_OK(a) ? *(float*)(M + a) : 0.f; }

typedef struct { u64 top, cur; } Scratch;      /* guest stack space below the live frame for our arguments */
static u64 sc_alloc(Scratch* s, u64 n) { s->cur = (s->cur - n) & ~15ull; return s->cur; }
static u64 sc_str(Scratch* s, const char* str) { u64 a = sc_alloc(s, strlen(str) + 1); memcpy(M + a, str, strlen(str) + 1); return a; }

static int g_call_failed;
/* Calls guest function fn with integer args a[0..n) and floats f[0..nf) on the hook's CPU, restoring every register
   after. Returns x0; *ok = 0 when the call left through a non-local exit (then nothing more should be called). */
static u64 gcall(CPU* c, Scratch* s, u64 fn, const u64* a, int n, const float* f, int nf, int* ok) {
    CPU save = *c;
    GuestFn g = (fn >= c->code_lo && fn < c->code_hi) ? c->disp[(fn - c->code_lo) >> 2] : 0;
    u64 r = 0; int good = 0;
    if (g) {
        const u64 RET = 0x8006A60ull;       /* only compared */
        for (int i = 0; i < n && i < 8; i++) c->x[i] = a[i];
        for (int i = 0; i < nf && i < 8; i++) { memset(&c->v[i], 0, 16); c->v[i].f[0] = f[i]; }
        c->x[31] = (s->cur - 0x100) & ~15ull;
        c->x[30] = RET;
        g(c, fn);
        good = c->pc == RET;
        r = c->x[0];
    }
    *c = save;
    if (!good) { g_call_failed = 1; logf_("guest call %llx failed (%s)", (unsigned long long)fn, g ? "non-local exit" : "no function"); }
    if (ok) *ok = good;
    return r;
}

static void run_lua(CPU* c, Scratch* s, const char* lua) {
    u64 a[2] = { sc_str(s, lua), 0 };
    gcall(c, s, FN_RUNSTRING, a, 2, 0, 0, 0);
}

/* Lua with a result: luaL_loadbuffer + lua_pcall(L,0,1,0) + lua_tolstring(L,-1) + lua_settop(L,-2), the same calls
   RunString makes (F_90A1880). The chunk's first result (or the error) comes back as text in out. */
#define FN_LOADBUFFER 0x90AA7A0ull
#define FN_PCALL      0x90A8A80ull
#define FN_TOLSTRING  0x90A6CF0ull
#define FN_SETTOP     0x90A5A50ull
static int lua_eval(CPU* c, Scratch* s, const char* lua, char* out, size_t outn) {
    u64 L = rd64(rd64(GOT_RUNSTRING_L));
    out[0] = 0;
    if (!L) { snprintf(out, outn, "(no Lua state)"); return 0; }
    u64 code = sc_str(s, lua), nm = sc_str(s, "=coop");
    u64 a[4] = { L, code, strlen(lua), nm };
    int st = (int)gcall(c, s, FN_LOADBUFFER, a, 4, 0, 0, 0);
    if (st == 0) { u64 b[4] = { L, 0, 1, 0 }; st = (int)gcall(c, s, FN_PCALL, b, 4, 0, 0, 0); }
    u64 t[3] = { L, (u64)-1, 0 };
    u64 str = gcall(c, s, FN_TOLSTRING, t, 3, 0, 0, 0);
    snprintf(out, outn, "%s%s", st ? "ERROR " : "", str ? (const char*)(M + str) : "nil");
    u64 p[2] = { L, (u64)-2 };
    gcall(c, s, FN_SETTOP, p, 2, 0, 0, 0);
    return st == 0;
}

/* coop_lua.txt beside the game: run once when it changes, result in the log (debug console) */
static void lua_console(CPU* c, Scratch* s) {
    static FILETIME last; static int seen;
    char path[MAX_PATH]; GetModuleFileNameA(0, path, MAX_PATH);
    char* sl = strrchr(path, PLAT_SEP); if (sl) strcpy(sl + 1, "coop_lua.txt");
    WIN32_FILE_ATTRIBUTE_DATA fa;
    int have = GetFileAttributesExA(path, GetFileExInfoStandard, &fa);
    if (!seen) { seen = 1; if (have) last = fa.ftLastWriteTime; return; }   /* a file already there when the module loads is old: not run */
    if (!have || !CompareFileTime(&fa.ftLastWriteTime, &last)) return;
    last = fa.ftLastWriteTime;
    FILE* f = fopen(path, "rb"); if (!f) return;
    static char buf[8192]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
    static char out[4096];
    lua_eval(c, s, buf, out, sizeof out);
    logf_("lua> %s", out);
}

/* coop_dump.txt beside the game (any content): writes coop_dump_out.txt with the raw head of every component of the
   puppet and of the player, side by side, then deletes the trigger */
static u64 find_entity(CPU* c, Scratch* s, u64 G, const char* name);
static void comp_dump(CPU* c, Scratch* s, u64 G, u64 pup, u64 pl) {
    char path[MAX_PATH]; GetModuleFileNameA(0, path, MAX_PATH);
    char* sl = strrchr(path, PLAT_SEP); if (!sl) return;
    strcpy(sl + 1, "coop_dump.txt");
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
    { FILE* q = fopen(path, "rb"); char nm[128] = {0};   /* content = entity name: dump that one instead of the puppet */
      if (q) { size_t n = fread(nm, 1, sizeof nm - 1, q); fclose(q); while (n && (nm[n-1] == '\n' || nm[n-1] == '\r' || nm[n-1] == ' ')) nm[--n] = 0;
               if (n > 1) { u64 e = find_entity(c, s, G, nm); if (e) { pup = e; pl = 0; } } } }
    DeleteFileA(path);
    strcpy(sl + 1, "coop_dump_out.txt");
    FILE* f = fopen(path, "w"); if (!f) return;
    u64 es[2] = { pup, pl };
    for (int k = 0; k < 2; k++) {
        u64 e = es[k]; if (!e) continue;
        fprintf(f, "== %s %llx ent:", k ? "player" : "puppet", (unsigned long long)e);
        for (int o = 0x1A0; o < 0x3C0; o += 4) fprintf(f, "%s%08x", (o & 0x1F) ? " " : "\n  ", rd32(e + o));
        fprintf(f, "\n");
        u32 n = rd32(e + 0xB0); if (n > 64) n = 64;
        for (u32 i = 0; i < n; i++) {
            u64 cp = rd64(rd64(e + 0xA0) + 8 * i);
            fprintf(f, "%2u vt %llx %llx:", i, (unsigned long long)rd64(cp), (unsigned long long)cp);

            for (int o = 8; o < 0x100; o += 4) fprintf(f, " %08x", rd32(cp + o));
            fprintf(f, "\n");
        }
    }
    fclose(f);
}

static u64 crc64(CPU* c, Scratch* s, const char* str) {
    u64 a[2] = { sc_str(s, str), strlen(str) };
    return gcall(c, s, FN_CRC64, a, 2, 0, 0, 0);
}

static u64 find_entity(CPU* c, Scratch* s, u64 G, const char* name) {
    u64 h = sc_alloc(s, 16); *(u64*)(M + h) = crc64(c, s, name);
    u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = rd32(rd64(GOT_FINDFLAGS));
    u64 a[3] = { G, h, fl };
    return gcall(c, s, FN_FIND, a, 3, 0, 0, 0);
}

/* ---- network ---- */
#pragma pack(push, 1)
typedef struct {
    u32 magic, seq;
    float x, y, z, ax, ay, az;
    u8 form;          /* 0 samus, 1 morph ball */
    u8 ingame;
    char name[17];    /* 1-16 letters/digits, NUL-terminated */
    char scenario[24];
    u8 nlayers;       /* animation: per layer, the action playing and its time */
    struct { u64 layer, action; float time; } anim[4];
    float aim_angle;  /* arm/cannon angle, radians (AIM component, see aim_read) */
    u32 anim_state;   /* animation component u32 +0x530 */
    u8 aim_st;        /* AIM state id (2/3 = free aim / lock: full 360 angle, no clamp) */
    u8 laser;         /* AIM u8 +0x528: laser sight on */
    float laser_seg[12]; /* AIM +0x4F8 start, +0x504 end, +0x510/+0x51C previous: world coordinates */
    float laser_mtx[12]; /* laser FX instance L = *(aim+0x4F0): world transform 3x4 at L+0x40 (x axis = beam * length) */
    float laser_pos[3];  /* L+0xC0 */
    float roll[16];      /* morph ball: transform of its anim root node (the roll is procedural, F_894793C) */
    float laser_col[4];  /* AIM +0x958: colour of the laser's light at the hit point */
    u8 hurt;             /* damage flash phase: 0 none, 1 "ondamage" (first 0.3 s), 2 "oninvulnerable" */
    u8 dead;             /* energy 0: the death animation plays, then the game over screen (still "in game") */
    u8 paused;           /* pause menu, map or cutscene: the puppet blinks (it cannot be hurt or targeted) */
    u8 boss;             /* in a boss fight (Game.GetBoss() ~= nil) */
    u8 slot;             /* player number 1..4 (setting player=): colour 1 red, 2 blue, 3 yellow, 4 green */
    u8 have_inv;         /* the counts below were read (game inventory, read twice a second) */
    u16 life, life_max, mis, mis_max, pb, pb_max, ae, ae_max;
    u8 scene;            /* in a scripted scene (cutscene): the room is locked for the others (scene lock, doors_frame) */
    u32 room;            /* sub-area id (room_now), 0 unknown */
    char cut[32];        /* the cutscene playing (Game.GetCurrentCutsceneStr), "" none: the others skip it when it plays for them */
} StatePkt;
#pragma pack(pop)
#define MAGIC 0x50434D44u /* "DMCP" */

static SOCKET g_sock = INVALID_SOCKET;
static struct sockaddr_in g_peer;
static char g_name[17] = "Player";
static u32 g_frame, g_seq;
static float g_anim_tol = 0.12f;   /* anim_apply: seconds of drift before the time is corrected */
/* ---- the other players: what this game knows and shows of each other player is kept by player id (0..3; my own id
   stays empty). The code works on one of them at a time, g_pi: g_remote, g_puppet, ... are that player's. ---- */
#define MAXPL 4
static int g_pi;                     /* the other player the code is working on */
static int g_focus = -1;             /* the other player the shared enemies follow (the lowest id but mine) */
static StatePkt g_remote_[MAXPL]; static int g_have_remote_[MAXPL]; static DWORD g_remote_tick_[MAXPL], g_remote_joined_[MAXPL];
#define g_remote        (g_remote_[g_pi])
#define g_have_remote   (g_have_remote_[g_pi])
#define g_remote_tick   (g_remote_tick_[g_pi])
#define g_remote_joined (g_remote_joined_[g_pi])
static DWORD g_load_tick;
static u64 g_puppet_[MAXPL];
#define g_puppet (g_puppet_[g_pi])
static const char* pup_name(int ball) {
    static char nm[2][MAXPL][20];
    snprintf(nm[ball][g_pi], 20, ball ? "CoopPeerBall%d" : "CoopPeer%d", g_pi);
    return nm[ball][g_pi];
}
static void pi_focus(void) { g_pi = g_focus >= 0 ? g_focus : 0; }
/* a player counts as here (fresh) while their state keeps coming */
static int pi_fresh(int i, DWORD ms) { return g_have_remote_[i] && g_remote_[i].ingame && GetTickCount() - g_remote_tick_[i] < ms; }
static int g_ff;   /* setting friendly_fire=1: your shots hurt the other player */
static int g_slot = 1;   /* setting player=1..4 */
static const float SLOT_RGB[5][3] = { {1, 1, 1}, {1.f, .12f, .1f}, {.15f, .45f, 1.f}, {1.f, .85f, .1f}, {.15f, 1.f, .25f} };
static const float* slot_rgb(int k) { return SLOT_RGB[k >= 1 && k <= 4 ? k : 1]; }
static int g_sb;   /* setting shared_bosses=1: both players fight one boss (not built yet); 0: each fights their own */
static int g_fk;   /* setting friendly_kill=1: ... and can kill (0: never below 1 energy, the hit still plays) */
static int g_si = 1;   /* setting shared_items=1: an item one player picks up is granted to the other (pickup sync) */
static int g_tp = 1;   /* setting teleport=1: a player can teleport to another from the map (once a minute) */
static int g_sc;       /* setting scaling=1: enemies grow with the party, +25% energy and +25% damage per player after the first */
static int g_dm;       /* setting death_mode: 0 each on their own, 1 shared death (one goes down: everyone does, each back
                          to their own checkpoint), 2 hardcore (one goes down: everyone does and the run starts over from
                          a fresh save - the wipe needs the session save, until then it plays as shared death) */
/* The room rules above (g_ff, g_fk, g_sb, g_si) are the host's: the host (setting host=1) keeps them in its
   settings, changes them in the ONLINE tab and sends them (RoomPkt); the other players use what the host sent. */
static int g_host;
/* settings: mods/coop/settings.ini through the plugin API (any thread) */
static void ini_set(const char* key, const char* val) { A->setting_set(key, val); }
static void ini_set_int(const char* key, int v) { char b[16]; snprintf(b, sizeof b, "%d", v); A->setting_set(key, b); }
static int ini_int(const char* key, int def) { char d[16]; snprintf(d, sizeof d, "%d", def); return atoi(A->setting_get(key, d)); }

/* the old coop.ini beside the game (before the plugin): imported once into settings.ini */
static void ini_import_old(void) {
    if (A->setting_get("name", 0)) return;
    char path[MAX_PATH]; GetModuleFileNameA(0, path, MAX_PATH);
    char* sl = strrchr(path, PLAT_SEP); if (sl) sl[1] = 0;
    strcat(path, "coop.ini");
    FILE* f = fopen(path, "r"); if (!f) return;
    char l[160];
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char* eq = strchr(l, '='); if (!eq || l[0] == '#' || l[0] == ';') continue;
        *eq = 0; A->setting_set(l, eq + 1);
    }
    fclose(f);
    logf_("settings imported from coop.ini");
}

static int g_port = 27100; static char g_join_text[64];   /* host: the server port; joiner: the server as address:port */
static void read_ini(void) {
    ini_import_old();
    snprintf(g_name, sizeof g_name, "%s", A->setting_get("name", "Player"));
    g_port = ini_int("port", 27100);
    snprintf(g_join_text, sizeof g_join_text, "%s", A->setting_get("join", ""));
    g_ff = ini_int("friendly_fire", 0);
    g_fk = ini_int("friendly_kill", 0);
    g_sb = ini_int("shared_bosses", 0);
    g_si = ini_int("shared_items", 1);
    g_dm = ini_int("death_mode", 0); if (g_dm < 0 || g_dm > 2) g_dm = 0;
    g_tp = ini_int("teleport", 1);
    g_sc = ini_int("scaling", 0) != 0;
    g_host = ini_int("host", 0);
    if (!g_host) { g_ff = 0; g_fk = 0; g_sb = 0; g_si = 1; g_dm = 0; g_tp = 1; }   /* a joiner plays by the host's rules once they come */
    g_slot = ini_int("player", 1); if (g_slot < 1 || g_slot > 4) g_slot = 1;
}

/* ---- session: the host opens a server on its UDP port (reachable: a port forward or a tunnel); joiners connect to
   host:port from any port. Up to 4 players: the host is player 0 and relays (each joiner talks only to the host); every
   packet starts with a small header naming the player it comes from. Nothing goes online before the player opens a
   server or connects. The host can kick (until it lets them back or closes the server) or ban (kept in the settings)
   a player, by IP address. ---- */
enum { NET_OFF, NET_HOST, NET_JOIN };
static int g_net;                    /* NET_* */
static int g_peer_ok;                /* someone else is in the session (host: a joiner; joiner: welcomed by the host) */
static int g_my_id;                  /* my player id: the host 0, joiners 1..3 (given by the host) */
typedef struct { int used; struct sockaddr_in addr; DWORD seen; char name[17]; u8 slot; } Member;
static Member g_mem[MAXPL];          /* by player id. Host: who is in (addresses); joiner: the host's roster (no addresses) */
static struct sockaddr_in g_peer;    /* joiner: the host */
static DWORD g_peer_seen, g_hello_tick, g_roster_tick;
#pragma pack(push, 1)
typedef struct { u32 magic; u8 kind; char name[17]; char text[46]; } CtlPkt;
typedef struct { u8 tag, from, rsv[2]; } WireHdr;   /* before every packet but CtlPkt */
typedef struct { u32 magic; u8 n; struct { u8 id, slot; char name[17]; } e[MAXPL]; } RosterPkt;
#pragma pack(pop)
#define CTL_MAGIC 0x43434D44u    /* "DMCC" */
#define ROSTER_MAGIC 0x4C434D44u /* "DMCL" */
#define WIRE_TAG 0xC7
enum { CTL_HELLO = 1, CTL_WELCOME, CTL_FULL, CTL_KICKED, CTL_BANNED, CTL_BYE };
typedef struct { u32 ip; char name[17]; } Blocked;
static Blocked g_kicked[16], g_banned[32]; static int g_nkicked, g_nbanned;
static u32 g_col_last[MAXPL];       /* colour packets: the last seq from each player */
static int g_rx_from = -1;           /* the player the packet being handled comes from */
static void ov_note(const char* fmt, ...);
static void peer_gone(int id);       /* the per-player state of a player who left */

static int same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b) { return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port; }
static void raw_send(const void* b, int n, const struct sockaddr_in* to) { sendto(g_sock, (const char*)b, n, 0, (const struct sockaddr*)to, sizeof *to); }
/* a packet with its header to everyone else (host) or to the host (joiner); skip = a player id not to send it to */
static void wire_send(int from, const void* b, int n, int skip) {
    if (g_sock == INVALID_SOCKET || n > 2000) return;
    char buf[2048]; WireHdr h = { WIRE_TAG, (u8)from, {0, 0} }; memcpy(buf, &h, sizeof h); memcpy(buf + sizeof h, b, n);
    if (g_net == NET_HOST) { for (int i = 1; i < MAXPL; i++) if (g_mem[i].used && i != skip) raw_send(buf, n + (int)sizeof h, &g_mem[i].addr); }
    else if (g_net == NET_JOIN && g_peer_ok) raw_send(buf, n + (int)sizeof h, &g_peer);
}
static void net_send(const void* b, int n) { if (g_peer_ok) wire_send(g_my_id, b, n, -1); }
static void ctl_send(u8 kind, const struct sockaddr_in* to, const char* text, int copies) {
    CtlPkt k; memset(&k, 0, sizeof k); k.magic = CTL_MAGIC; k.kind = kind;
    snprintf(k.name, sizeof k.name, "%s", g_name); if (text) snprintf(k.text, sizeof k.text, "%s", text);
    for (int i = 0; i < copies; i++) raw_send(&k, sizeof k, to);
}
static const char* ip_str(u32 ip) { static char b[4][20]; static int k; struct in_addr a; a.s_addr = ip; k = (k + 1) & 3; snprintf(b[k], sizeof b[k], "%s", inet_ntoa(a)); return b[k]; }
static int blocked_find(const Blocked* l, int n, u32 ip) { for (int i = 0; i < n; i++) if (l[i].ip == ip) return i; return -1; }
static void bans_save(void) {
    char v[32 * 40] = ""; size_t o = 0;
    for (int i = 0; i < g_nbanned && o < sizeof v - 40; i++) o += snprintf(v + o, sizeof v - o, "%s%s|%s", i ? "," : "", ip_str(g_banned[i].ip), g_banned[i].name);
    A->setting_set("bans", v);
}
static void bans_load(void) {
    char v[32 * 40]; snprintf(v, sizeof v, "%s", A->setting_get("bans", "")); g_nbanned = 0;
    for (char* e = strtok(v, ","); e && g_nbanned < 32; e = strtok(0, ",")) {
        char* bar = strchr(e, '|'); if (bar) *bar = 0;
        struct in_addr a; if (inet_pton(AF_INET, e, &a) != 1) continue;
        g_banned[g_nbanned].ip = a.s_addr; snprintf(g_banned[g_nbanned].name, 17, "%s", bar ? bar + 1 : "?"); g_nbanned++;
    }
}
static int sock_open(int port) {   /* port 0: any free one */
    if (g_sock != INVALID_SOCKET) closesocket(g_sock);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    u_long nb = 1; ioctlsocket(g_sock, FIONBIO, &nb);
    struct sockaddr_in me = { 0 }; me.sin_family = AF_INET; me.sin_port = htons((u_short)port); me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_sock, (struct sockaddr*)&me, sizeof me)) {
        logf_("bind %d failed: %d", port, WSAGetLastError()); closesocket(g_sock); g_sock = INVALID_SOCKET; return 0;
    }
    return 1;
}
static int sock_port(void) { struct sockaddr_in a; socklen_t l = sizeof a; return getsockname(g_sock, (struct sockaddr*)&a, &l) ? 0 : ntohs(a.sin_port); }
static int others(void) { int n = 0; for (int i = 0; i < MAXPL; i++) n += g_mem[i].used && i != g_my_id; return n; }
static void member_drop(int id, const char* why) {
    if (id < 0 || id >= MAXPL || !g_mem[id].used) return;
    logf_("session: %s %s", g_mem[id].name[0] ? g_mem[id].name : "a player", why);
    g_mem[id].used = 0; g_mem[id].slot = 0; g_col_last[id] = 0; peer_gone(id); g_roster_tick = 0;
    g_peer_ok = g_net == NET_HOST ? others() > 0 : g_peer_ok;
}
static void net_stop(int bye) {
    if (bye && g_sock != INVALID_SOCKET) {
        if (g_net == NET_HOST) { for (int i = 1; i < MAXPL; i++) if (g_mem[i].used) ctl_send(CTL_BYE, &g_mem[i].addr, "server closed", 3); }
        else if (g_net == NET_JOIN && g_peer_ok) ctl_send(CTL_BYE, &g_peer, "left", 3);
    }
    if (g_sock != INVALID_SOCKET) closesocket(g_sock);
    for (int i = 0; i < MAXPL; i++) if (g_mem[i].used && i != g_my_id) peer_gone(i);
    memset(g_mem, 0, sizeof g_mem);
    g_sock = INVALID_SOCKET; g_net = NET_OFF; g_peer_ok = 0; g_my_id = 0;
    if (g_nkicked) { g_nkicked = 0; logf_("session: kicks cleared (server closed)"); }
}
static void me_member(void) { Member* m = &g_mem[g_my_id]; m->used = 1; snprintf(m->name, sizeof m->name, "%s", g_name); m->slot = (u8)g_slot; m->seen = GetTickCount(); }
static int net_host(int port) {
    net_stop(1);
    if (!sock_open(port)) { ov_note("Could not open the server on UDP %d (port in use?)", port); return 0; }
    g_net = NET_HOST; g_my_id = 0; g_peer_ok = 0; me_member();
    logf_("session: server open on UDP %d as %s", port, g_name);
    return 1;
}
static int net_join(const char* text, int local_port) {
    net_stop(1);
    char host[64]; int pport = 27100; snprintf(host, sizeof host, "%s", text);
    char* colon = strrchr(host, ':'); if (colon) { *colon = 0; pport = atoi(colon + 1); }
    struct sockaddr_in to = { 0 }; to.sin_family = AF_INET; to.sin_port = htons((u_short)pport);
    if (inet_pton(AF_INET, host, &to.sin_addr) != 1) {   /* a host name (a tunnel's address, a dynamic DNS name) */
        struct addrinfo hint = { 0 }, *r = 0; hint.ai_family = AF_INET; hint.ai_socktype = SOCK_DGRAM;
        if (!getaddrinfo(host, 0, &hint, &r) && r) { to.sin_addr = ((struct sockaddr_in*)r->ai_addr)->sin_addr; freeaddrinfo(r); }
        else { ov_note("%s: address not found", host); return 0; }
    }
    if (!sock_open(local_port)) { ov_note("Could not open a network port"); return 0; }
    g_net = NET_JOIN; g_peer = to; g_peer_ok = 0; g_hello_tick = 0;
    logf_("session: joining %s:%d from UDP %d", host, pport, sock_port());
    return 1;
}
/* host: the roster (who is in, ids, names, colours) to the joiners, every second and on a change */
static void roster_send(void) {
    RosterPkt r; memset(&r, 0, sizeof r); r.magic = ROSTER_MAGIC;
    me_member();
    for (int i = 0; i < MAXPL; i++) if (g_mem[i].used) { r.e[r.n].id = (u8)i; r.e[r.n].slot = g_mem[i].slot; snprintf(r.e[r.n].name, 17, "%s", g_mem[i].name); r.n++; }
    wire_send(0, &r, sizeof r, -1);
}
/* colours: one per player, the host decides. A joiner's first colour is its setting when free, else the first free one;
   later changes are asked for (COL_REQ). A colour someone has is theirs until they agree to swap: they get a hold
   prompt (COL_ASK) and answer (COL_ANS); the asker hears how it went (COL_RES). */
#pragma pack(push, 1)
typedef struct { u32 magic, seq; u8 kind, from, to, want, ok; char name[17]; } ColorPkt;
#pragma pack(pop)
#define COLOR_MAGIC 0x4B434D44u /* "DMCK" */
enum { COL_REQ = 1, COL_ASK, COL_ANS, COL_RES };
static const char* const COL_NAME[5] = { "?", "Red", "Blue", "Yellow", "Green" };
static u32 g_col_seq; static DWORD g_col_res_t;   /* when the host last told me how a request went */
/* a pending question for me: <from> wants my colour */
static volatile LONG g_ask_on, g_ask_ans; static int g_ask_from, g_ask_want, g_ask_n; static char g_ask_name[17];
static int col_owner(int slot, int skip) { for (int i = 0; i < MAXPL; i++) if (i != skip && g_mem[i].used && g_mem[i].slot == slot) return i; return -1; }
static int col_free(int skip) { for (int c = 1; c <= 4; c++) if (col_owner(c, skip) < 0) return c; return 0; }
static void col_send(int to_id, u8 kind, int from, int to, int want, int ok, const char* name) {   /* 3 copies */
    ColorPkt k; memset(&k, 0, sizeof k); k.magic = COLOR_MAGIC; k.seq = ++g_col_seq; k.kind = kind; k.from = (u8)from; k.to = (u8)to;
    k.want = (u8)want; k.ok = (u8)ok; snprintf(k.name, sizeof k.name, "%s", name ? name : "");
    for (int i = 0; i < 3; i++) { if (g_net == NET_HOST) { WireHdr h = { WIRE_TAG, 0, {0, 0} }; char b[128]; memcpy(b, &h, sizeof h); memcpy(b + sizeof h, &k, sizeof k);
                                                          if (to_id >= 1 && to_id < MAXPL && g_mem[to_id].used) raw_send(b, (int)(sizeof h + sizeof k), &g_mem[to_id].addr); }
                                  else net_send(&k, sizeof k); }
}
static void col_set_mine(int slot, const char* why) {
    if (slot < 1 || slot > 4 || slot == g_slot) return;
    g_slot = slot; ini_set_int("player", g_slot); me_member();
    if (why) ov_note("%s", why);
    logf_("colour: I am %s now", COL_NAME[slot]);
}
static void col_ask_me(int from, int want, const char* name) {   /* show the prompt (render thread) */
    g_ask_from = from; g_ask_want = want; snprintf(g_ask_name, sizeof g_ask_name, "%s", name); g_ask_n++;
    InterlockedExchange(&g_ask_ans, 0); InterlockedExchange(&g_ask_on, 1);
    logf_("colour: %s asks for my %s", name, COL_NAME[want]);
}
/* host: player <from> wants colour <want> */
static void col_request(int from, int want) {
    if (want < 1 || want > 4 || !g_mem[from].used || g_mem[from].slot == want) return;
    int own = col_owner(want, from);
    if (own < 0) {   /* free: theirs */
        g_mem[from].slot = (u8)want; g_roster_tick = 0;
        if (from == 0) col_set_mine(want, 0);
        logf_("colour: %s takes %s", g_mem[from].name, COL_NAME[want]);
        return;
    }
    if (own == 0) col_ask_me(from, want, g_mem[from].name);
    else col_send(own, COL_ASK, from, own, want, 0, g_mem[from].name);
}
/* host: the owner's answer */
static void col_answer(int from, int owner, int want, int ok) {
    if (!g_mem[from].used || !g_mem[owner].used) return;
    if (ok && g_mem[owner].slot == want) {
        u8 mine = g_mem[from].slot; g_mem[from].slot = (u8)want; g_mem[owner].slot = mine; g_roster_tick = 0;
        if (from == 0) col_set_mine(want, 0); else if (owner == 0) col_set_mine(mine, 0);
        logf_("colour: %s and %s swapped (%s / %s)", g_mem[from].name, g_mem[owner].name, COL_NAME[want], COL_NAME[mine]);
    }
    char t[64]; snprintf(t, sizeof t, "%s", g_mem[owner].name);
    if (from == 0) { if (ok) ov_note("%s swapped colours with you: you are %s", t, COL_NAME[want]); else ov_note("%s keeps %s", t, COL_NAME[want]); }
    else col_send(from, COL_RES, owner, from, want, ok, t);
}
static void col_rx(const ColorPkt* k, int id) {   /* network poll */
    if (k->seq == g_col_last[id]) return;
    g_col_last[id] = k->seq;
    char nm[17]; snprintf(nm, sizeof nm, "%.16s", k->name);
    if (g_net == NET_HOST) {
        if (k->kind == COL_REQ) col_request(id, k->want);
        else if (k->kind == COL_ANS && k->to < MAXPL) col_answer(k->to, id, k->want, k->ok);   /* to = the asker */
        return;
    }
    if (id != 0) return;
    if (k->kind == COL_ASK) col_ask_me(k->from, k->want, nm);
    else if (k->kind == COL_RES) { g_col_res_t = GetTickCount(); if (k->ok) ov_note("%s swapped colours with you: you are %s", nm, COL_NAME[k->want]); else ov_note("%s keeps %s", nm, COL_NAME[k->want]); }
}
/* game thread: a colour picked in the tab (want), the answer to my prompt */
static volatile LONG g_col_want;
static void col_frame(void) {
    int want = InterlockedExchange(&g_col_want, 0);
    if (want) {
        if (g_net == NET_OFF || (g_net == NET_JOIN && !g_peer_ok)) col_set_mine(want, 0);   /* alone: just take it */
        else if (g_net == NET_HOST) {
            me_member();
            int own = col_owner(want, 0);
            if (own < 0) col_request(0, want);
            else { col_send(own, COL_ASK, 0, own, want, 0, g_name); ov_note("Asked %s for %s", g_mem[own].name, COL_NAME[want]); }
        } else {
            int own = col_owner(want, g_my_id);
            col_send(0, COL_REQ, g_my_id, 0, want, 0, g_name);
            if (own >= 0) ov_note("Asked %s for %s", g_mem[own].name, COL_NAME[want]);
        }
    }
    int ans = InterlockedExchange(&g_ask_ans, 0);
    if (ans) {
        InterlockedExchange(&g_ask_on, 0);
        logf_("colour: %s %s (%s asked)", ans > 0 ? "giving away" : "keeping", COL_NAME[g_ask_want], g_ask_name);
        if (g_net == NET_HOST) col_answer(g_ask_from, 0, g_ask_want, ans > 0);
        else col_send(0, COL_ANS, g_my_id, g_ask_from, g_ask_want, ans > 0, g_name);
    }
}
static void roster_rx(const RosterPkt* r) {   /* joiner */
    int in[MAXPL] = { 0 };
    for (int k = 0; k < r->n && k < MAXPL; k++) {
        int id = r->e[k].id; if (id >= MAXPL) continue;
        in[id] = 1; Member* m = &g_mem[id];
        if (!m->used) logf_("session: %.16s is in (player %d)", r->e[k].name, id);
        if (id == g_my_id && r->e[k].slot >= 1 && r->e[k].slot <= 4 && r->e[k].slot != g_slot) {
            char why[80]; int o = -1;
            for (int j = 0; j < r->n && j < MAXPL; j++) if (r->e[j].id != id && r->e[j].slot == g_slot) o = j;
            if (o >= 0) snprintf(why, sizeof why, "%s is taken by %.16s: you are %s", COL_NAME[g_slot], r->e[o].name, COL_NAME[r->e[k].slot]);
            else snprintf(why, sizeof why, "You are %s", COL_NAME[r->e[k].slot]);
            col_set_mine(r->e[k].slot, GetTickCount() - g_col_res_t < 3000 ? 0 : why);   /* a swap: already told */
        }
        m->used = 1; m->slot = r->e[k].slot; snprintf(m->name, sizeof m->name, "%.16s", r->e[k].name); m->seen = GetTickCount();
    }
    for (int i = 0; i < MAXPL; i++) if (g_mem[i].used && !in[i] && i != g_my_id) member_drop(i, "left");
}
/* a session packet: on the game thread (net_poll) */
static void ctl_rx(const CtlPkt* k, const struct sockaddr_in* from) {
    char nm[17]; snprintf(nm, sizeof nm, "%.16s", k->name);
    if (g_net == NET_HOST) {
        int id = -1; for (int i = 1; i < MAXPL; i++) if (g_mem[i].used && same_addr(&g_mem[i].addr, from)) id = i;
        if (k->kind == CTL_HELLO) {
            if (blocked_find(g_banned, g_nbanned, from->sin_addr.s_addr) >= 0) { ctl_send(CTL_BANNED, from, 0, 2); return; }
            if (blocked_find(g_kicked, g_nkicked, from->sin_addr.s_addr) >= 0) { ctl_send(CTL_KICKED, from, 0, 2); return; }
            if (id < 0) {
                for (int i = 1; i < MAXPL && id < 0; i++) if (!g_mem[i].used) id = i;
                if (id < 0) { ctl_send(CTL_FULL, from, 0, 2); return; }
                Member* m = &g_mem[id]; memset(m, 0, sizeof *m); m->used = 1; m->addr = *from; snprintf(m->name, sizeof m->name, "%s", nm);
                logf_("session: %s joined from %s:%u as player %d", nm, ip_str(from->sin_addr.s_addr), ntohs(from->sin_port), id);
                g_peer_ok = 1; g_roster_tick = 0;
            }
            g_mem[id].seen = GetTickCount();
            char t[16]; snprintf(t, sizeof t, "id=%d", id); ctl_send(CTL_WELCOME, from, t, 1);
        } else if (k->kind == CTL_BYE && id >= 0) member_drop(id, "left");
        return;
    }
    if (g_net != NET_JOIN || !same_addr(from, &g_peer)) return;
    switch (k->kind) {
    case CTL_WELCOME: {
        int id = !strncmp(k->text, "id=", 3) ? atoi(k->text + 3) : 1; if (id < 1 || id >= MAXPL) id = 1;
        if (!g_peer_ok || id != g_my_id) { logf_("session: in %s's server as player %d", nm, id); if (!g_peer_ok) ov_note("Connected to %s's server", nm); }
        g_my_id = id; g_peer_ok = 1; g_peer_seen = GetTickCount(); me_member();
        break; }
    case CTL_FULL: net_stop(0); ov_note("%s's server is full (4 players)", nm); break;
    case CTL_KICKED: net_stop(0); ov_note("%s kicked you from the server", nm); logf_("session: kicked by %s", nm); break;
    case CTL_BANNED: net_stop(0); ov_note("%s banned you from the server", nm); logf_("session: banned by %s", nm); break;
    case CTL_BYE: net_stop(0); ov_note("%s closed the server", nm); logf_("session: %s closed the server", nm); break;
    }
}
/* the header of a received packet: who sent it. Host: only a member, as itself (then passed on to the others);
   joiner: only the host. Returns the sender's player id, or -1 to drop it. */
static int wire_rx(const char* buf, int n, const struct sockaddr_in* from) {
    if (n < (int)sizeof(WireHdr) || ((const WireHdr*)buf)->tag != WIRE_TAG) return -1;
    if (g_net == NET_HOST) {
        for (int i = 1; i < MAXPL; i++) if (g_mem[i].used && same_addr(&g_mem[i].addr, from)) {
            g_mem[i].seen = GetTickCount();
            wire_send(i, buf + sizeof(WireHdr), n - (int)sizeof(WireHdr), i);   /* relay to the other joiners */
            return i;
        }
        return -1;
    }
    if (g_net != NET_JOIN || !g_peer_ok || !same_addr(from, &g_peer)) return -1;
    g_peer_seen = GetTickCount();
    int id = ((const WireHdr*)buf)->from;
    return id < MAXPL && id != g_my_id ? id : -1;
}
/* each frame: knock on the host's door until it answers (and keep it knowing we are here); a player silent for 15 s
   is gone */
static void net_tick(void) {
    DWORD now = GetTickCount();
    if (g_net == NET_JOIN && g_sock != INVALID_SOCKET && (!g_peer_ok || now - g_hello_tick > 2000) && now - g_hello_tick > 1000) {
        g_hello_tick = now; ctl_send(CTL_HELLO, &g_peer, 0, 1);
    }
    if (g_net == NET_JOIN && g_peer_ok && now - g_peer_seen > 15000) {
        logf_("session: the server timed out");
        for (int i = 0; i < MAXPL; i++) if (g_mem[i].used && i != g_my_id) member_drop(i, "is out of reach");
        g_peer_ok = 0; ov_note("Lost the server: trying again");
    }
    if (g_net == NET_HOST) {
        for (int i = 1; i < MAXPL; i++) if (g_mem[i].used && now - g_mem[i].seen > 15000) member_drop(i, "timed out");
        if (now - g_roster_tick > 1000 && others()) { g_roster_tick = now; roster_send(); }
    }
}
static void kick_or_ban(int id, int ban) {
    if (g_net != NET_HOST || id < 1 || id >= MAXPL || !g_mem[id].used) return;
    Blocked b; b.ip = g_mem[id].addr.sin_addr.s_addr; snprintf(b.name, sizeof b.name, "%s", g_mem[id].name);
    ctl_send(ban ? CTL_BANNED : CTL_KICKED, &g_mem[id].addr, 0, 3);
    if (ban) { if (blocked_find(g_banned, g_nbanned, b.ip) < 0 && g_nbanned < 32) g_banned[g_nbanned++] = b; bans_save(); }
    else if (blocked_find(g_kicked, g_nkicked, b.ip) < 0 && g_nkicked < 16) g_kicked[g_nkicked++] = b;
    ov_note("%s %s", b.name, ban ? "banned" : "kicked");
    member_drop(id, ban ? "banned" : "kicked");
}
static void unblock(int ban, int i) {
    Blocked* l = ban ? g_banned : g_kicked; int* n = ban ? &g_nbanned : &g_nkicked;
    if (i < 0 || i >= *n) return;
    ov_note("%s %s", l[i].name, ban ? "unbanned" : "can join again");
    memmove(l + i, l + i + 1, (*n - i - 1) * sizeof *l); (*n)--;
    if (ban) bans_save();
}
/* a module reload keeps the session: saved on unload, taken back on load in the same game run */
static void session_save(void) {
    char p[MAX_PATH]; snprintf(p, sizeof p, "%ssession_this_run.txt", A->mod_dir);
    FILE* f = fopen(p, "w"); if (!f) return;
    fprintf(f, "%lu %d %d %d %u %u %d\n", (unsigned long)GetCurrentProcessId(), g_net, g_sock != INVALID_SOCKET ? sock_port() : 0, g_my_id,
            (unsigned)g_peer.sin_addr.s_addr, (unsigned)g_peer.sin_port, g_peer_ok);
    for (int i = 0; i < MAXPL; i++) if (g_mem[i].used && i != g_my_id)
        fprintf(f, "M %d %u %u %u %s\n", i, (unsigned)g_mem[i].addr.sin_addr.s_addr, (unsigned)g_mem[i].addr.sin_port, (unsigned)g_mem[i].slot, g_mem[i].name[0] ? g_mem[i].name : "?");
    for (int i = 0; i < g_nkicked; i++) fprintf(f, "K %u %s\n", (unsigned)g_kicked[i].ip, g_kicked[i].name);
    fclose(f);
}
static void session_load(void) {
    char p[MAX_PATH]; snprintf(p, sizeof p, "%ssession_this_run.txt", A->mod_dir);
    FILE* f = fopen(p, "r"); if (!f) return;
    unsigned long pid; int net, port, id, ok; unsigned ip, pp;
    if (fscanf(f, "%lu %d %d %d %u %u %d", &pid, &net, &port, &id, &ip, &pp, &ok) == 7 && pid == GetCurrentProcessId() && net && port && id >= 0 && id < MAXPL && sock_open(port)) {
        g_net = net; g_my_id = id; g_peer.sin_family = AF_INET; g_peer.sin_addr.s_addr = ip; g_peer.sin_port = (u_short)pp; g_peer_ok = ok;
        g_peer_seen = GetTickCount(); me_member();
        char tag[4];
        while (fscanf(f, " %1s", tag) == 1) {
            if (tag[0] == 'M') {
                int mid; unsigned mip, mp, sl; char nm[17];
                if (fscanf(f, "%d %u %u %u %16s", &mid, &mip, &mp, &sl, nm) != 5 || mid < 0 || mid >= MAXPL) break;
                Member* m = &g_mem[mid]; m->used = 1; m->addr.sin_family = AF_INET; m->addr.sin_addr.s_addr = mip; m->addr.sin_port = (u_short)mp;
                m->slot = (u8)sl; snprintf(m->name, sizeof m->name, "%s", nm); m->seen = GetTickCount();
            } else if (tag[0] == 'K' && g_nkicked < 16) {
                unsigned kip; char kn[17];
                if (fscanf(f, "%u %16s", &kip, kn) != 2) break;
                g_kicked[g_nkicked].ip = kip; snprintf(g_kicked[g_nkicked].name, 17, "%s", kn); g_nkicked++;
            } else break;
        }
        logf_("session: kept after the module reload (%s, UDP %d, player %d)", net == NET_HOST ? "server" : "joined", port, id);
    }
    fclose(f);
}

/* ---- joining: every joiner plays on the host's save ----
   A joiner connects from the main menu. Once the host is in game, the joiner asks for the host's save (the files of the
   host's profile, as on its disk: its last save) and gets it in chunks. The joiner's own saves are moved aside
   (save/coop_backup/<time>/, named in save/coop_session.txt), the host's files go into profile0, and the game loads them
   (Game.LoadProfile + Game.LoadGame, the debug menu's own sequence). The joiner's saves come back at the main menu once
   they are out of the session (after a crash too: the note is read at the next start). */
#pragma pack(push, 1)
typedef struct { u32 magic, xfer; u8 have[64]; } SaveReqPkt;   /* joiner -> host: the chunks it has of xfer (0: none yet) */
#define SV_CHUNK 1100
typedef struct { u32 magic, xfer, total; u16 idx, n, len; u8 data[SV_CHUNK]; } SaveChunkPkt;   /* host -> one joiner; total 0: no save */
#pragma pack(pop)
#define SAVEREQ_MAGIC   0x51434D44u /* "DMCQ" */
#define SAVECHUNK_MAGIC 0x46434D44u /* "DMCF" */
#define SV_MAXN 512
#define SV_MAX (SV_CHUNK * SV_MAXN)
static u32 fnv32(const u8* p, u32 n) { u32 h = 2166136261u; while (n--) { h ^= *p++; h *= 16777619u; } return h; }
/* host */
static u8* g_svh_blob; static u32 g_svh_len, g_svh_xfer; static DWORD g_svh_built; static int g_svh_none;
static SaveReqPkt g_svh_req[MAXPL]; static int g_svh_reqd[MAXPL];
/* joiner */
static u8* g_svg_blob; static u32 g_svg_xfer, g_svg_total, g_svg_inst; static u16 g_svg_n, g_svg_cnt; static u8 g_svg_have[64]; static int g_svg_none;
/* the join screen (see sy_frame) */
static volatile LONG g_sy_modal, g_sy_cancel, g_sy_open;   /* shown; B pressed; PLAY pressed (open it) */
static volatile DWORD g_title_reset;   /* tick of a B on the join screen (gate_) */
static volatile LONG g_at_menu;                             /* the game is at the main menu (connecting is allowed) */
/* a packet to one joiner (host) */
static void wire_to(int id, const void* b, int n) {
    if (g_net != NET_HOST || id < 1 || id >= MAXPL || !g_mem[id].used || n > 2000) return;
    char buf[2048]; WireHdr h = { WIRE_TAG, 0, {0, 0} }; memcpy(buf, &h, sizeof h); memcpy(buf + sizeof h, b, n);
    raw_send(buf, n + (int)sizeof h, &g_mem[id].addr);
}
static void sv_chunk_rx(const SaveChunkPkt* k) {   /* joiner, network poll (game thread) */
    if (!k->total) { g_svg_none = 1; return; }
    g_svg_none = 0;
    if (k->total > SV_MAX || k->n > SV_MAXN || k->idx >= k->n || k->len > SV_CHUNK) return;
    if (k->xfer != g_svg_xfer || k->total != g_svg_total) {   /* a new (or newer) save: start over */
        if (!g_svg_blob) g_svg_blob = (u8*)malloc(SV_MAX);
        if (!g_svg_blob) return;
        g_svg_xfer = k->xfer; g_svg_total = k->total; g_svg_n = k->n; g_svg_cnt = 0; memset(g_svg_have, 0, sizeof g_svg_have);
        logf_("join: receiving the host's save (%u bytes, %u chunks)", (unsigned)k->total, (unsigned)k->n);
    }
    if (g_svg_have[k->idx >> 3] & (1 << (k->idx & 7))) return;
    u32 at = (u32)k->idx * SV_CHUNK;
    if (at + k->len > g_svg_total) return;
    memcpy(g_svg_blob + at, k->data, k->len);
    g_svg_have[k->idx >> 3] |= (u8)(1 << (k->idx & 7)); g_svg_cnt++;
}

/* missiles: replayed with the puppet gun's own Fire (vtable +0x50) while coop_replaying() is 1, which the canfire/ammo hooks (mod.json)
   uses to pass CanFire and skip the ammo use (F_885422C) in the missile Fire F_8853C4C */
#pragma pack(push, 1)
typedef struct { u32 magic, seq; u64 gunvt; u8 charged; } MissilePkt;
#pragma pack(pop)
#define MISSILE_MAGIC 0x4D434D44u /* "DMCM" */
static MissilePkt g_misq_[MAXPL][8]; static int g_misn_[MAXPL]; static u32 g_mis_seq, g_mis_last_in_[MAXPL];
#define g_misq (g_misq_[g_pi])
#define g_misn (g_misn_[g_pi])
#define g_mis_last_in (g_mis_last_in_[g_pi])
static int g_replaying;
int coop_replaying_impl(void) { return g_replaying; }
/* beam shots: see the shots section */
#pragma pack(push, 1)
typedef struct { u32 magic, seq; u64 gunvt; u32 mode; u8 charged, extra; float o[3], d[3], aux[3]; } ShotPkt;
#pragma pack(pop)
#define SHOT_MAGIC 0x53434D44u /* "DMCS" */
static ShotPkt g_shotq_[MAXPL][16]; static int g_shotn_[MAXPL]; static u32 g_shot_seq, g_shot_last_in_[MAXPL];
#define g_shotq (g_shotq_[g_pi])
#define g_shotn (g_shotn_[g_pi])
#define g_shot_last_in (g_shot_last_in_[g_pi])
static u64 g_local_ent; static int g_aimtrace = 0;   /* the local player entity, for the shot filter (set each frame) */

/* events (door opened, ...): sent 3 times, de-duplicated by seq */
#pragma pack(push, 1)
typedef struct { u32 magic; u32 seq; u8 kind; char name[63]; } EvtPkt;
#pragma pack(pop)
#define EVT_MAGIC 0x45434D44u /* "DMCE" */
enum { EVT_DOOR_OPEN = 1, EVT_PICKUP = 2, EVT_FF_HIT = 3, EVT_TRIGGER = 4, EVT_DEATH = 5 };
static volatile LONG g_death_in; static volatile LONG g_death_from;   /* who went down */
static const char* const DEATH_MODES[3] = { "each on their own", "shared death", "hardcore" };   /* the other player went down (shared death / hardcore): the game thread takes us down too */
/* scripted triggers another player already set off: they do not fire here (coop_trigger_impl) */
static char g_rtrig[128][48]; static int g_nrtrig;
static int g_trig_firing; static DWORD g_together_until;   /* a trigger fired with the other player: their scene plays here too */
static volatile int g_seen_dirty;   /* set on the network thread, saved on the game thread */
static EvtPkt g_evq[16]; static int g_evq_from[16]; static int g_evn;
static u32 g_evt_seq;
static void evt_send(u8 kind, const char* name) {
    EvtPkt e = { EVT_MAGIC, ++g_evt_seq, kind, {0} };
    snprintf(e.name, sizeof e.name, "%s", name);
    for (int i = 0; i < 3; i++) net_send((const char*)&e, sizeof e);
}

/* room rules from the host: every second and 3 times on a change (rev) */
#pragma pack(push, 1)
typedef struct { u32 magic, rev; u8 ff, fk, sb, si; char host[17]; u8 dm, tp, sc; } RoomPkt;
#pragma pack(pop)
#define ROOM_MAGIC 0x52434D44u /* "DMCR" */
static RoomPkt g_room_in; static volatile LONG g_room_new; static DWORD g_room_tick;
/* chat: sent 3 times, de-duplicated by seq */
#pragma pack(push, 1)
typedef struct { u32 magic, seq; u8 slot; char name[17]; char text[101]; } ChatPkt;
#pragma pack(pop)
#define CHAT_MAGIC 0x54434D44u /* "DMCT" */
static u32 g_chat_seq;
static void chat_add(const char* name, int slot, const char* text);
/* muted players (setting muted=name,name): their chat lines are not shown. Read on the game thread, changed from the tab. */
static SRWLOCK g_mute_lk = SRWLOCK_INIT; static char g_muted[16][17]; static int g_nmuted;
static int is_muted(const char* name) {
    int r = 0; AcquireSRWLockShared(&g_mute_lk);
    for (int i = 0; i < g_nmuted && !r; i++) r = !strcmp(g_muted[i], name);
    ReleaseSRWLockShared(&g_mute_lk); return r;
}
static void mute_set(const char* name, int on) {
    char v[16 * 18] = ""; size_t o = 0;
    AcquireSRWLockExclusive(&g_mute_lk);
    int i = 0; while (i < g_nmuted && strcmp(g_muted[i], name)) i++;
    if (on && i == g_nmuted && g_nmuted < 16) snprintf(g_muted[g_nmuted++], 17, "%s", name);
    if (!on && i < g_nmuted) { memmove(g_muted[i], g_muted[i + 1], (g_nmuted - i - 1) * 17); g_nmuted--; }
    for (int k = 0; k < g_nmuted; k++) o += snprintf(v + o, sizeof v - o, "%s%s", k ? "," : "", g_muted[k]);
    ReleaseSRWLockExclusive(&g_mute_lk);
    A->setting_set("muted", v);
}
static void mutes_load(void) {
    char v[16 * 18]; snprintf(v, sizeof v, "%s", A->setting_get("muted", ""));
    AcquireSRWLockExclusive(&g_mute_lk); g_nmuted = 0;
    for (char* e = strtok(v, ","); e && g_nmuted < 16; e = strtok(0, ",")) if (*e) snprintf(g_muted[g_nmuted++], 17, "%s", e);
    ReleaseSRWLockExclusive(&g_mute_lk);
}

static int enemy_rx(const char* buf, int n);
static u32 g_evt_last[MAXPL], g_chat_last[MAXPL];
static void peer_gone(int id) {   /* their puppets go at the next frame (peer_frame) */
    g_evt_last[id] = 0; g_chat_last[id] = 0;
    g_have_remote_[id] = 0; g_misn_[id] = 0; g_shotn_[id] = 0; g_mis_last_in_[id] = 0; g_shot_last_in_[id] = 0;
    if (id == g_focus) g_focus = -1;
}
static void focus_pick(void) {
    int f = -1; for (int i = 0; i < MAXPL && f < 0; i++) if (g_mem[i].used && i != g_my_id) f = i;
    if (f != g_focus) { if (g_focus >= 0) logf_("session: enemies now follow player %d", f); g_focus = f; }
}
/* ---- LAN discovery. A joiner on the Connection page (not connected) asks every address .1-.254 of each of its
   networks (as a /24), and the network's broadcast address, on UDP 27100 (and on its port setting when different);
   a host answers with its name, players and whether it is in a game. Hosts answer only private addresses (LAN). ---- */
#pragma pack(push, 1)
typedef struct { u32 magic, nonce; u16 proto, pad; } LanAsk;
typedef struct { u32 magic, nonce, server; u16 port, proto; u8 players, maxp, ingame, pad; char name[17]; } LanAns;
#pragma pack(pop)
#define LANASK_MAGIC 0x44434D44u /* "DMCD" */
#define LANANS_MAGIC 0x48434D44u /* "DMCH" */
#define LAN_PORT 27100
#define LAN_PROTO 1
#define MAXLAN 8
typedef struct { u32 ip, server; u16 port; u8 players, maxp, ingame, net; char name[17]; DWORD seen; } LanServer;
static SRWLOCK g_ui = SRWLOCK_INIT;       /* what the render thread (tab, HUD) and the game thread share */
static int g_my_ingame;                   /* game thread: this game is in play (the host tells the LAN) */
static u32 g_server_id;                   /* this game's server, so one host reached on two networks shows once */
static volatile DWORD g_lan_view;         /* render thread: when the list was last on screen */
static LanServer g_lan_ui[MAXLAN]; static int g_nlan_ui; static char g_lan_nets[64];   /* under g_ui: for the tab */
static int ip_private(u32 ip_n) {
    u32 a = ntohl(ip_n);
    return (a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 24) == 127 || (a >> 16) == 0xA9FE;
}
static void lan_answer(const LanAsk* q, const struct sockaddr_in* from) {   /* host, network poll */
    static DWORD t0; static int sent;
    if (g_net != NET_HOST || q->proto != LAN_PROTO || !ip_private(from->sin_addr.s_addr)) return;
    DWORD now = GetTickCount(); if (now - t0 > 1000) { t0 = now; sent = 0; }
    if (++sent > 32) return;   /* a flood gets nothing */
    if (!g_server_id) g_server_id = (GetTickCount() ^ (GetCurrentProcessId() * 2654435761u)) | 1;
    LanAns a; memset(&a, 0, sizeof a); a.magic = LANANS_MAGIC; a.nonce = q->nonce; a.server = g_server_id;
    a.port = (u16)g_port; a.proto = LAN_PROTO; a.players = (u8)(others() + 1); a.maxp = MAXPL; a.ingame = (u8)g_my_ingame;
    snprintf(a.name, sizeof a.name, "%s", g_name);
    raw_send(&a, sizeof a, from);
}
/* this machine's networks, one address each by /24: the one with the default route first, no loopback or link-local */
static int lan_nets(u32* out, int max) {
    u32 all[16]; int n = 0, k = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);   /* a UDP "connect" picks the route and sends nothing */
    if (s != INVALID_SOCKET) {
        struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = htonl(0x08080808u);
        struct sockaddr_in me; socklen_t l = sizeof me;
        if (!connect(s, (struct sockaddr*)&a, sizeof a) && !getsockname(s, (struct sockaddr*)&me, &l)) all[k++] = me.sin_addr.s_addr;
        closesocket(s);
    }
    k += plat_ifaddrs(all + k, 16 - k);
    for (int i = 0; i < k && n < max; i++) {
        u32 h = ntohl(all[i]);
        if (!h || (h >> 24) == 127 || (h >> 16) == 0xA9FE) continue;
        int dup = 0; for (int j = 0; j < n; j++) dup |= (ntohl(out[j]) >> 8) == (h >> 8);
        if (!dup) out[n++] = all[i];
    }
    return n;
}
static void lan_frame(void) {   /* game thread, every frame */
    static SOCKET sk = INVALID_SOCKET; static LanServer srv[MAXLAN]; static int ns;
    static u32 nets[4], nonce; static int nnet, next = -1; static DWORD sweep_t;
    DWORD now = GetTickCount();
    if (g_net != NET_OFF || g_host || now - g_lan_view > 1500) {   /* the list is not on screen: no traffic */
        if (sk != INVALID_SOCKET) { closesocket(sk); sk = INVALID_SOCKET; next = -1; ns = 0; logv_("lan: stopped looking"); }
        return;
    }
    if (sk == INVALID_SOCKET) {
        WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
        sk = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (sk == INVALID_SOCKET) return;
        u_long nb = 1; ioctlsocket(sk, FIONBIO, &nb);
        int yes = 1; setsockopt(sk, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof yes);
        sweep_t = now - 60000; ns = 0;
    }
    if (next < 0 && now - sweep_t >= 4000) {   /* a new sweep every 4 s */
        nnet = lan_nets(nets, 4); next = 0; sweep_t = now; nonce = now | 1;
        char t[64] = ""; size_t o = 0;
        for (int i = 0; i < nnet && o < sizeof t - 20; i++) { u32 h = ntohl(nets[i]); o += snprintf(t + o, sizeof t - o, "%s%u.%u.%u.x", i ? ", " : "", h >> 24, (h >> 16) & 255, (h >> 8) & 255); }
        AcquireSRWLockExclusive(&g_ui); snprintf(g_lan_nets, sizeof g_lan_nets, "%s", t); ReleaseSRWLockExclusive(&g_ui);
        static char last[64]; if (strcmp(last, t)) { snprintf(last, sizeof last, "%s", t); logf_("lan: looking for servers on %s", t[0] ? t : "(no network)"); }
    }
    if (next >= 0) {   /* 64 addresses a frame: .1-.254, then .255 (broadcast) */
        LanAsk q; memset(&q, 0, sizeof q); q.magic = LANASK_MAGIC; q.nonce = nonce; q.proto = LAN_PROTO;
        for (int k = 0; k < 64; k++, next++) {
            int ni = next / 255, host = next % 255 + 1;
            if (ni >= nnet) { next = -1; break; }
            struct sockaddr_in to; memset(&to, 0, sizeof to); to.sin_family = AF_INET;
            to.sin_addr.s_addr = htonl((ntohl(nets[ni]) & 0xFFFFFF00u) | (u32)host);
            to.sin_port = htons(LAN_PORT); sendto(sk, (const char*)&q, sizeof q, 0, (struct sockaddr*)&to, sizeof to);
            if (g_port != LAN_PORT && g_port > 0 && g_port < 65536) { to.sin_port = htons((u_short)g_port); sendto(sk, (const char*)&q, sizeof q, 0, (struct sockaddr*)&to, sizeof to); }
        }
    }
    int changed = 0;
    { char b[256]; struct sockaddr_in from; socklen_t fl = sizeof from; int n;
      while ((n = recvfrom(sk, b, sizeof b, 0, (struct sockaddr*)&from, &fl)) > 0) {
        fl = sizeof from;
        LanAns* a = (LanAns*)b;
        if (n != sizeof(LanAns) || a->magic != LANANS_MAGIC || a->proto != LAN_PROTO || !a->server) continue;
        u8 net = 255; for (int i = 0; i < nnet; i++) if ((ntohl(nets[i]) >> 8) == (ntohl(from.sin_addr.s_addr) >> 8)) net = (u8)i;
        int k = -1; for (int i = 0; i < ns; i++) if (srv[i].server == a->server) k = i;
        if (k < 0) { if (ns >= MAXLAN) continue; k = ns++; srv[k].net = 255; logf_("lan: found %.16s's server at %s:%u", a->name, ip_str(from.sin_addr.s_addr), a->port); }
        LanServer* e = &srv[k];
        if (net <= e->net) { e->ip = from.sin_addr.s_addr; e->net = net; }   /* reached on several networks: the main one */
        e->server = a->server; e->port = a->port; e->players = a->players; e->maxp = a->maxp; e->ingame = a->ingame;
        snprintf(e->name, sizeof e->name, "%.16s", a->name); e->seen = now; changed = 1;
      } }
    for (int i = 0; i < ns; i++) if (now - srv[i].seen > 10000) { logf_("lan: %s's server is gone", srv[i].name); srv[i--] = srv[--ns]; changed = 1; }
    static int published = -1;
    if (changed || published != ns) {
        LanServer v[MAXLAN]; memcpy(v, srv, sizeof v);
        for (int i = 1; i < ns; i++) for (int j = i; j > 0 && strcmp(v[j - 1].name, v[j].name) > 0; j--) { LanServer t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
        AcquireSRWLockExclusive(&g_ui); memcpy(g_lan_ui, v, sizeof v); g_nlan_ui = ns; ReleaseSRWLockExclusive(&g_ui);
        published = ns;
    }
}

static void net_poll(void) {
    union { StatePkt s; EvtPkt e; char raw[2048]; } u; StatePkt p; int n;
    char buf[2048 + sizeof(WireHdr)];
    struct sockaddr_in from; socklen_t fl = sizeof from;
    if (g_sock == INVALID_SOCKET) return;
    while ((n = recvfrom(g_sock, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl)) > 0) {
        fl = sizeof from;
        if (n == sizeof(LanAsk) && ((LanAsk*)buf)->magic == LANASK_MAGIC) { lan_answer((LanAsk*)buf, &from); continue; }
        if (n == sizeof(CtlPkt) && ((CtlPkt*)buf)->magic == CTL_MAGIC) { ctl_rx((CtlPkt*)buf, &from); continue; }
        /* only the session's players: nobody else gets in without being welcomed */
        int id = wire_rx(buf, n, &from); if (id < 0) continue;
        n -= (int)sizeof(WireHdr); memcpy(&u, buf + sizeof(WireHdr), n);
        g_rx_from = id;
        if (n == sizeof(SaveReqPkt) && ((SaveReqPkt*)&u)->magic == SAVEREQ_MAGIC) { if (g_net == NET_HOST && id > 0) { g_svh_req[id] = *(SaveReqPkt*)&u; g_svh_reqd[id] = 1; } continue; }
        if (n == sizeof(SaveChunkPkt) && ((SaveChunkPkt*)&u)->magic == SAVECHUNK_MAGIC) { if (g_net == NET_JOIN && id == 0) sv_chunk_rx((SaveChunkPkt*)&u); continue; }
        if (n == sizeof(ColorPkt) && ((ColorPkt*)&u)->magic == COLOR_MAGIC) { col_rx((ColorPkt*)&u, id); continue; }
        if (n == sizeof(RosterPkt) && ((RosterPkt*)&u)->magic == ROSTER_MAGIC) { if (g_net == NET_JOIN && id == 0) { roster_rx((RosterPkt*)&u); focus_pick(); } continue; }
        if (n == sizeof(ChatPkt) && ((ChatPkt*)&u)->magic == CHAT_MAGIC) {
            ChatPkt* cp = (ChatPkt*)&u;
            if (cp->seq != g_chat_last[id]) {
                g_chat_last[id] = cp->seq; cp->name[16] = 0; cp->text[100] = 0;
                int m = is_muted(cp->name);
                if (!m) chat_add(cp->name, cp->slot, cp->text);
                logf_("chat: %s: %s%s", cp->name, cp->text, m ? " (muted)" : "");
            }
            continue;
        }
        if (n == sizeof(EvtPkt) && u.e.magic == EVT_MAGIC) {   /* doors, triggers, deaths: from every player */
            if (u.e.seq != g_evt_last[id]) {   /* the 3 copies share a seq; a restarted player starts again at 1 */
                g_evt_last[id] = u.e.seq;
                u.e.name[47] = 0;
                if (u.e.kind == EVT_DEATH) { InterlockedExchange(&g_death_from, id); InterlockedExchange(&g_death_in, 1); }
                else if (g_evn < 16) { g_evq_from[g_evn] = id; g_evq[g_evn++] = u.e; }
            }
            continue;
        }
        if (n == sizeof(StatePkt) && u.s.magic == MAGIC) {   /* names and colours for the lobby, from every player */
            Member* m = &g_mem[id];
            if (m->used) {
                snprintf(m->name, sizeof m->name, "%.16s", u.s.name);
                if (g_net == NET_HOST && !m->slot) {   /* new: their colour when free, else the first free one */
                    me_member();
                    int want = u.s.slot >= 1 && u.s.slot <= 4 ? u.s.slot : 1;
                    m->slot = (u8)(col_owner(want, id) < 0 ? want : col_free(id)); g_roster_tick = 0;
                    logf_("colour: %s is %s%s", m->name, COL_NAME[m->slot], m->slot != want ? " (theirs was taken)" : "");
                }
            }
        }
        focus_pick();
        g_pi = id;
        if (id == g_my_id) continue;
        if (enemy_rx(u.raw, n)) { if (id != g_focus) { /* stage 3: enemies of every player */ } continue; }
        if (n == sizeof(MissilePkt) && ((MissilePkt*)&u)->magic == MISSILE_MAGIC) {
            MissilePkt* mp = (MissilePkt*)&u;
            if (mp->seq != g_mis_last_in && g_misn < 8) { g_mis_last_in = mp->seq; g_misq[g_misn++] = *mp; }
            continue;
        }
        if (n == sizeof(ShotPkt) && ((ShotPkt*)&u)->magic == SHOT_MAGIC) {
            ShotPkt* sp = (ShotPkt*)&u;
            if (sp->seq != g_shot_last_in && g_shotn < 16) { g_shot_last_in = sp->seq; g_shotq[g_shotn++] = *sp; }
            continue;
        }
        if (n == sizeof(RoomPkt) && ((RoomPkt*)&u)->magic == ROOM_MAGIC && id == 0) {
            g_room_in = *(RoomPkt*)&u; g_room_in.host[16] = 0; g_room_tick = GetTickCount(); InterlockedExchange(&g_room_new, 1);
            continue;
        }
        p = u.s;
        if (n == sizeof p && p.magic == MAGIC && (!g_have_remote || (int)(p.seq - g_remote.seq) > 0 ||
                                                   (int)(g_remote.seq - p.seq) > 120)) {   /* far behind: the peer restarted or reloaded */
            if (!g_have_remote) logf_("co-op: %.16s (player %d) connected", p.name, id);
            p.name[16] = 0;
            g_remote = p; g_have_remote = 1; g_remote_tick = GetTickCount();
        }
    }
    pi_focus();
}

/* ---- doors: a door opened in one game opens in the other ----
   State: the door's component with vtable 0x9A71CB0 has u8 +0x50 = 1 while open (found by diffing a door closed /
   opened with CDoorLifeComponent:OpenDoor / closed again). */
/* CDoorLifeComponent (OpenDoor native F_88D5EF4): state machine, current state +1072, state count u32 +1088,
   state pointers inline from +1092; a state's id is u32 +16. OpenDoor switches to the state with id 1 = open.
   The component is recognised by that layout: count 1..12 and the current state one of the listed ones. */
static int gptr(u64 v);
static int door_is_life(u64 cp) {
    u32 n = rd32(cp + 1088); u64 cur = rd64(cp + 1072);
    if (n < 1 || n > 12 || !gptr(cur)) return 0;
    for (u32 i = 0; i < n; i++) if (rd64(cp + 1092 + 8 * i) == cur) return 1;
    return 0;
}
static u8 door_open(u64 cp) { u64 cur = rd64(cp + 1072); return gptr(cur) && rd32(cur + 16) == 1; }
typedef struct { u64 comp, ent, vt; u32 ci; u8 open, locked; DWORD quiet_until; char name[48]; } Door;
/* a checkpoint reload frees the doors and builds new ones in the same scenario: a tracked door still in place has the
   same component (same vtable) in the same slot of its entity */
static int door_alive(const Door* d) {
    return gptr(d->ent) && gptr(d->comp) && rd64(d->comp) == d->vt && rd32(d->ent + 0xB0) > d->ci &&
           rd64(rd64(d->ent + 0xA0) + 8ull * d->ci) == d->comp;
}
static Door g_doors[64]; static int g_ndoors; static u64 g_doors_scn; static int g_doors_tried;

static void locked_restore(CPU* c, Scratch* s);
static void doors_scan(CPU* c, Scratch* s, u64 G) {
    static char out[4096];
    g_ndoors = 0; g_doors_scn = rd64(G + 0x608);
    lua_eval(c, s, "local t={} for n,cc in pairs(Game.GetEntities()) do if string.sub(cc,1,4)=='door' then "
                   "t[#t+1]=n end end return table.concat(t,'\\n')", out, sizeof out);
    for (char* l = strtok(out, "\n"); l && g_ndoors < 64; l = strtok(0, "\n")) {
        u64 e = find_entity(c, s, G, l);
        if (!e) continue;
        u32 nc = rd32(e + 0xB0); if (nc > 64) nc = 64;
        for (u32 i = 0; i < nc; i++) {
            u64 cp = rd64(rd64(e + 0xA0) + 8 * i);
            if (cp && door_is_life(cp)) {
                Door* d = &g_doors[g_ndoors++];
                d->comp = cp; d->ent = e; d->vt = rd64(cp); d->ci = i; d->open = door_open(cp); d->locked = 0; d->quiet_until = 0;
                snprintf(d->name, sizeof d->name, "%s", l);
                break;
            }
        }
    }
    logf_("doors: %d tracked in this scenario", g_ndoors);
    locked_restore(c, s);
}

/* coop_doortrace.txt = door name: every 6 frames for 8 s write all components' first 0x100 bytes to coop_doortrace_out.txt */
static void door_trace(CPU* c, Scratch* s, u64 G) {
    static u64 ent; static int left; static FILE* out;
    char path[MAX_PATH]; GetModuleFileNameA(0, path, MAX_PATH);
    char* sl = strrchr(path, PLAT_SEP); if (!sl) return;
    strcpy(sl + 1, "coop_doortrace.txt");
    if (!left && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        FILE* q = fopen(path, "rb"); char nm[128] = {0};
        if (q) { size_t n = fread(nm, 1, sizeof nm - 1, q); fclose(q); while (n && (nm[n-1] == '\n' || nm[n-1] == '\r')) nm[--n] = 0; }
        DeleteFileA(path);
        ent = find_entity(c, s, G, nm);
        strcpy(sl + 1, "coop_doortrace_out.txt");
        if (ent) { out = fopen(path, "w"); left = 80; }
    }
    if (!left || !out) return;
    static unsigned tick; if (tick++ % 6) return;
    u32 nc = rd32(ent + 0xB0); if (nc > 32) nc = 32;
    fprintf(out, "T %lu\n", (unsigned long)GetTickCount());
    for (u32 i = 0; i < nc; i++) {
        u64 cp = rd64(rd64(ent + 0xA0) + 8 * i);
        fprintf(out, "%u %llx", i, (unsigned long long)rd64(cp));
        for (int o = 0x20; o < 0x100; o += 4) fprintf(out, " %08x", rd32(cp + o));
        fprintf(out, "\n");
    }
    if (--left == 0) { fclose(out); out = 0; }
}

/* ---- scene lock: while another player is in a scripted scene (cutscene), the doors between this player and them stay
   closed and locked (the game's own CDoorLifeComponent LockDoor / UnLockDoor, the locked look included), so nobody walks
   into the middle of it, nor their puppet in the scene player's game. A door is "between" when it is near this player
   and the scene player is on its far side (left/right; above/below for a hatch). Checked twice a second. */
static void ov_note(const char* fmt, ...);
static u32 room_now(CPU* c, Scratch* s);
static DWORD g_my_scene_end; static int g_my_scene;
static void scene_skip(CPU* c, Scratch* s, const char* cut);
/* the doors this module locked, in mods/coop/locked_doors.txt: a reload or a closed game leaves no door locked for good
   (they are unlocked at the next scan; the game's own locked doors are never touched) */
static void locked_save(void) {
    char path[MAX_PATH]; snprintf(path, sizeof path, "%slocked_doors.txt", A->mod_dir);
    FILE* f = fopen(path, "w"); if (!f) return;
    for (int k = 0; k < g_ndoors; k++) if (g_doors[k].locked) fprintf(f, "%s\n", g_doors[k].name);
    fclose(f);
}
static void door_lua(CPU* c, Scratch* s, const char* name, const char* body);
static void locked_restore(CPU* c, Scratch* s) {
    char path[MAX_PATH]; snprintf(path, sizeof path, "%slocked_doors.txt", A->mod_dir);
    FILE* f = fopen(path, "r"); if (!f) return;
    char l[64];
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        for (int k = 0; k < g_ndoors; k++) if (l[0] && !strcmp(g_doors[k].name, l)) { door_lua(c, s, l, "L:UnLockDoor()"); logf_("scene lock: %s unlocked (left locked before)", l); }
    }
    fclose(f); remove(path);
}
/* cutscenes another player already played (this session): skipped here with the game's own skip (ForceSkipCutscene
   applies the scene's end state, so its script goes on as after watching it) */
static char g_seen_cut[64][32]; static int g_nseen_cut;
/* what the other players already played (cutscenes, triggers) is kept in a file, so a module reload (hot reload while
   the game runs) does not forget it; a file from another game process (an earlier run) is ignored */
static void seen_save(void); static void seen_load(void);
static void seen_cut_note(const char* name) {
    if (!name[0]) return;
    for (int i = 0; i < g_nseen_cut; i++) if (!strcmp(g_seen_cut[i], name)) return;
    if (g_nseen_cut < 64) { snprintf(g_seen_cut[g_nseen_cut++], 32, "%s", name); logf_("scene: %s played the cutscene %s", g_remote.name, name); seen_save(); }
}
/* tutorials (a cutscene or trigger with "tuto" in its name): each game runs its own, start to end. Sharing them
   (skipping one another player already did, or firing theirs here) left the tutorial's enemy waiting forever */
static int is_tutorial(const char* n) { return n && (strstr(n, "tuto") || strstr(n, "Tuto") || strstr(n, "TUTO")); }
static void scene_skip(CPU* c, Scratch* s, const char* cut) {
    /* the game ignores a skip asked for in a scene's first moments: while a watched scene plays, the skip is asked
       for again 4 times a second, with the game's "skip cutscenes" switch on (off again when the scene is over) */
    static char last[32], noted[32]; static int armed, tries, loaded;
    if (!loaded) { loaded = 1; seen_load(); }
    if (g_seen_dirty) { g_seen_dirty = 0; seen_save(); }
    for (int i = 0; i < MAXPL; i++) if (g_have_remote_[i]) { int k = g_pi; g_pi = i; seen_cut_note(g_remote.cut); g_pi = k; }
    { int on = cut[0] != 0; if (g_my_scene && !on) g_my_scene_end = GetTickCount(); g_my_scene = on; }
    if (strcmp(cut, last)) { if (cut[0]) logf_("scene: cutscene %s here", cut); snprintf(last, sizeof last, "%s", cut); tries = 0; }
    if (!cut[0]) {
        if (armed) { char o[32]; lua_eval(c, s, "pcall(Game.SetForceSkipCutscenes,false) return \"off\"", o, sizeof o); armed = 0; logf_("scene: skip switch off"); }
        noted[0] = 0; return;
    }
    if (is_tutorial(cut)) return;   /* a tutorial is every player's own: never skipped (its enemy waits for it) */
    int seen = 0;
    for (int i = 0; i < g_nseen_cut; i++) if (!strcmp(g_seen_cut[i], cut)) { seen = 1; break; }
    {   /* started together (a trigger fired with the other player, or they are in this very cutscene): watched together */
        static char together[32];
        int in_it = 0; for (int i = 0; i < MAXPL; i++) if (g_have_remote_[i] && !strcmp(g_remote_[i].cut, cut)) { in_it = 1; g_pi = i; }
        if (tries == 0 && strcmp(together, cut) && ((g_together_until && (int)(GetTickCount() - g_together_until) < 0) || in_it))
            { snprintf(together, sizeof together, "%s", cut); logf_("scene: %s plays here together with %s", cut, g_remote.name); }
        if (!strcmp(together, cut)) return;
    }
    if (!seen) return;
    char o[64]; lua_eval(c, s, "pcall(Game.SetForceSkipCutscenes,true) local ok,e=pcall(Game.ForceSkipCutscene) return tostring(ok)..\" \"..tostring(e)", o, sizeof o);
    armed = 1; tries++;
    if (strcmp(noted, cut)) {
        snprintf(noted, sizeof noted, "%s", cut);
        logf_("scene: skipping %s (already played by %s) -> %s", cut, g_remote.name, o);
        ov_note("Skipping a scene %s already watched", g_remote.name);
    } else if (tries % 20 == 0) logf_("scene: %s still playing after %d skip requests", cut, tries);
}
static void seen_path(char* out, size_t n) { snprintf(out, n, "%sseen_this_run.txt", A->mod_dir); }
static void seen_save(void) {
    char pth[MAX_PATH]; seen_path(pth, sizeof pth);
    FILE* f = fopen(pth, "w"); if (!f) return;
    fprintf(f, "pid %lu\n", (unsigned long)GetCurrentProcessId());
    for (int i = 0; i < g_nseen_cut; i++) fprintf(f, "cut %s\n", g_seen_cut[i]);
    for (int i = 0; i < g_nrtrig; i++) fprintf(f, "trig %s\n", g_rtrig[i]);
    fclose(f);
}
static void seen_load(void) {
    char pth[MAX_PATH], ln[96]; seen_path(pth, sizeof pth);
    FILE* f = fopen(pth, "r"); if (!f) return;
    int ok = 0, nc = 0, nt = 0;
    while (fgets(ln, sizeof ln, f)) {
        ln[strcspn(ln, "\r\n")] = 0;
        if (!strncmp(ln, "pid ", 4)) ok = strtoul(ln + 4, 0, 10) == GetCurrentProcessId();
        else if (ok && !strncmp(ln, "cut ", 4) && g_nseen_cut < 64) { snprintf(g_seen_cut[g_nseen_cut++], 32, "%s", ln + 4); nc++; }
        else if (ok && !strncmp(ln, "trig ", 5) && g_nrtrig < 128) { snprintf(g_rtrig[g_nrtrig++], 48, "%s", ln + 5); nt++; }
    }
    fclose(f);
    if (nc || nt) logf_("scene: kept from before the reload: %d cutscenes, %d triggers the other player played", nc, nt);
}
static int door_toward(u64 e, float mx, float my, float rx, float ry) {
    float dx = rdf(e + E_POS_X), dy = rdf(e + E_POS_Y);
    if ((mx - dx) * (mx - dx) + (my - dy) * (my - dy) > 3500.f * 3500.f) return 0;   /* not near me */
    if (fabsf(mx - dx) < 300.f && fabsf(rx - dx) < 3000.f) return (my - dy) * (ry - dy) < 0;   /* a hatch: above / below */
    return (mx - dx) * (rx - dx) < 0 && fabsf(ry - dy) < 3000.f && fabsf(rx - dx) < 9000.f;
}
static void door_lua(CPU* c, Scratch* s, const char* name, const char* body) {
    char lua[256], out[96];
    snprintf(lua, sizeof lua, "local L=Game.GetActor([[%s]]).LIFE %s return \"ok\"", name, body);
    lua_eval(c, s, lua, out, sizeof out);
    if (strcmp(out, "ok")) logf_("scene lock: %s on %s -> %s", body, name, out);
}
static void scene_lock(CPU* c, Scratch* s) {
    static u32 tk; if (tk++ % 30) return;
    u64 me = g_local_ent;
    static DWORD scene_end[MAXPL];   /* the lock holds 10 s past the cutscene: the scripted moments right after it (a tutorial) */
    int on[MAXPL] = { 0 }, who = -1;
    for (int i = 0; i < MAXPL; i++) {
        g_pi = i;
        if (g_have_remote && g_remote.scene) scene_end[i] = GetTickCount();
        int in_scene = g_have_remote && (g_remote.scene || (scene_end[i] && GetTickCount() - scene_end[i] < 10000));
        if (g_have_remote && g_remote.scene && is_tutorial(g_remote.cut)) in_scene = 0;   /* their tutorial: nothing to keep out of */
        on[i] = me && g_have_remote && GetTickCount() - g_remote_tick < 1500 && g_remote.ingame && in_scene &&
                !(g_remote.room && g_remote.room == room_now(c, s));   /* same room: they were both there when it began */
    }
    float mx = me ? rdf(me + E_POS_X) : 0, my = me ? rdf(me + E_POS_Y) : 0;
    int nlocked = 0;
    for (int k = 0; k < g_ndoors; k++) {
        Door* d = &g_doors[k];
        int want = 0;
        for (int i = 0; i < MAXPL && !want; i++) if (on[i] && door_toward(d->ent, mx, my, g_remote_[i].x, g_remote_[i].y)) { want = 1; who = i; }
        if (who >= 0) g_pi = who;
        if (want && !d->locked) {
            door_lua(c, s, d->name, door_open(d->comp) ? "L:CloseDoor() L:LockDoor()" : "L:LockDoor()");
            d->locked = 1; locked_save(); logf_("scene lock: %s locked (%s is in a scene %s)", d->name, g_remote.name, g_remote.cut);
        } else if (!want && d->locked) {
            door_lua(c, s, d->name, "L:UnLockDoor()");
            d->locked = 0; locked_save(); logf_("scene lock: %s unlocked", d->name);
        }
        nlocked += d->locked;
    }
    static int was; static char was_who[17];
    if (nlocked && !was) { snprintf(was_who, sizeof was_who, "%s", g_remote.name); ov_note("%s is in a cutscene ahead: the door opens when it ends", was_who); }
    if (!nlocked && was) ov_note("%s is back in control: the way is open", was_who);
    was = nlocked > 0;
    pi_focus();
}
static void doors_frame(CPU* c, Scratch* s, u64 G, int ingame) {
    if (ingame) door_trace(c, s, G);
    if (!ingame) { g_ndoors = 0; g_doors_scn = 0; g_doors_tried = 0; g_evn = 0; return; }
    if (rd64(G + 0x608) != g_doors_scn || !g_ndoors) { if (++g_doors_tried % 30 == 1) doors_scan(c, s, G); }
    for (int k = 0; k < g_ndoors; k++) if (!door_alive(&g_doors[k])) {   /* reloaded (checkpoint): find them again */
        logf_("doors: %s is gone (reload?) - scanning again", g_doors[k].name);
        g_ndoors = 0; g_doors_scn = 0; g_doors_tried = 0; break;
    }
    DWORD now = GetTickCount();
    for (int i = 0; i < g_evn; i++) {           /* the peer opened a door */
        if (g_evq[i].kind != EVT_DOOR_OPEN) continue;
        for (int k = 0; k < g_ndoors; k++) if (!strcmp(g_doors[k].name, g_evq[i].name)) {
            g_doors[k].quiet_until = now + 8000;   /* this opening is not ours: do not send it back */
            char lua[200], out[128];
            snprintf(lua, sizeof lua, "return tostring(Game.GetActor([[%s]]).LIFE:OpenDoor(true, true))", g_evq[i].name);
            lua_eval(c, s, lua, out, sizeof out);
            logf_("doors: peer opened %s -> %s", g_evq[i].name, out);
        }
    }
    g_evn = 0;
    scene_lock(c, s);
    for (int k = 0; k < g_ndoors; k++) {
        u8 o = door_open(g_doors[k].comp);
        if (o && !g_doors[k].open && (int)(now - g_doors[k].quiet_until) > 0) {
            evt_send(EVT_DOOR_OPEN, g_doors[k].name);
            g_doors[k].quiet_until = now + 8000;   /* one event per opening cycle */
            logf_("doors: opened %s here, sent", g_doors[k].name);
        }
        g_doors[k].open = o;
    }
}

/* ---- animation (F_917B690, F_917FB48, F_8C9AF74, F_8B9161C) ----
   anim = *(entity+0x220); P = *(anim+0x40); layers: count u32 P+0xD8, name CRCs u64[] *(P+0xD0), holders ptr[] *(P+0xC8);
   inst = *(*(holder+0x70)+0x28) (CActionInstance, may be 0); def = *(inst+0x10); action name CRC = *(def-8);
   time = float inst+0x64. Playing: F_917B690(anim, actionCrc, layerCrc, u32* flags, blend*, ctx, u32* mask). */
#define FN_PLAYACTION 0x917B690ull
#define FN_SETTIME    0x8C9AF74ull   /* (inst, w1=1, w2=1, s0 time) */
#define BLEND_DEFAULT 0x9650958ull
#define GOT_ACTCTX    0x9CD58A0ull
#define ACT_MASK      0x9D5CCB8ull
static u64 anim_inst(u64 ent, int i, u64* layer) {
    u64 an = rd64(ent + 0x220), P = an ? rd64(an + 0x40) : 0;
    if (!P || (u32)i >= rd32(P + 0xD8)) return 0;
    if (layer) *layer = rd64(rd64(P + 0xD0) + 8 * i);
    u64 h = rd64(rd64(P + 0xC8) + 8 * i), l = h ? rd64(h + 0x70) : 0;
    return l ? rd64(l + 0x28) : 0;
}
static int anim_layers(u64 ent) {
    u64 an = rd64(ent + 0x220), P = an ? rd64(an + 0x40) : 0;
    return P ? (int)rd32(P + 0xD8) : 0;
}
static u64 inst_action(u64 inst) { u64 d = inst ? rd64(inst + 0x10) : 0; return d ? rd64(d - 8) : 0; }

static void anim_read(u64 ent, StatePkt* p) {
    int n = anim_layers(ent); if (n > 4) n = 4;
    p->nlayers = (u8)n;
    for (int i = 0; i < n; i++) {
        u64 inst = anim_inst(ent, i, &p->anim[i].layer);
        p->anim[i].action = inst_action(inst);
        p->anim[i].time = inst ? rdf(inst + 0x64) : 0;
    }
}

/* free aim (F_8718E2C = CSamusAnimationComponent vtable +0x168, run by the animation update even with AIM off):
   aim = *(entity+0x2B0); angle = aim+0x2B8 when the aim state *(aim+0x50)->+0x10 is 2 or 3, else aim+0x340 (radians,
   smoothed); it sets the animation property "Angle" and the aim actions (CSamusAimAngToFrameAction) pick the frame
   from it. On the puppet: write the angle to +0x340, +0x2B8 and +0x33C, and copy anim+0x530 (clamp/blend branch). */
static void aim_read(u64 ent, StatePkt* p) {
    u64 aim = rd64(ent + 0x2B0), an = rd64(ent + 0x220);
    if (aim) {
        u64 st = rd64(aim + 0x50); u32 k = st ? rd32(st + 0x10) : 0;
        p->aim_angle = (k == 2 || k == 3) ? rdf(aim + 0x2B8) : rdf(aim + 0x340);
        p->aim_st = (u8)k;
        p->laser = *(u8*)(M + aim + 0x528);
        if (p->laser) {
            memcpy(p->laser_col, M + aim + 0x958, sizeof p->laser_col);
            memcpy(p->laser_seg, M + aim + 0x4F8, sizeof p->laser_seg);
            u64 L = rd64(aim + 0x4F0);
            if (L) { memcpy(p->laser_mtx, M + L + 0x40, sizeof p->laser_mtx); memcpy(p->laser_pos, M + L + 0xC0, sizeof p->laser_pos); }
        }
    }
    p->anim_state = an ? rd32(an + 0x530) : 0;
}
static void aim_apply(u64 pup, const StatePkt* r) {
    u64 aim = rd64(pup + 0x2B0), an = rd64(pup + 0x220);
    if (aim) {
        *(float*)(M + aim + 0x340) = r->aim_angle;
        *(float*)(M + aim + 0x2B8) = r->aim_angle;
        *(float*)(M + aim + 0x33C) = r->aim_angle;
    }
    if (an) *(u32*)(M + an + 0x530) = r->anim_state;
    /* AIM state machine embedded at aim+0x40: current state +0x50, count u32 +0x60, state pointers inline from +0x64,
       state id u32 +0x10. F_8718E2C clamps the angle to +-90 degrees unless the state is 2 or 3 (free aim / lock), so
       point the puppet's current state at its own state with the remote id. */
    if (aim) {
        u32 want = (r->aim_st == 2 || r->aim_st == 3) ? r->aim_st : 1, n = rd32(aim + 0x60);
        u64 cur = rd64(aim + 0x50);
        if (n <= 8 && (!cur || rd32(cur + 0x10) != want))
            for (u32 i = 0; i < n; i++) { u64 st = rd64(aim + 0x64 + 8 * i); if (st && rd32(st + 0x10) == want) { *(u64*)(M + aim + 0x50) = st; break; } }
    }
}

/* laser sight (F_8352C8C on, F_8348EB4 off; L = *(aim+0x4F0) FX instance; sub-nodes "laser_nm" / "laser_sp" shown
   with F_819E420(*(*(L+0x160)+0x78), u64* crc, bool)). Neither reads the pad or the global player. */
#define FN_LASER_ON  0x8352C8Cull
#define FN_LASER_OFF 0x8348EB4ull
#define FN_FXNODE    0x819E420ull
static u8 g_pup_laser;
static u64 crc64(CPU* c, Scratch* s, const char* str);
/* laser colour (the AIM update F_834FA18 pushes it every frame: L->vt[+0xE0] = F_814C1B4(L, constIdx 0 / 2,
   float rgba*, 1) on the laser FX's materials, and copies it to the light colour aim+0x958). The puppet never runs that
   part (white), and players 2..4 want their own colour: written after the update, each frame the laser is on. */
static void laser_tint(CPU* c, Scratch* s, u64 aim, const float* rgb) {
    u64 L = rd64(aim + 0x4F0);
    if (L < 0x8000000ull || L >= 0x200000000ull) return;
    u64 setc = rd64(rd64(L) + 0xE0);   /* the FX's constant-colour setter (F_814C1B4 or an override): the laser is 0x9A217E8 */
    { static u32 n; if (n++ % 600 == 0) logf_("laser tint: L %llx vt %llx setter %llx rgb %.2f %.2f %.2f", (unsigned long long)L, (unsigned long long)rd64(L), (unsigned long long)setc, rgb[0], rgb[1], rgb[2]); }
    if (setc < 0x8000000ull || setc >= 0x9800000ull) return;
    u64 col = sc_alloc(s, 16); float* f = (float*)(M + col);
    f[0] = rgb[0]; f[1] = rgb[1]; f[2] = rgb[2]; f[3] = 1.f;
    u64 a0[4] = { L, 0, col, 1 }; gcall(c, s, setc, a0, 4, 0, 0, 0);
    u64 a2[4] = { L, 2, col, 1 }; gcall(c, s, setc, a2, 4, 0, 0, 0);
    memcpy(M + aim + 0x958, f, 16);
}
static void laser_apply(CPU* c, Scratch* s, u64 pup, const StatePkt* r) {
    u64 aim = rd64(pup + 0x2B0);
    if (aim && r->laser) {
        memcpy(M + aim + 0x4F8, r->laser_seg, sizeof r->laser_seg);
        u64 L = rd64(aim + 0x4F0);   /* nobody updates the puppet's laser transform (the player's AIM update does): copy it */
        if (L && (r->laser_mtx[3] != 0 || r->laser_mtx[7] != 0)) {
            memcpy(M + L + 0x40, r->laser_mtx, sizeof r->laser_mtx);
            memcpy(M + L + 0xC0, r->laser_pos, sizeof r->laser_pos);
        }
    }
    if (!aim) return;
    /* the laser's light (F_835322C; pooled light *(aim+0x950) from *(*(0x9CD5728)), at the hit point aim+0x504,
       colour aim+0x958, gated by aim+0x528): the AIM update runs it for the player, the puppet needs it called */
    {
        u64 mgr = rd64(rd64(0x9CD5728ull));
        if (r->laser) { memcpy(M + aim + 0x958, r->laser_col, sizeof r->laser_col); laser_tint(c, s, aim, slot_rgb(r->slot)); }
        int have = rd64(aim + 0x950) != 0;
        if (mgr && (have || (r->laser && rd32(mgr + 0x100)))) {
            *(u8*)(M + aim + 0x528) = r->laser ? 1 : 0;
            u64 a1[1] = { aim }; gcall(c, s, 0x835322Cull, a1, 1, 0, 0, 0);
        }
    }
    { u64 L0 = rd64(aim + 0x4F0);   /* the laser's real state, not a remembered flag (survives hot reloads) */
      g_pup_laser = *(u8*)(M + aim + 0x528) || (L0 && *(u8*)(M + L0 + 0x121)); }
    if ((r->laser != 0) == (g_pup_laser != 0)) return;
    u64 a[1] = { aim };
    if (r->laser) {
        gcall(c, s, FN_LASER_ON, a, 1, 0, 0, 0);
        u64 L = rd64(aim + 0x4F0), n1 = L ? rd64(L + 0x160) : 0, node = n1 ? rd64(n1 + 0x78) : 0;
        if (node) {
            const char* nm[2] = { "laser_nm", "laser_sp" };
            for (int i = 0; i < 2; i++) {
                u64 k = sc_alloc(s, 16); *(u64*)(M + k) = crc64(c, s, nm[i]);
                u64 b[3] = { node, k, i == 0 };
                gcall(c, s, FN_FXNODE, b, 3, 0, 0, 0);
            }
        }
        logf_("laser: on, fx %llx node %llx fxcomp %llx", (unsigned long long)L, (unsigned long long)node,
              (unsigned long long)rd64(pup + 0x280));
    } else {
        gcall(c, s, FN_LASER_OFF, a, 1, 0, 0, 0);
        logf_("laser: off");
    }
}

static void anim_apply(CPU* c, Scratch* s, u64 pup, const StatePkt* r) {
    u64 an = rd64(pup + 0x220);
    if (!an || *(u8*)(M + an + 0x4BA)) return;
    int n = anim_layers(pup);
    for (int k = 0; k < r->nlayers && k < 4; k++) {
        if (!r->anim[k].action) continue;
        int i; u64 lname = 0, inst = 0;
        for (i = 0; i < n; i++) { inst = anim_inst(pup, i, &lname); if (lname == r->anim[k].layer) break; }
        if (i == n) continue;
        if (inst_action(inst) != r->anim[k].action) {
            u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = 3;            /* force + restart */
            u64 mk = sc_alloc(s, 16); u32 m = rd32(ACT_MASK); *(u32*)(M + mk) = m ? m : 0xFFFFFFFFu;
            u64 a[7] = { an, r->anim[k].action, r->anim[k].layer, fl, BLEND_DEFAULT, rd64(GOT_ACTCTX), mk };
            gcall(c, s, FN_PLAYACTION, a, 7, 0, 0, 0);
            inst = anim_inst(pup, i, 0);
        }
        if (inst && inst_action(inst) == r->anim[k].action) {
            float d = rdf(inst + 0x64) - r->anim[k].time;
            if (d > g_anim_tol || d < -g_anim_tol) {
                u64 a[3] = { inst, 1, 1 }; float f[1] = { r->anim[k].time };
                gcall(c, s, FN_SETTIME, a, 3, f, 1, 0);
            }
        }
    }
}

/* ---- enemies: each enemy is run by the game of the nearer player; the other game mirrors it ----
   (entity list *(G+0x2638): node+8 entity, node+16 next; enemy = faction *(e+0x268) u32 +0x70 in {2,4} with life
   *(e+0x1B8); life +0x54 current, +0x70 state (2 dead), vt+0x168 SetLife(life, 1, s0), vt+0x180 Kill(life, 1, 0);
   AI *(e+0x240), MOVEMENT *(e+0x218), F_8254A0C(comp, bool) = enable; room = current sub-area *(*[0x9CBF120]+0x3F0))
   Authority: sends its enemies near it. Other: turns its copies' AI and movement off and mirrors position, facing,
   animation, life and death; enemies the authority no longer has (killed earlier) are killed. Damage needs no sync:
   every shot is replayed from the puppet in the other game, so it hits the authority's enemies. */
#define GOT_SUBAREA   0x9CBF120ull
#ifndef FN_ENT_DELETE
#define FN_ENT_DELETE 0x8237C68ull
#endif
#define FN_COMPENABLE 0x8254A0Cull
#define ENEMY_MAGIC   0x4E434D44u /* "DMCN" */
#define EN_PER_PKT    16
#pragma pack(push, 1)
typedef struct { u64 id; float x, y, z, ax, ay, az, life; u8 dead, owned, scripted, nl; struct { u64 layer, action; float time; } anim[2]; } EnemyRec;
typedef struct { u32 magic, seq; u32 room; u32 age_ms; u8 auth, n, part, nparts; float px, py; EnemyRec e[EN_PER_PKT]; } EnemyPkt;
#pragma pack(pop)
#define EN_MAX 96
static EnemyRec g_en_in[EN_MAX]; static DWORD g_en_seen[EN_MAX]; static int g_en_inn;
static signed char g_en_src[EN_MAX];   /* the player whose report g_en_in holds */
static float g_en_vel[EN_MAX][3], g_en_disp[EN_MAX][3]; static u8 g_en_hasdisp[EN_MAX];   /* smoothing on the guest */
/* the authority's enemies */
static u32 g_peer_room, g_peer_age, g_peer_auth; static float g_peer_px, g_peer_py; static DWORD g_peer_room_tick;
static u32 g_room, g_en_seq; static DWORD g_room_enter;
static u64 g_mirrored[EN_MAX]; static int g_nmirrored;   /* local enemies whose AI/movement we turned off */
static int g_en_auth = 1;
static u8 g_local_paused, g_local_cutscene;
/* scripted enemies (in a cutscene / tutorial of this game, or "Tuto" in the name): never synced, each game keeps its
   own copy; the other player's shots end on them without effect */
static u64 g_scr_id[EN_MAX]; static u8 g_scr_temp[EN_MAX]; static int g_nscr;
static u64 g_scr_ent[EN_MAX]; static int g_nscr_ent;
static int scr_has(u64 id) { for (int i = 0; i < g_nscr; i++) if (g_scr_id[i] == id) return 1; return 0; }
/* temp: near me during a cutscene (released 2 s after it ends: most are ordinary enemies that happened to be close);
   not temp: a tutorial enemy ("Tuto" in the name), private for good */
static void scr_add(u64 id, const char* nm, int temp) {
    if (!id) return;
    for (int i = 0; i < g_nscr; i++) if (g_scr_id[i] == id) { if (!temp) g_scr_temp[i] = 0; return; }
    if (g_nscr >= EN_MAX) return;
    g_scr_temp[g_nscr] = (u8)temp; g_scr_id[g_nscr++] = id;
    logf_("enemies: %s is scripted here (private copy%s)", nm ? nm : "?", temp ? " during the cutscene" : "");
}
static void scr_release_temp(void) {
    int n = 0;
    for (int i = g_nscr - 1; i >= 0; i--) if (g_scr_temp[i]) { g_scr_id[i] = g_scr_id[--g_nscr]; g_scr_temp[i] = g_scr_temp[g_nscr]; n++; }
    if (n) logf_("enemies: the cutscene is over: %d enemies near it are synced again", n);
}
static u64 g_killed[EN_MAX]; static int g_nkilled;   /* kill sent once (the death takes a few frames to register) */
static u64 g_hid[EN_MAX]; static int g_nhid;

static int gptr(u64 v) { return v >= 0x8000000ull && v < 0x200000000ull; }
static const char* ent_name(u64 e) { u64 n = rd64(e + 0x30), s = gptr(n) ? rd64(n + 0x10) : 0; return gptr(s) ? (const char*)(M + s) : 0; }
/* E.M.M.I.s: one per zone for everyone. Never a private scripted copy (even after a cutscene they took part in); the
   game that had it first (the elder in the room) runs it until that player leaves the room, the others mirror it;
   reported at any distance; never removed as "killed before I came" */
static int is_emmi_name(const char* n) { return n && (strstr(n, "mmy") || strstr(n, "MMY") || strstr(n, "Emmi") || strstr(n, "EMMI")); }
static u64 ent_id(u64 e) { u64 n = rd64(e + 0x30); return gptr(n) ? rd64(n + 0x30) : 0; }
static int is_enemy(u64 e) {
    u64 fac = rd64(e + 0x268), life = rd64(e + 0x1B8);
    if (!gptr(fac) || !gptr(life)) return 0;
    u32 f = rd32(fac + 0x70); if (f != 2 && f != 4) return 0;
    const char* nm = ent_name(e); return nm && strncmp(nm, "CoopPeer", 8);
}
static u32 room_now(CPU* c, Scratch* s) {   /* Game.GetCurrentSubAreaId() hashed; asked twice a second */
    static u32 h_last; static u32 tick;
    if (tick++ % 30 == 0) {
        char out[128];
        if (lua_eval(c, s, "return tostring(Game.GetCurrentSubAreaId())", out, sizeof out) && strcmp(out, "nil")) {
            u32 h = 2166136261u; for (const char* p = out; *p; p++) h = (h ^ (u8)*p) * 16777619u;
            h_last = h ? h : 1;
        } else h_last = 0;
    }
    return h_last;
}
static int enemy_rx(const char* buf, int n) {
    const EnemyPkt* p = (const EnemyPkt*)buf;
    if (n < (int)offsetof(EnemyPkt, e) || p->magic != ENEMY_MAGIC) return 0;
    /* the room, age and position (which enemies exist) follow one other player; the enemies come from everyone: the
       game that runs an enemy (owned) is the one listened to, and a report from a game that doesn't run it only counts
       while nobody who does has spoken for 300 ms */
    if (g_rx_from == g_focus) {
        g_peer_room = p->room; g_peer_age = p->age_ms; g_peer_auth = p->auth; g_peer_px = p->px; g_peer_py = p->py;
        g_peer_room_tick = GetTickCount();
    } else if (g_focus >= 0 && p->room != g_peer_room) return 1;   /* another room: their enemies are not these */
    for (int i = 0; i < p->n && i < EN_PER_PKT; i++) {
        int k; for (k = 0; k < g_en_inn && g_en_in[k].id != p->e[i].id; k++) ;
        DWORD now = GetTickCount();
        if (k < g_en_inn && g_en_src[k] != g_rx_from && g_en_in[k].owned && !p->e[i].owned && now - g_en_seen[k] < 300) continue;
        if (k < g_en_inn && g_en_src[k] != g_rx_from && g_en_in[k].owned && p->e[i].owned && g_rx_from > g_en_src[k] && now - g_en_seen[k] < 300) continue;   /* two claim it: the lower id is heard */
        if (k == g_en_inn) { if (g_en_inn >= EN_MAX) continue; g_en_inn++; g_en_hasdisp[k] = 0; memset(g_en_vel[k], 0, 12); }
        else if (g_en_src[k] != g_rx_from) { memset(g_en_vel[k], 0, 12); }   /* another game's report: no speed across the switch */
        else {
            DWORD dt = now - g_en_seen[k];
            float d[3] = { p->e[i].x - g_en_in[k].x, p->e[i].y - g_en_in[k].y, p->e[i].z - g_en_in[k].z };
            if (dt >= 8 && dt <= 250) for (int j = 0; j < 3; j++) g_en_vel[k][j] = g_en_vel[k][j] * 0.5f + 0.5f * d[j] * 1000.f / dt;
            else if (dt > 250) memset(g_en_vel[k], 0, 12);
        }
        g_en_in[k] = p->e[i]; g_en_seen[k] = now; g_en_src[k] = (signed char)g_rx_from;
    }
    return 1;
}
static void mirror_off(CPU* c, Scratch* s, u64 e) {   /* the peer runs this enemy: its AI and movement off here */
    for (int i = 0; i < g_nmirrored; i++) if (g_mirrored[i] == e) return;
    if (g_nmirrored >= EN_MAX) return;
    u64 cs[2] = { rd64(e + 0x240), rd64(e + 0x218) };
    for (int i = 0; i < 2; i++) if (gptr(cs[i])) { u64 a[2] = { cs[i], 0 }; gcall(c, s, FN_COMPENABLE, a, 2, 0, 0, 0); }
    g_mirrored[g_nmirrored++] = e;
}
static void mirror_on(CPU* c, Scratch* s, u64 e) {    /* we run it again */
    for (int i = 0; i < g_nmirrored; i++) if (g_mirrored[i] == e) {
        u64 cs[2] = { rd64(e + 0x240), rd64(e + 0x218) };
        for (int j = 0; j < 2; j++) if (gptr(cs[j])) { u64 a[2] = { cs[j], 1 }; gcall(c, s, FN_COMPENABLE, a, 2, 0, 0, 0); }
        g_mirrored[i] = g_mirrored[--g_nmirrored];
        return;
    }
}
/* ownership per enemy: the game of the nearer player runs it (AI, activation, attacks); 300 units of hysteresis */
static u64 g_own_e[EN_MAX]; static u8 g_own_v[EN_MAX]; static int g_nown;
/* is it moving (awake)? position changed in the last second */
static u64 g_mv_e[EN_MAX]; static float g_mv_p[EN_MAX][2]; static DWORD g_mv_t[EN_MAX]; static int g_nmv;
static int enemy_moving(u64 e, float x, float y, DWORD now) {
    int i; for (i = 0; i < g_nmv && g_mv_e[i] != e; i++) ;
    if (i == g_nmv) { if (g_nmv >= EN_MAX) return 0; g_nmv++; g_mv_e[i] = e; g_mv_p[i][0] = x; g_mv_p[i][1] = y; g_mv_t[i] = 0; }
    float dx = x - g_mv_p[i][0], dy = y - g_mv_p[i][1];
    if (dx * dx + dy * dy > 4.f) { g_mv_t[i] = now; g_mv_p[i][0] = x; g_mv_p[i][1] = y; }
    return g_mv_t[i] && now - g_mv_t[i] < 1000;
}
static int own_get(u64 e) { for (int i = 0; i < g_nown; i++) if (g_own_e[i] == e) return g_own_v[i]; return -1; }
static void own_set(u64 e, int v) {
    for (int i = 0; i < g_nown; i++) if (g_own_e[i] == e) { g_own_v[i] = (u8)v; return; }
    if (g_nown < EN_MAX) { g_own_e[g_nown] = e; g_own_v[g_nown++] = (u8)v; }
}
/* drop an entity from every table before it is deleted (a stale pointer here crashed F_8254A0C) */
static void enemy_forget(u64 e) {
    for (int i = 0; i < g_nmirrored; i++) if (g_mirrored[i] == e) { g_mirrored[i] = g_mirrored[--g_nmirrored]; break; }
    for (int i = 0; i < g_nhid; i++) if (g_hid[i] == e) { g_hid[i] = g_hid[--g_nhid]; break; }
    for (int i = 0; i < g_nkilled; i++) if (g_killed[i] == e) { g_killed[i] = g_killed[--g_nkilled]; break; }
    for (int i = 0; i < g_nown; i++) if (g_own_e[i] == e) { g_own_e[i] = g_own_e[g_nown - 1]; g_own_v[i] = g_own_v[g_nown - 1]; g_nown--; break; }
    for (int i = 0; i < g_nmv; i++) if (g_mv_e[i] == e) { g_mv_e[i] = g_mv_e[g_nmv - 1]; g_mv_p[i][0] = g_mv_p[g_nmv - 1][0]; g_mv_p[i][1] = g_mv_p[g_nmv - 1][1]; g_mv_t[i] = g_mv_t[g_nmv - 1]; g_nmv--; break; }
}
static int ent_listed(u64 G, u64 e) {   /* still in the game's entity list? */
    for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) if (rd64(nd + 8) == e) return 1;
    return 0;
}
/* enemies kept invisible while we wait to hear whether they still exist at the peer (no 1 s flicker on entry) */
static void enemy_hide(CPU* c, Scratch* s, u64 e, int hide) {
    int i; for (i = 0; i < g_nhid && g_hid[i] != e; i++) ;
    if (hide == (i < g_nhid)) return;
    if (hide) { if (g_nhid >= EN_MAX) return; g_hid[g_nhid++] = e; } else g_hid[i] = g_hid[--g_nhid];
    u64 a[2] = { e, (u64)!hide }; gcall(c, s, 0x82384FCull, a, 2, 0, 0, 0);
}
static void kill_enemy(CPU* c, Scratch* s, u64 life) {   /* SetLife 0: the normal death */
    u64 a[2] = { life, 1 }; float f0[1] = { 0.f }; gcall(c, s, rd64(rd64(life) + 0x168), a, 2, f0, 1, 0);
}
/* E.M.M.I. probe (temporary): where its visible body's position lives. Finds (x, y) float pairs near its vPos in the
   entity, its components and what their first pointers point at; logs those that move, twice a second */
static u64 g_ep_ent; static u64 g_ep_addr[256]; static char g_ep_tag[256][24]; static float g_ep_last[256][2]; static int g_ep_n;
static void ep_scan(u64 base, int len, const char* tag, float ex, float ey) {
    if (!gptr(base) || IsBadReadPtr(M + base, (UINT_PTR)len)) return;
    for (int o = 0; o + 8 <= len && g_ep_n < 256; o += 4) {
        float x = rdf(base + o), y = rdf(base + o + 4);
        if (x != x || y != y) continue;
        if (fabsf(x - ex) < 8000.f && fabsf(y - ey) < 5000.f && fabsf(x) > 100.f && fabsf(y) > 100.f) {
            g_ep_addr[g_ep_n] = base + o; snprintf(g_ep_tag[g_ep_n], 24, "%s+%x", tag, o);
            g_ep_last[g_ep_n][0] = x; g_ep_last[g_ep_n][1] = y; g_ep_n++;
        }
    }
}
static void emmi_probe(u64 G) {
    static DWORD last; DWORD now = GetTickCount();
    if (now - last < 500) return;
    last = now;
    u64 e = 0;
    for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) { u64 x = rd64(nd + 8); if (gptr(x) && is_enemy(x) && is_emmi_name(ent_name(x))) { e = x; break; } }
    if (!e) { g_ep_ent = 0; return; }
    float ex = rdf(e + E_POS_X), ey = rdf(e + E_POS_Y);
    if (e != g_ep_ent) {
        g_ep_ent = e; g_ep_n = 0;
        ep_scan(e, 0x600, "ent", ex, ey);
        u32 n = rd32(e + 0xB0); if (n > 40) n = 40;
        for (u32 i = 0; i < n; i++) {
            u64 cp = rd64(rd64(e + 0xA0) + 8 * i); char t[24];
            if (!gptr(cp) || IsBadReadPtr(M + cp, 0x800)) continue;
            snprintf(t, sizeof t, "c%u", i); ep_scan(cp, 0x800, t, ex, ey);
            for (int o = 0x30; o < 0x200; o += 8) {
                u64 q = rd64(cp + o); if (!gptr(q) || q == e) continue;
                snprintf(t, sizeof t, "c%u.%x", i, o); ep_scan(q, 0x400, t, ex, ey);
            }
        }
        logf_("emmi: probing %s (vPos %.0f %.0f): %d candidate positions", ent_name(e), ex, ey, g_ep_n);
    }
    char line[1500]; int k = snprintf(line, sizeof line, "emmi: vPos %.0f %.0f |", ex, ey), moved = 0;
    for (int i = 0; i < g_ep_n && k < (int)sizeof line - 60; i++) {
        float x = rdf(g_ep_addr[i]), y = rdf(g_ep_addr[i] + 4);
        if (fabsf(x - g_ep_last[i][0]) > 1.f || fabsf(y - g_ep_last[i][1]) > 1.f) {
            k += snprintf(line + k, sizeof line - k, " %s %.0f,%.0f", g_ep_tag[i], x, y); moved++;
            g_ep_last[i][0] = x; g_ep_last[i][1] = y;
        }
    }
    if (moved) logf_("%s", line);
}
static void enemies_frame(CPU* c, Scratch* s, u64 G, u64 me, int ingame) {
    if (ingame) emmi_probe(G);
    if (!ingame || !me) { g_nhid = 0; g_nmirrored = 0; g_nown = 0; g_nmv = 0; g_en_inn = 0; g_room = 0; return; }
    DWORD now = GetTickCount();
    u32 room = room_now(c, s);
    if (room != g_room) { g_nkilled = 0; g_room = room; g_room_enter = now; g_en_inn = 0; g_nown = 0; g_nmv = 0; }
    u32 age = now - g_room_enter;
    float mx = rdf(me + E_POS_X), my = rdf(me + E_POS_Y);
    int peer_here = g_have_remote && g_remote.ingame && !g_remote.paused && !g_remote.dead && now - g_peer_room_tick < 2000 && g_peer_room == room && room;
    if (g_local_paused && g_local_cutscene)   /* a cutscene / tutorial: enemies near me take part in it */
        for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) {
            u64 e = rd64(nd + 8); if (!gptr(e) || !is_enemy(e)) continue;
            float dx = rdf(e + E_POS_X) - mx, dy = rdf(e + E_POS_Y) - my;
            if (dx * dx + dy * dy < 3000.f * 3000.f && !is_emmi_name(ent_name(e))) scr_add(ent_id(e), ent_name(e), 1);
        }
    {   /* the cutscene's private copies go back to the sync 2 s after it ends */
        static DWORD scene_end; static u8 was;
        int sc = g_local_paused && g_local_cutscene;
        if (was && !sc) scene_end = now;
        if (sc) scene_end = 0;
        was = (u8)sc;
        if (scene_end && now - scene_end > 2000) { scene_end = 0; scr_release_temp(); }
    }
    if (g_local_paused) return;   /* paused / cutscene / tutorial freeze: leave our enemies exactly as the script has them */
    g_nscr_ent = 0;
    /* the elder (longer in the room) decides which enemies still exist; ages within a second: the name decides */
    int dage = (int)(age - g_peer_age);
    int elder = !peer_here || dage > 1000 || (dage >= -1000 && strcmp(g_name, g_remote.name) < 0);

    /* every other player playing in this room: an enemy goes to the game of the nearest one (with one other player
       only, a player next to a third could keep an enemy that the second stood beside: it attacked their puppet) */
    float opx[MAXPL], opy[MAXPL]; int nop = 0;
    for (int i = 0; i < MAXPL; i++) {
        const StatePkt* r = &g_remote_[i];
        if (!pi_fresh(i, 1500) || r->paused || r->dead || !room || r->room != room) continue;
        opx[nop] = r->x; opy[nop] = r->y; nop++;
    }
    if (!nop && peer_here) { opx[0] = g_remote.x; opy[0] = g_remote.y; nop = 1; }   /* an older version: no room in its state */

    EnemyRec all[EN_MAX]; int na = 0, nmine = 0, nmir = 0, nkill = 0;
    static StatePkt tmp;
    for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) {
        u64 e = rd64(nd + 8);
        if (!gptr(e) || !is_enemy(e)) continue;
        u64 id = ent_id(e), life = rd64(e + 0x1B8);
        float ex = rdf(e + E_POS_X), ey = rdf(e + E_POS_Y);
        float dl = (ex - mx) * (ex - mx) + (ey - my) * (ey - my);
        float dr = 1e18f;
        for (int i = 0; i < nop; i++) { float d = (ex - opx[i]) * (ex - opx[i]) + (ey - opy[i]) * (ey - opy[i]); if (d < dr) dr = d; }
        int dead_here = rd32(life + 0x70) == 2;
        int k; for (k = 0; k < g_en_inn && g_en_in[k].id != id; k++) ;
        const EnemyRec* r = k < g_en_inn && now - g_en_seen[k] < 1500 ? &g_en_in[k] : 0;
        {   /* scripted (here or at the peer): ours alone, untouched by the sync */
            const char* nm_ = ent_name(e);
            if (nm_ && strstr(nm_, "Tuto") && !is_emmi_name(nm_)) scr_add(id, nm_, 0);
            int scr = scr_has(id) && !is_emmi_name(nm_);
            if (scr || (r && r->scripted && !is_emmi_name(nm_))) {
                enemy_hide(c, s, e, 0);
                if (own_get(e) == 0) mirror_on(c, s, e);
                own_set(e, 1);
                if (scr && g_nscr_ent < EN_MAX) g_scr_ent[g_nscr_ent++] = e;
                if (dl < 3500.f * 3500.f && na < EN_MAX) {
                    EnemyRec* o = &all[na++]; memset(o, 0, sizeof *o);
                    o->id = id; o->x = ex; o->y = ey; o->z = rdf(e + E_POS_Z); o->life = rdf(life + 0x54);
                    o->dead = (u8)dead_here; o->scripted = (u8)scr;
                }
                nmine++; continue;
            }
        }

        /* who runs it */
        int mine, emmi = is_emmi_name(ent_name(e));
        if (!peer_here && !nop) mine = 1;
        else if (emmi) {   /* sticky: who had it keeps it; first sight: the elder */
            /* first sight: the elder; then sticky. Both or neither claiming: the lower name decides (fixed, never flips) */
            int prev = own_get(e), low = strcmp(g_name, g_remote.name) < 0;
            mine = prev < 0 ? elder : prev;
            if (r && r->owned && mine) mine = low;
            if (r && !r->owned && !mine) mine = low;
            if (!r) mine = 1;                                   /* the peer doesn't see it */
        } else {
            float sl = sqrtf(dl), sr = sqrtf(dr);
            int prev = own_get(e);
            if (prev < 0) prev = sl <= sr;
            /* still (dormant or idle): the nearer player runs it, so it wakes up for whoever reaches it; moving: sticky,
               the owner keeps it while within 1500 units (a handover mid-action hitches) */
            if (!enemy_moving(e, ex, ey, now)) mine = prev ? !(sr < sl - 300.f) : (sl < sr - 300.f);
            else mine = prev ? !(sl > 1500.f && sr < sl - 300.f) : (sr > 1500.f && sl < sr - 300.f);
            if (r && r->owned && mine && sl > sr) mine = 0;     /* both claim it: the farther one lets go */
            if (r && !r->owned && !mine && sl <= sr) mine = 1;  /* nobody claims it: the nearer one takes it */
            if (!r && !mine) mine = 1;                                          /* the peer doesn't see it */
        }
        if (g_frame % 120 == 7) { u64 ai_ = rd64(e + 0x240), mv_ = rd64(e + 0x218);
            logv_("enemies: own %s d_me %.0f d_peer %.0f mine %d | peer rec %d owned %d dead %d | ai %d mv %d pos %.0f %.0f", ent_name(e), sqrtf(dl), sqrtf(dr), mine, r != 0, r ? r->owned : -1, dead_here,
                  gptr(ai_) ? *(u8*)(M + ai_ + 0x20) : 9, gptr(mv_) ? *(u8*)(M + mv_ + 0x20) : 9, ex, ey); }
        if (mine != own_get(e)) {
            if (mine) mirror_on(c, s, e);
            else if (k < g_en_inn) {   /* start mirroring from where it is here: ease, no snap */
                g_en_disp[k][0] = ex; g_en_disp[k][1] = ey; g_en_disp[k][2] = rdf(e + E_POS_Z); g_en_hasdisp[k] = 1;
            }
            if (own_get(e) >= 0) logf_("enemies: %s -> %s", ent_name(e), mine ? "run here" : "mirrored from peer");
            own_set(e, mine);
        }
        {   /* after a hot reload the list of enemies we switched off is lost: wake the ones we run whose AI is still off */
            static DWORD t0; if (!t0) t0 = now;
            u64 ai = rd64(e + 0x240);
            if (mine && now - t0 < 5000 && gptr(ai) && !*(u8*)(M + ai + 0x20)) {
                u64 cs[2] = { ai, rd64(e + 0x218) };
                for (int j = 0; j < 2; j++) if (gptr(cs[j])) { u64 a[2] = { cs[j], 1 }; gcall(c, s, FN_COMPENABLE, a, 2, 0, 0, 0); }
                logf_("enemies: %s had its AI off after a reload -> on", ent_name(e));
            }
        }

        /* existence: an enemy the elder peer doesn't have near it was killed there before we came. Until we know
           (the first 2.5 s in the room) such enemies stay invisible; one the peer reports is shown */
        {
            float dx = ex - g_peer_px, dy = ey - g_peer_py;
            int near_peer = dx * dx + dy * dy < 2500.f * 2500.f;
            int doubt = !dead_here && !r && near_peer && age <= 2500 && (peer_here || (g_have_remote && g_remote.ingame && age < 1500));
            enemy_hide(c, s, e, doubt);
        }
        if (peer_here && !elder && !r && !dead_here && age > 2500 && !emmi) {
            float dx = ex - g_peer_px, dy = ey - g_peer_py;
            if (dx * dx + dy * dy < 2500.f * 2500.f) {   /* removed quietly: no death, no drops */
                enemy_forget(e);
                u64 a2[2] = { e, 0 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
                u64 a1[1] = { e }; gcall(c, s, FN_ENT_DELETE, a1, 1, 0, 0, 0);
                nkill++; logf_("enemies: %s is gone at the peer (killed before I came) -> removed here", ent_name(e)); continue;
            }
        }
        if (r && r->dead && !dead_here) {
            int kk; for (kk = 0; kk < g_nkilled && g_killed[kk] != e; kk++) ;
            if (kk < g_nkilled) continue;
            if (g_nkilled < EN_MAX) g_killed[g_nkilled++] = e;
            kill_enemy(c, s, life); logf_("enemies: %s died at the peer -> killed here", ent_name(e)); continue; }

        /* report it (both sides, with who runs it) if it is near me (an E.M.M.I.: anywhere) */
        if ((dl < 3500.f * 3500.f || emmi) && na < EN_MAX) {
            EnemyRec* o = &all[na++]; memset(o, 0, sizeof *o);
            o->id = id; o->x = ex; o->y = ey; o->z = rdf(e + E_POS_Z);
            o->ax = rdf(e + E_ANG); o->ay = rdf(e + E_ANG + 4); o->az = rdf(e + E_ANG + 8);
            o->life = rdf(life + 0x54); o->dead = (u8)dead_here; o->owned = (u8)mine;
            int nl = anim_layers(e); if (nl > 2) nl = 2; if (nl < 0) nl = 0;
            o->nl = (u8)nl;
            for (int i = 0; i < nl; i++) { u64 inst = anim_inst(e, i, &o->anim[i].layer); o->anim[i].action = inst_action(inst); o->anim[i].time = inst ? rdf(inst + 0x64) : 0; }
        }
        if (mine) { nmine++; continue; }
        if (!r || !r->owned || dead_here) continue;

        /* the peer runs it: mirror */
        mirror_off(c, s, e); nmir++;
        float lead = (float)((now - g_en_seen[k]) < 150 ? (now - g_en_seen[k]) : 150) / 1000.f;
        float tgt[3] = { r->x + g_en_vel[k][0] * lead, r->y + g_en_vel[k][1] * lead, r->z + g_en_vel[k][2] * lead };
        float* dp = g_en_disp[k];
        float ddx = tgt[0] - dp[0], ddy = tgt[1] - dp[1];
        if (!g_en_hasdisp[k] || ddx * ddx + ddy * ddy > 600.f * 600.f) { memcpy(dp, tgt, 12); g_en_hasdisp[k] = 1; }
        else for (int j = 0; j < 3; j++) dp[j] += (tgt[j] - dp[j]) * 0.25f;
        u64 vt = rd64(e), v = sc_alloc(s, 16); float* pv = (float*)(M + v);
        pv[0] = dp[0]; pv[1] = dp[1]; pv[2] = dp[2]; pv[3] = 0;
        u64 a[3] = { e, v, 1 }; gcall(c, s, rd64(vt + E_VT_SETPOS), a, 3, 0, 0, 0);
        pv[0] = r->ax; pv[1] = r->ay; pv[2] = r->az; gcall(c, s, rd64(vt + E_VT_SETANG), a, 3, 0, 0, 0);
        float lh = rdf(life + 0x54);
        if (lh - r->life > 0.5f || r->life - lh > 0.5f) {
            u64 b[2] = { life, 1 }; float f[1] = { r->life }; gcall(c, s, rd64(rd64(life) + 0x168), b, 2, f, 1, 0);
        }
        memset(&tmp, 0, sizeof tmp); tmp.nlayers = r->nl;
        for (int i = 0; i < r->nl; i++) { tmp.anim[i].layer = r->anim[i].layer; tmp.anim[i].action = r->anim[i].action; tmp.anim[i].time = r->anim[i].time; }
        g_anim_tol = 0.35f; anim_apply(c, s, e, &tmp); g_anim_tol = 0.12f;
    }
    for (int i = g_nhid - 1; i >= 0; i--) if (!ent_listed(G, g_hid[i])) g_hid[i] = g_hid[--g_nhid];
    for (int i = g_nmirrored - 1; i >= 0; i--) if (!ent_listed(G, g_mirrored[i])) g_mirrored[i] = g_mirrored[--g_nmirrored];   /* gone: forget */
    if (!peer_here && g_nmirrored) { for (int i = g_nmirrored - 1; i >= 0; i--) mirror_on(c, s, g_mirrored[i]); logf_("enemies: peer gone, running all here"); }

    EnemyPkt pk; memset(&pk, 0, sizeof pk);
    pk.magic = ENEMY_MAGIC; pk.seq = ++g_en_seq; pk.room = room; pk.age_ms = age; pk.auth = (u8)elder; pk.px = mx; pk.py = my;
    int parts = (na + EN_PER_PKT - 1) / EN_PER_PKT; if (!parts) parts = 1;
    for (int pt = 0; pt < parts; pt++) {
        int k0 = pt * EN_PER_PKT, k = na - k0; if (k > EN_PER_PKT) k = EN_PER_PKT; if (k < 0) k = 0;
        pk.part = (u8)pt; pk.nparts = (u8)parts; pk.n = (u8)k;
        memcpy(pk.e, all + k0, k * sizeof(EnemyRec));
        net_send((const char*)&pk, (int)(offsetof(EnemyPkt, e) + k * sizeof(EnemyRec)));
    }
    if (g_frame % 240 == 9)
        logv_("enemies: room %08x age %u peer_here %d elder %d | running %d, mirroring %d, peer reports %d%s",
              room, age, peer_here, elder, nmine, nmir, g_en_inn, nkill ? " +kills" : "");
}

/* ---- beam shots (F_88588E8, F_884227C, F_8858720) ----
   F_88588E8(gun, SFireInfo*, vec3* origin, vec3* dir, vec3* aux, w5 animState, w6 skipFx, s0, s1) creates and launches
   one beam shot; gun+0x18 = owner entity. SFireInfo = {u32 mode (1 normal, 2 charged), u8 charged, u8 extra}.
   The shot hook calls coop_shot on its entry: the local player's shots go to the peer, who replays them with the
   puppet's gun (GUN component vtable 0x9A7E3E0, guns at +0x118 primary / +0x120 secondary). */
#define FN_BEAMSHOT 0x88588E8ull
#define VT_GUNCOMP  0x9A7E3E0ull

void coop_shot_impl(CPU* c) {
    M = c->mem;
    u64 gun = c->x[0];
    if (!gun || !g_local_ent || rd64(gun + 0x18) != g_local_ent || g_sock == INVALID_SOCKET) return;
    ShotPkt p = { SHOT_MAGIC, ++g_shot_seq, rd64(gun), 0, 0, 0, {0}, {0}, {0} };
    if (c->x[1]) { p.mode = rd32(c->x[1]); p.charged = *(u8*)(M + c->x[1] + 4); p.extra = *(u8*)(M + c->x[1] + 5); }
    for (int i = 0; i < 3; i++) {
        p.o[i] = c->x[2] ? rdf(c->x[2] + 4 * i) : 0;
        p.d[i] = c->x[3] ? rdf(c->x[3] + 4 * i) : 0;
        p.aux[i] = c->x[4] ? rdf(c->x[4] + 4 * i) : 0;
    }
    for (int i = 0; i < 2; i++) net_send((const char*)&p, sizeof p);
}

/* on entry of the missile launch F_885430C(gun, origin*, dir*, entity, mv): forward the local player's missiles */
/* missiles for friendly fire: tracked from launch (entity x3, movement x4 of F_885430C); damage in the CDamageInfo
   at mv+0x348 (+0xF8) */
#ifndef FN_ENT_DELETE
#define FN_ENT_DELETE 0x8237C68ull
#endif
typedef struct { u64 e, mv, vt, mvvt; DWORD t; u8 puppet; } TrackedMissile;
static TrackedMissile g_trk[16]; static int g_ntrk;
void coop_missile_impl(CPU* c) {
    M = c->mem;
    u64 gun = c->x[0];
    if (g_ntrk < 16 && c->x[3] && gun && (g_replaying || rd64(gun + 0x18) == g_local_ent)) {
        g_trk[g_ntrk].e = c->x[3]; g_trk[g_ntrk].mv = c->x[4]; g_trk[g_ntrk].puppet = (u8)(g_replaying ? g_pi + 1 : 0);   /* whose */
        g_trk[g_ntrk].vt = rd64(c->x[3]); g_trk[g_ntrk].mvvt = rd64(c->x[4]); g_trk[g_ntrk].t = GetTickCount(); g_ntrk++;
    }
    if (g_replaying || !gun || !g_local_ent || rd64(gun + 0x18) != g_local_ent || g_sock == INVALID_SOCKET) return;
    MissilePkt p = { MISSILE_MAGIC, ++g_mis_seq, rd64(gun), c->x[4] ? *(u8*)(M + c->x[4] + 0x5F8) : 0 };
    for (int i = 0; i < 2; i++) net_send((const char*)&p, sizeof p);
}

static void missiles_apply(CPU* c, Scratch* s, u64 pup) {
    if (!g_misn) return;
    u64 gc = 0;
    u32 nc = rd32(pup + 0xB0); if (nc > 64) nc = 64;
    for (u32 i = 0; i < nc && !gc; i++) { u64 cp = rd64(rd64(pup + 0xA0) + 8 * i); if (cp && rd64(cp) == VT_GUNCOMP) gc = cp; }
    for (int k = 0; k < g_misn && gc; k++) {
        const MissilePkt* p = &g_misq[k];
        u64 g1 = rd64(gc + 0x118), g2 = rd64(gc + 0x120);
        u64 gun = (g2 && rd64(g2) == p->gunvt) ? g2 : (g1 && rd64(g1) == p->gunvt) ? g1 : 0;
        for (u32 o = 0; !gun && o < 0x800; o += 8) {   /* the slot +0x120 holds only the equipped one: look for it among all guns */
            u64 v = rd64(gc + o);
            if (v >= 0x100000000ull && v < 0x180000000ull && !(v & 7) && rd64(v) == p->gunvt) { gun = v; logf_("missile: gun at gc+%x", o); }
        }
        u64 borrowed = 0, own = 0;
        if (!gun) {   /* the puppet has no missile gun (no missiles in its inventory): borrow the local Samus' one for one shot */
            u64 G = rd64(rd64(GOT_GAME)), h = rd64(G + 0x2998), sam = h ? rd64(h + 0x10) : 0, lg = 0;
            u32 n2 = sam ? rd32(sam + 0xB0) : 0; if (n2 > 64) n2 = 64;
            for (u32 i = 0; i < n2 && !lg; i++) { u64 cp = rd64(rd64(sam + 0xA0) + 8 * i); if (cp && rd64(cp) == VT_GUNCOMP) lg = cp; }
            for (u32 o = 0; lg && !gun && o < 0x800; o += 8) {
                u64 v = rd64(lg + o);
                if (v >= 0x100000000ull && v < 0x180000000ull && !(v & 7) && rd64(v) == p->gunvt) gun = v;
            }
            if (gun) { borrowed = gun; own = rd64(gun + 0x18); *(u64*)(M + gun + 0x18) = pup; }
        }
        if (!gun) { logf_("missile: puppet has no gun %llx (has %llx / %llx)", (unsigned long long)p->gunvt,
                          (unsigned long long)(g1 ? rd64(g1) : 0), (unsigned long long)(g2 ? rd64(g2) : 0)); continue; }
        u64 info = sc_alloc(s, 16); memset(M + info, 0, 16);
        *(u32*)(M + info) = p->charged ? 2 : 1; *(u8*)(M + info + 4) = p->charged;
        u64 a[2] = { gun, info };
        int ok = 0;
        g_replaying = 1;
        u64 r = gcall(c, s, rd64(rd64(gun) + 0x50), a, 2, 0, 0, &ok);
        g_replaying = 0;
        if (borrowed) *(u64*)(M + borrowed + 0x18) = own;
        logf_("missile: replayed%s", borrowed ? " (borrowed local gun)" : "");
        logf_("missile: replayed gun %llx charged %d -> %llu (ok %d)", (unsigned long long)p->gunvt, p->charged, (unsigned long long)(r & 1), ok);
    }
    g_misn = 0;
}

static void shots_apply(CPU* c, Scratch* s, u64 pup) {
    if (!g_shotn) return;
    u64 gc = 0;
    if (pup) {
        u32 nc = rd32(pup + 0xB0); if (nc > 64) nc = 64;
        for (u32 i = 0; i < nc && !gc; i++) { u64 cp = rd64(rd64(pup + 0xA0) + 8 * i); if (cp && rd64(cp) == VT_GUNCOMP) gc = cp; }
    }
    for (int k = 0; k < g_shotn && gc; k++) {
        const ShotPkt* p = &g_shotq[k];
        u64 g1 = rd64(gc + 0x118), g2 = rd64(gc + 0x120);
        u64 gun = (g2 && rd64(g2) == p->gunvt) ? g2 : g1;
        if (!gun || rd64(gun) != p->gunvt) { logf_("shot: puppet has no gun %llx (has %llx / %llx)", (unsigned long long)p->gunvt,
                                                  (unsigned long long)(g1 ? rd64(g1) : 0), (unsigned long long)(g2 ? rd64(g2) : 0)); continue; }
        u64 info = sc_alloc(s, 16); memset(M + info, 0, 16);
        *(u32*)(M + info) = p->mode; *(u8*)(M + info + 4) = p->charged; *(u8*)(M + info + 5) = p->extra;
        u64 v = sc_alloc(s, 48); float* fv = (float*)(M + v);
        for (int i = 0; i < 3; i++) { fv[i] = p->o[i]; fv[4 + i] = p->d[i]; fv[8 + i] = p->aux[i]; }
        fv[3] = fv[7] = fv[11] = 0;
        u64 a[7] = { gun, info, v, v + 16, v + 32, 0, 0 }; float f[2] = { 0, 0 };
        int ok = 0; u64 r = gcall(c, s, FN_BEAMSHOT, a, 7, f, 2, &ok);
        logf_("shot: replayed gun %llx mode %u -> %llu (ok %d)", (unsigned long long)p->gunvt, p->mode, (unsigned long long)(r & 1), ok);
    }
    g_shotn = 0;
}

/* ---- spawn areas (spawn group tick F_911FBB8 -> F_911FD64(group) "is the player in my area": the player's box
   against the area box *(group+424) +64 min x/y, +72 max x/y). The spawn_test hook calls coop_spawn_test after it: when the
   local player is outside but the other player is inside, the answer becomes "inside", so both games spawn. ---- */
void coop_spawn_test_impl(CPU* c) {
    M = c->mem;
    if (c->x[0] & 1) return;
    u64 area = rd64(c->x[19] + 424);
    if (!area) return;
    float x0 = rdf(area + 64), y0 = rdf(area + 68), x1 = rdf(area + 72), y1 = rdf(area + 76);
    for (int i = 0; i < MAXPL; i++) {
        if (!g_puppet_[i] || !pi_fresh(i, 1000)) continue;
        float px = g_remote_[i].x, py = g_remote_[i].y + 100.f;   /* the middle of the body */
        if (px >= x0 && px <= x1 && py >= y0 && py <= y1) { c->x[0] = 1; return; }
    }
}

/* ---- friendly fire (shot step F_8ED21A4(shot, vec3* from, vec3* to) -> 1 = shot consumed; shot +0x70 owner
   handle, +0x14 damage, +0x10 charge factor (when flags +0x20 & 0x8000400)). The ff_hit hook asks coop_ff_hit on entry:
   a local shot whose step crosses the other player's body ends there and its damage goes over the network. ---- */
/* where the step a -> b enters the box: 0..1 along the step, -1 = it misses */
static float seg_t(const float* a, const float* b, float x0, float y0, float x1, float y1) {
    float t0 = 0, t1 = 1, d[2] = { b[0] - a[0], b[1] - a[1] }, lo[2] = { x0, y0 }, hi[2] = { x1, y1 };
    for (int i = 0; i < 2; i++) {
        if (d[i] == 0) { if (a[i] < lo[i] || a[i] > hi[i]) return -1.f; continue; }
        float u0 = (lo[i] - a[i]) / d[i], u1 = (hi[i] - a[i]) / d[i];
        if (u0 > u1) { float t = u0; u0 = u1; u1 = t; }
        if (u0 > t0) t0 = u0; if (u1 < t1) t1 = u1;
        if (t0 > t1) return -1.f;
    }
    return t0;
}
static int seg_box(const float* a, const float* b, float x0, float y0, float x1, float y1) { return seg_t(a, b, x0, y0, x1, y1) >= 0.f; }
/* the first other player's body (not `skip`'s) the step a -> b reaches: their id, -1 none; *tt = where along the step */
static int seg_first_peer(const float* a, const float* b, int skip, float* tt) {
    int who = -1; float best = 2.f;
    for (int i = 0; i < MAXPL; i++) {
        const StatePkt* r = &g_remote_[i];
        if (i == skip || !g_puppet_[i] || !pi_fresh(i, 1000) || r->dead || r->paused) continue;
        float hy = r->form ? 90.f : 230.f, u = seg_t(a, b, r->x - 55.f, r->y, r->x + 55.f, r->y + hy);
        if (u >= 0.f && u < best) { best = u; who = i; }
    }
    if (tt) *tt = best;
    return who;
}
/* shooter's game: my shot stops at the other player's puppet. Target's game: the puppet's replayed shot that reaches me
   hurts me through my own ProcessDamage (life vt+0x188 with a CDamageInfo: F_88C5C74 init, F_88C6538 set damage,
   F_88C6558 release), so the hit reaction, knockback and flash play; damage is capped to leave 1 energy. */
#define FN_DMG_INIT 0x88C5C74ull
#define FN_DMG_SET  0x88C6538ull
#define FN_DMG_FREE 0x88C6558ull
/* the other player hit me: the real hit (reaction, knockback, flash); without friendly_kill the energy floor is 1 */
/* push: +1 = to the right, -1 = to the left (away from the shooter); the hit turns the player to face the shooter
   (info +0x49 explicit-direction flag, +0x4C push x sign, +0x50 y sign; as Game.ImpactPlayerLeft/Right) */
static void ff_damage(CPU* c, Scratch* s, float dmg, const char* what, float push) {
    u64 life = g_local_ent ? rd64(g_local_ent + 0x1B8) : 0;
    if (!life || dmg <= 0.f) return;
    float cur = rdf(life + 0x54), floor_ = cur < 1.f ? cur : 1.f, d = dmg;
    /* without friendly_kill: lift the energy by the damage first, so the hit itself never goes below the current
       value (the game counts anything under 1 as dead); the capped result is written after it */
    if (!g_fk) *(float*)(M + life + 0x54) = cur + dmg;
    u64 info = sc_alloc(s, 0x140); memset(M + info, 0, 0x140);
    u64 a1[1] = { info }; gcall(c, s, FN_DMG_INIT, a1, 1, 0, 0, 0);
    float f[1] = { d }; gcall(c, s, FN_DMG_SET, a1, 1, f, 1, 0);
    *(u8*)(M + info + 0x49) = 1; *(float*)(M + info + 0x4C) = push >= 0.f ? 1.f : -1.f; *(float*)(M + info + 0x50) = 1.f;
    u64 a2[2] = { life, info }; gcall(c, s, rd64(rd64(life) + 0x188), a2, 2, 0, 0, 0);
    gcall(c, s, FN_DMG_FREE, a1, 1, 0, 0, 0);
    if (!g_fk) {
        float after = rdf(life + 0x54);
        if (after >= cur + dmg - 0.01f) *(float*)(M + life + 0x54) = cur;   /* ignored (invulnerable after a hit): as before */
        else { float want = cur - dmg; if (want < floor_) want = floor_; *(float*)(M + life + 0x54) = want; }
    }
    logf_("ff: %s by %s for %.1f (energy %.0f -> %.0f)", what, g_remote.name, dmg, cur, rdf(life + 0x54));
}
u64 coop_ff_hit_impl(u64 cp) {
    CPU* c = (CPU*)cp; M = c->mem;
    if (!g_ff || !g_local_ent) return 0;
    u64 shot = c->x[0], h = rd64(shot + 0x70), owner = h ? rd64(h + 0x10) : 0;
    if (!owner) return 0;
    const float* a = (const float*)(M + c->x[1]); const float* b = (const float*)(M + c->x[2]);
    /* a shot ends on the first player it reaches, whatever the beam (wave, plasma...): it never goes on to the next */
    if (owner == g_local_ent)   /* my shot: it ends on another player's body (not while dead or paused: no body there) */
        return seg_first_peer(a, b, -1, 0) >= 0;
    int who = -1; for (int i = 0; i < MAXPL; i++) if (g_puppet_[i] && owner == g_puppet_[i] && pi_fresh(i, 1000)) who = i;
    if (who < 0) return 0;
    g_pi = who;
    for (int i = 0; i < g_nscr_ent; i++) {   /* the other player's shot ends on our scripted enemies, harmlessly */
        u64 e = g_scr_ent[i]; float ex = rdf(e + E_POS_X), ey = rdf(e + E_POS_Y);
        if (seg_box(a, b, ex - 120.f, ey - 20.f, ex + 120.f, ey + 300.f)) return 1;
    }
    /* another player's shot, replayed here: it ends on the first body it reaches, mine or a third player's (that one is
       hurt in their own game: no damage here) */
    u64 me = g_local_ent;
    u64 G = rd64(rd64(GOT_GAME));
    int ball = rd64(G + G_PLAYER_CURRENT) == rd64(G + G_PLAYER_MORPH);
    float mx = rdf(me + E_POS_X), my = rdf(me + E_POS_Y), hy = ball ? 90.f : 230.f;
    float tp_, tm = seg_t(a, b, mx - 55.f, my, mx + 55.f, my + hy);
    int other = seg_first_peer(a, b, who, &tp_);
    if (other >= 0 && (tm < 0.f || tp_ < tm)) return 1;   /* someone else is in the way */
    if (tm < 0.f) return 0;
    float dmg = rdf(shot + 0x14);
    if (rd32(shot + 0x20) & 0x8000400u) dmg *= rdf(shot + 0x10);
    Scratch s = { c->x[31] - 0x1000, c->x[31] - 0x1000 };
    float dx = b[0] - a[0];
    ff_damage(c, &s, dmg, "shot", dx != 0.f ? dx : mx - g_remote.x);
    return 1;
}
static void missiles_ff_frame(CPU* c, Scratch* s, u64 G) {
    if (!g_ntrk) return;
    if (!g_ff || !g_local_ent) { g_ntrk = 0; return; }
    static u32 nlog; if (nlog++ % 60 == 0) logf_("ff: tracking %d missiles", g_ntrk);
    int ball = rd64(G + G_PLAYER_CURRENT) == rd64(G + G_PLAYER_MORPH);
    for (int i = 0; i < g_ntrk; ) {
        /* still the same missile? (projectiles are not in the actor list): same vtables, enabled, at most 4 s old */
        u64 e = g_trk[i].e;
        int alive = rd64(e) == g_trk[i].vt && rd64(g_trk[i].mv) == g_trk[i].mvvt && *(u8*)(M + e + 0x1B4) && GetTickCount() - g_trk[i].t < 4000;
        int hit = 0;
        if (alive) {
            float x = rdf(e + E_POS_X), y = rdf(e + E_POS_Y);
            if (g_trk[i].puppet) {   /* another player's missile, replayed here: it ends on me or on a third player */
                g_pi = g_trk[i].puppet - 1;
                float mx = rdf(g_local_ent + E_POS_X), my = rdf(g_local_ent + E_POS_Y), hy = ball ? 90.f : 230.f;
                for (int k = 0; k < MAXPL && !hit; k++) {
                    const StatePkt* r = &g_remote_[k];
                    if (k == g_pi || !g_puppet_[k] || !pi_fresh(k, 1000) || r->dead || r->paused) continue;
                    float rh = r->form ? 90.f : 230.f;
                    hit = x > r->x - 70.f && x < r->x + 70.f && y > r->y - 20.f && y < r->y + rh;   /* hurt in their game */
                }
                if (!hit && x > mx - 70.f && x < mx + 70.f && y > my - 20.f && y < my + hy) {
                    float dmg = rdf(g_trk[i].mv + 0x348 + 0xF8);
                    if (!(dmg > 0.f && dmg < 1000.f)) dmg = 30.f;
                    ff_damage(c, s, dmg, "missile", mx - g_remote.x); hit = 1;
                }
            } else for (int k = 0; k < MAXPL && !hit; k++) {   /* mine: it ends on another player's body */
                const StatePkt* r = &g_remote_[k];
                if (!g_puppet_[k] || !pi_fresh(k, 1000) || r->dead || r->paused) continue;
                float px = r->x, py = r->y, hy = r->form ? 90.f : 230.f;
                hit = x > px - 70.f && x < px + 70.f && y > py - 20.f && y < py + hy;
            }
            if (hit) { u64 a2[2] = { e, 0 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0); u64 a1[1] = { e }; gcall(c, s, FN_ENT_DELETE, a1, 1, 0, 0, 0); }
        }
        if (!alive || hit) g_trk[i] = g_trk[--g_ntrk]; else i++;
    }
    pi_focus();
}
/* shared death / hardcore: my own death is told to the others; theirs takes me down (the player life Kill
   F_916EA18, the game's normal death: Game Over, then my own checkpoint). A death caused by the other's is not sent
   back. Taken down only while in game and alive; a death that comes during my cutscene or a pause waits for it. */
static void death_rule_frame(CPU* c, Scratch* s, u64 ent, int ingame, int dead) {
    static int was_dead, by_peer; static DWORD in_at;
    static int alive_seen;   /* seen alive in game: the menu's player reads as dead, that is no death to send */
    if (!ingame) alive_seen = 0; else if (!dead) alive_seen = 1;
    if (dead && !was_dead) {
        if (g_dm && !by_peer && alive_seen) { evt_send(EVT_DEATH, g_name); logf_("death: I went down -> sent (%s)", DEATH_MODES[g_dm]); }
        by_peer = 0;
    }
    was_dead = dead;
    if (g_death_in && !in_at) in_at = GetTickCount();
    if (!g_death_in) return;
    if (!g_dm || dead || GetTickCount() - in_at > 30000) {   /* off, already down, or too late (a stale message) */
        InterlockedExchange(&g_death_in, 0); in_at = 0; return;
    }
    if (!ingame || !ent || g_local_paused || g_local_cutscene) return;
    InterlockedExchange(&g_death_in, 0); in_at = 0;
    g_pi = (int)g_death_from & 3;
    u64 lf = rd64(ent + 0x1B8); if (!gptr(lf)) return;
    by_peer = 1;
    ov_note(g_dm == 2 ? "%s went down. Hardcore: everyone goes down" : "%s went down. Shared death: everyone goes down", g_remote.name);
    *(float*)(M + lf + 0x54) = 0.f;
    u64 a[1] = { lf }; gcall(c, s, 0x916EA18ull, a, 1, 0, 0, 0);
    logf_("death: %s went down -> taken down here (%s)", g_remote.name, DEATH_MODES[g_dm]);
}
static void ff_frame(void) {   /* the other player shot me: lose energy, never below 1 */
    for (int i = 0; i < g_evn; i++) {
        if (g_evq[i].kind != EVT_FF_HIT) continue;
        g_evq[i].kind = 0; g_pi = g_evq_from[i];
        if (!g_ff || !g_local_ent) continue;
        u64 lf = rd64(g_local_ent + 0x1C0);
        if (!lf) continue;
        float cur = rdf(lf + 0x54), dmg = (float)atof(g_evq[i].name), nv = cur - dmg;
        if (nv < 1.f) nv = cur < 1.f ? cur : 1.f;
        *(float*)(M + lf + 0x54) = nv;
        logf_("ff: hit by %s for %.1f -> %.0f", g_remote.name, dmg, nv);
    }
}

/* ---- pickups (CPickableItemComponent; quiet grant F_89D5644 = item + "PickedUp" flag + counters) ----
   sender: CurrentScenario.OnPickedUp(actorName) is wrapped in Lua and queues the names; receiver: same actor's
   item component -> F_89D5644(comp), hide F_8237864(owner, 0), delete F_8237C68(owner). No message, jingle or script. */
#define FN_PICK_GRANT 0x89D5644ull
#ifndef FN_ENT_DELETE
#define FN_ENT_DELETE 0x8237C68ull
#endif
static const u64 VT_PICKITEM[3] = { 0x9A8E368ull, 0x9A8E588ull, 0x9A8E750ull };
static u64 pick_comp(u64 e) {
    u32 nc = rd32(e + 0xB0); if (nc > 64) nc = 64;
    for (u32 i = 0; i < nc; i++) {
        u64 cp = rd64(rd64(e + 0xA0) + 8 * i); if (!cp) continue;
        for (int k = 0; k < 3; k++) if (rd64(cp) == VT_PICKITEM[k]) return cp;
    }
    return 0;
}
static void pickups_frame(CPU* c, Scratch* s, u64 G, int ingame) {
    if (!ingame) return;
    for (int i = 0; i < g_evn; i++) {
        if (g_evq[i].kind != EVT_PICKUP) continue;
        g_evq[i].kind = 0;
        if (!g_si) { logf_("pickup: peer took %s (shared items off)", g_evq[i].name); continue; }
        u64 e = find_entity(c, s, G, g_evq[i].name), cp = e ? pick_comp(e) : 0;
        if (!cp) { logf_("pickup: peer took %s, not an item here (entity %llx)", g_evq[i].name, (unsigned long long)e); continue; }
        if (*(u8*)(M + cp + 0x1B2)) { logf_("pickup: peer took %s, already collected here", g_evq[i].name); continue; }
        u64 a[1] = { cp }; int ok = 0;
        gcall(c, s, FN_PICK_GRANT, a, 1, 0, 0, &ok);
        u64 a2[2] = { e, 0 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
        u64 a3[1] = { e }; gcall(c, s, FN_ENT_DELETE, a3, 1, 0, 0, 0);
        u64 id = rd64(cp + 0x98);
        logf_("pickup: peer took %s (%s) -> granted here (ok %d)", g_evq[i].name, id && rd64(id + 0x10) ? (const char*)(M + rd64(id + 0x10)) : "?", ok);
    }
    static u32 tick; if (++tick % 20 != 5) return;
    char out[512];
    lua_eval(c, s, "if CurrentScenario and (__coop_pick == nil or CurrentScenario.OnPickedUp ~= __coop_pick) then "
                   "local o = CurrentScenario.OnPickedUp; "
                   "__coop_pick = function(n, ...) __coop_pq = (__coop_pq or '') .. tostring(n) .. ';'; if o then return o(n, ...) end end; "
                   "CurrentScenario.OnPickedUp = __coop_pick end "
                   "local q = __coop_pq or ''; __coop_pq = ''; return q", out, sizeof out);
    { static int nlog; if (nlog < 3 || !strncmp(out, "ERROR", 5)) { nlog++; logf_("pickup: lua poll -> \"%s\"", out); } }
    for (char* t = strtok(out, ";"); t; t = strtok(0, ";")) {
        if (!*t) continue;
        u64 e = find_entity(c, s, G, t);
        if (e && !pick_comp(e)) continue;   /* ammo/energy drops: not shared */
        if (g_si) evt_send(EVT_PICKUP, t);
        logf_("pickup: took %s -> peer", t);
    }
}

/* ---- puppet ---- */
/* per other player (g_pi): their Samus puppet (g_puppet, declared above), the scenario it was made in, its morph ball
   (a second entity, like the game's own samus/morphball pair) and the form shown (0 samus, 1 ball, -1 unknown) */
static u64 g_puppet_scn_[MAXPL]; static int g_spawn_tries_[MAXPL];
static u64 g_ball_[MAXPL]; static int g_pup_form_[MAXPL] = { -1, -1, -1, -1 };
#define g_puppet_scn  (g_puppet_scn_[g_pi])
#define g_spawn_tries (g_spawn_tries_[g_pi])
#define g_ball        (g_ball_[g_pi])
#define g_pup_form    (g_pup_form_[g_pi])
int coop_is_puppet_impl(u64 e) {
    if (!e) return 0;
    for (int i = 0; i < MAXPL; i++) if (e == g_puppet_[i] || e == g_ball_[i]) return 1;
    return 0;
}
u64 coop_is_puppet_life_impl(u64 l) {
    if (!l) return 0;
    for (int i = 0; i < MAXPL; i++)
        if ((g_puppet_[i] && l == rd64(g_puppet_[i] + 0x1C0)) || (g_ball_[i] && l == rd64(g_ball_[i] + 0x1C0))) return 1;
    return 0;
}
/* ---- stronger enemies per player (room rule scaling): x = 1 + 0.25 per player in the session (2 players x1.5,
   3 x1.75, 4 x2; alone x1). Enemies: the damage they take is divided by x (twice the energy: 3 shots become 6). The local player: the
   damage an enemy deals (the hit's instigator is of the enemy factions, its shots included) is multiplied by x.
   CDamageInfo: +0x08 instigator handle (-> +0x10 entity), +0xF8 damage. ---- */
static float diff_mult(void) {
    if (!g_sc || g_net == NET_OFF) return 1.f;
    int n = others() + 1; if (n > MAXPL) n = MAXPL;
    return n < 2 ? 1.f : 1.f + 0.25f * (float)n;   /* 2 players x1.5, 3 x1.75, 4 x2 */
}
static int ginfo(u64 p) { return p >= 0x8000000ull && p < 0x2000000000ull; }   /* the info lives on the guest stack (0x13xxxxxxxx) */
void coop_damage_impl(u64 cp, int which) {
    CPU* c = (CPU*)cp; M = c->mem;
    u64 info = c->x[1];
    float x = diff_mult();
    if (x == 1.f || !ginfo(info)) return;
    float d = rdf(info + 0xF8);
    if (!(d > 0.f)) return;
    if (which == DMG_ENEMY) {
        *(float*)(M + info + 0xF8) = d / x;
        u64 l = c->x[0], o = gptr(l) ? rd64(l + 0x30) : 0;
        logv_("scaling: %s takes %.1f / %.2f (energy %.1f)", gptr(o) && ent_name(o) ? ent_name(o) : "?", d, x, gptr(l) ? rdf(l + 0x54) : 0.f);
        return;
    }
    u64 h = rd64(info + 8), e = ginfo(h) ? rd64(h + 0x10) : 0;
    if (!gptr(e) || coop_is_puppet_impl(e)) return;               /* no instigator (heat, lava...) or a player: as is */
    u64 fac = rd64(e + 0x268); if (!gptr(fac)) return;
    u32 f = rd32(fac + 0x70); if (f != 2 && f != 4) return;        /* not of the enemy factions */
    *(float*)(M + info + 0xF8) = d * x;
    static DWORD said; if (GetTickCount() - said > 2000) { said = GetTickCount(); logv_("scaling: %s hits for %.1f x%.2f", ent_name(e) ? ent_name(e) : "?", d, x); }
}
/* ---- scenario triggers (dispatcher F_8A63E80(trigger component, event kind, entity); the trigger's entity is the
   component's owner +0x30): the puppet never sets one off; one the local player sets off during or just after a
   cutscene, or an E.M.M.I. / boss one, is told to the others, and a trigger the other player already set off
   does not fire here (its scripted sequence - an E.M.M.I. activation - already happened for them). Tutorials are
   never shared: each game runs its own (is_tutorial).
   Never shared: loading, streaming, camera, music, sound and save triggers (each world still loads its own way). */
static int trig_shareable(const char* n) {
    static const char* NO[] = { "LOAD", "Load", "load", "STREAM", "Stream", "CAM", "Cam", "MUSIC", "Music", "SOUND", "Sound",
                                "AMB", "Amb", "SAVE", "Save", "SUBAREA", "Subarea", "SubArea", "CHECKPOINT", "Checkpoint" };
    for (size_t i = 0; i < sizeof NO / sizeof NO[0]; i++) if (strstr(n, NO[i])) return 0;
    return 1;
}
static int trig_flavoured(const char* n) {   /* scripted content by its name */
    static const char* YES[] = { "EMMY", "Emmy", "emmy", "EMMI", "Emmi", "BOSS", "Boss", "CUTSCENE", "Cutscene", "INTRO", "Intro" };
    for (size_t i = 0; i < sizeof YES / sizeof YES[0]; i++) if (strstr(n, YES[i])) return 1;
    return 0;
}
static DWORD g_my_scene_end; static int g_my_scene;
int coop_is_puppet_impl(u64 e);
/* the other player's scripted triggers (game thread): in the same room (and both playing) the trigger is fired here
   too, at once, for the local Samus (its "entered" event F_8A6462C(component, entity)): the same script, the same
   cutscene, for both at the same time. Elsewhere it is only remembered: it will not fire here (the scene already
   happened; the door lock keeps us out while it plays, the cutscene is skipped if it still starts) */
static void trig_frame(CPU* c, Scratch* s, u64 G, int ingame) {
    for (int i = 0; i < g_evn; i++) {
        if (g_evq[i].kind != EVT_TRIGGER) continue;
        g_evq[i].kind = 0; g_pi = g_evq_from[i];
        char nm[48]; snprintf(nm, sizeof nm, "%s", g_evq[i].name);
        char* h = strchr(nm, '#'); u32 idx = h ? (u32)atoi(h + 1) : 0; if (h) *h = 0;
        if (is_tutorial(nm)) continue;   /* their tutorial is theirs (older versions still send it) */
        int k; for (k = 0; k < g_nrtrig && strcmp(g_rtrig[k], nm); k++) ;
        u64 me = g_local_ent;
        float dx = me ? rdf(me + E_POS_X) - g_remote.x : 1e9f, dy = me ? rdf(me + E_POS_Y) - g_remote.y : 1e9f;
        int together = ingame && me && g_have_remote && !g_local_paused && !g_local_cutscene &&
                       ((g_remote.room && g_remote.room == room_now(c, s)) || dx * dx + dy * dy < 3000.f * 3000.f);
        if (together && k == g_nrtrig) {
            u64 e = find_entity(c, s, G, nm), comp = 0;
            if (e && idx < rd32(e + 0xB0)) comp = rd64(rd64(e + 0xA0) + 8 * idx);
            if (gptr(comp)) {
                g_trig_firing = 1; u64 a[2] = { comp, me }; gcall(c, s, 0x8A6462Cull, a, 2, 0, 0, 0); g_trig_firing = 0;
                g_together_until = GetTickCount() + 8000;
                logf_("trigger: %s set off by %s in this room -> fired here too (component %u)", nm, g_remote.name, idx);
                continue;   /* not remembered: it happened here as well */
            }
            logf_("trigger: %s set off by %s in this room, not found here (component %u)", nm, g_remote.name, idx);
        }
        if (k == g_nrtrig && g_nrtrig < 128) { snprintf(g_rtrig[g_nrtrig++], 48, "%s", nm); logf_("trigger: the other player set off %s", nm); seen_save(); }
    }
}
u64 coop_trigger_impl(u64 cp) {
    CPU* c = (CPU*)cp; M = c->mem;
    u64 comp = c->x[0], who = c->x[2];
    if (who && coop_is_puppet_impl(who)) return 1;
    if (!who || who != g_local_ent || !gptr(comp)) return 0;
    const char* n = ent_name(rd64(comp + 0x30));
    if (!n || !n[0]) return 0;
    {   /* every trigger once, for learning what scenes use */
        static u64 seen[256]; static int ns; u64 h = 1469598103934665603ull; for (const char* q = n; *q; q++) h = (h ^ (u8)*q) * 1099511628211ull;
        int i; for (i = 0; i < ns && seen[i] != h; i++) ;
        if (i == ns && ns < 256) { seen[ns++] = h; logf_("trigger: %s (kind %u)", n, (unsigned)(u32)c->x[1]); }
    }
    if (g_trig_firing) return 0;   /* the other player's trigger, fired here on purpose (trig_frame) */
    if (!trig_shareable(n) || is_tutorial(n)) return 0;
    for (int k = 0; k < g_nrtrig; k++) if (!strcmp(g_rtrig[k], n)) {
        static u8 said[128]; if (!said[k]) { said[k] = 1; logf_("trigger: %s skipped (already set off by %s)", n, g_remote.name); }
        return 1;
    }
    int window = g_my_scene || (g_my_scene_end && GetTickCount() - g_my_scene_end < 30000);
    if (window || trig_flavoured(n)) {
        static char sent[64][48]; static int nsent; int k;
        for (k = 0; k < nsent && strcmp(sent[k], n); k++) ;
        if (k == nsent && (u32)c->x[1] == 0) {   /* "entered": sent with the trigger component's index in its entity */
            if (nsent < 64) snprintf(sent[nsent++], 48, "%s", n);
            u64 own = rd64(comp + 0x30); u32 nc = rd32(own + 0xB0), idx = 0;
            for (u32 i = 0; i < nc && i < 64; i++) if (rd64(rd64(own + 0xA0) + 8 * i) == comp) { idx = i; break; }
            char m[48]; snprintf(m, sizeof m, "%.40s#%u", n, idx);
            evt_send(EVT_TRIGGER, m); logf_("trigger: %s shared (component %u)", n, idx);
        }
    }
    return 0;
}
/* enemy target (F_8D81990): an enemy with AI that is nearer to the remote player than to the local one targets the
   puppet (the ball one while the remote player is rolled up) */
static u64 g_local_samus_for_target;
u64 coop_target_impl(u64 e) {
    if (!M) return 0;
    u64 me = g_local_ent;
    if (!me || e == me || coop_is_puppet_impl(e) || !rd64(e + 0x240)) return 0;
    {   /* never an E.M.M.I.: catching the puppet runs its capture sequence (fade out, ...) for a body that is not the player */
        const char* nm = ent_name(e);
        if (nm && (strstr(nm, "mmy") || strstr(nm, "MMY") || strstr(nm, "Emmi") || strstr(nm, "EMMI"))) return 0;
    }
    /* the nearest player: me (0 = the game's own choice) or one of the others' puppets */
    float ex = rdf(e + E_POS_X), ey = rdf(e + E_POS_Y);
    float best = (rdf(me + E_POS_X) - ex) * (rdf(me + E_POS_X) - ex) + (rdf(me + E_POS_Y) - ey) * (rdf(me + E_POS_Y) - ey);
    u64 pick = 0;
    for (int i = 0; i < MAXPL; i++) {
        const StatePkt* r = &g_remote_[i];
        if (!g_puppet_[i] || !pi_fresh(i, 1000) || r->paused || r->dead) continue;
        float dp = (r->x - ex) * (r->x - ex) + (r->y - ey) * (r->y - ey);
        if (dp < best) { best = dp; pick = r->form && g_ball_[i] ? g_ball_[i] : g_puppet_[i]; }
    }
    return pick;
}

#define BALL_DISABLE "'MOVEMENT','COLLISION','LISTENER','FIRE','GUN'"
static u64 spawn_named(CPU* c, Scratch* s, u64 G, const char* nm, u64 ccoff) {
    u64 Mgr = rd64(rd64(GOT_ACTORMGR)), ids = rd64(GOT_IDS);
    if (!Mgr || !ids) return 0;
    u64 old = find_entity(c, s, G, nm);
    if (old) { logf_("puppet: found existing %s %llx", nm, (unsigned long long)old); return old; }
    u64 pname = sc_alloc(s, 16); *(u64*)(M + pname) = sc_str(s, nm);
    u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = rd32(rd64(GOT_SPAWNFLAGS));
    u64 a[5] = { Mgr, pname, ids + ccoff, fl, 0 };
    int ok; gcall(c, s, FN_SPAWN, a, 5, 0, 0, &ok);
    u64 e = find_entity(c, s, G, nm);
    logf_("puppet: spawn %s -> %llx (ok %d)", nm, (unsigned long long)e, ok);
    if (e) {
        u64 a1[1] = { e }; gcall(c, s, FN_POSTCREATE, a1, 1, 0, 0, 0);
        u64 a2[2] = { e, 1 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
    }
    return e;
}
/* attach to the local area container once (components read disabled without one), then disable what must not run */
static void attach_puppet(CPU* c, Scratch* s, u64 e, const char* nm, const char* comps) {
    if (!e || rd64(e + 0x1A8)) return;
    u64 G = rd64(rd64(GOT_GAME));
    u64 h = rd64(G + G_PLAYER_CURRENT), pl = h ? rd64(h + 0x10) : 0, box = pl ? rd64(pl + 0x1A8) : 0;
    if (!box) return;
    u64 a2[2] = { box, e }; int ok = 0; gcall(c, s, FN_ATTACH, a2, 2, 0, 0, &ok);
    char lua[400];
    snprintf(lua, sizeof lua, "for _,k in ipairs({%s}) do pcall(Game.DisableEntityComponent, '%s', k) end", comps, nm);
    run_lua(c, s, lua);
    logf_("puppet: attached %s (ok %d)", nm, ok);
}
/* anim root node the morph ball movement rotates (F_894793C: F_82DA7AC(*(anim+0x40), CStrId 0x7A73E4B0)) */
#define FN_ANIMNODE   0x82DA7ACull
#define FN_NODESETXF  0x82E78D0ull
#define FN_NODEWEIGHT 0x82DB0C4ull
static u64 ball_node(CPU* c, Scratch* s, u64 e) {
    u64 an = rd64(e + 0x220), tree = an ? rd64(an + 0x40) : 0;
    if (!tree) return 0;
    u64 a[2] = { tree, 0x7A73E4B0ull };
    return gcall(c, s, FN_ANIMNODE, a, 2, 0, 0, 0);
}
/* damage flash on the puppet: the TIMELINE events "ondamage" (0.3 s) then "oninvulnerable" (F_9169F0C;
   play F_8D81828(entity, u64* crc, 0), stop F_8D8194C(entity, u64* crc); crcs at 0x9652058 / 0x9652060) */
static void hurt_apply(CPU* c, Scratch* s, u64 e, u8 want) {
    static u8 shown_[MAXPL]; static u64 on_[MAXPL];
#define shown (shown_[g_pi])
#define on (on_[g_pi])
    if (e != on) shown = 0;
    if (want == shown || !e) return;
    static const u64 crc[3] = { 0, 0x9652058ull, 0x9652060ull };
    if (shown && on) { u64 a[2] = { on, crc[shown] }; gcall(c, s, 0x8D8194Cull, a, 2, 0, 0, 0); }
    if (want) { u64 a[3] = { e, crc[want], 0 }; gcall(c, s, 0x8D81828ull, a, 3, 0, 0, 0); }
    shown = want; on = e;
#undef shown
#undef on
}

static void ball_frame(CPU* c, Scratch* s, u64 G) {
    if (!g_ball) { g_ball = spawn_named(c, s, G, BALL_NAME, 0x18A0); g_pup_form = -1; }
    if (!g_ball) return;
    attach_puppet(c, s, g_ball, BALL_NAME, BALL_DISABLE);
    int want = g_remote.form ? 1 : 0;
    if (want != g_pup_form) {
        u64 a1[2] = { g_puppet, !want }, a2[2] = { g_ball, want };
        gcall(c, s, FN_ENABLE, a1, 2, 0, 0, 0); gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
        logf_("puppet: form -> %s", want ? "morph ball" : "samus");
        g_pup_form = want;
    }
    if (!want) return;
    u64 vt = rd64(g_ball), v = sc_alloc(s, 16); float* pv = (float*)(M + v);
    pv[0] = g_remote.x; pv[1] = g_remote.y; pv[2] = g_remote.z; pv[3] = 0;
    u64 a[3] = { g_ball, v, 1 };
    gcall(c, s, rd64(vt + E_VT_SETPOS), a, 3, 0, 0, 0);
    pv[0] = g_remote.ax; pv[1] = g_remote.ay; pv[2] = g_remote.az;
    gcall(c, s, rd64(vt + E_VT_SETANG), a, 3, 0, 0, 0);
    u64 N = ball_node(c, s, g_ball);
    if (N && (g_remote.roll[0] != 0 || g_remote.roll[5] != 0)) {
        u64 xf = sc_alloc(s, 64); memcpy(M + xf, g_remote.roll, 64);
        u64 b[2] = { N, xf }; gcall(c, s, FN_NODESETXF, b, 2, 0, 0, 0);
        u64 w[1] = { N }; float f[1] = { 1.0f }; gcall(c, s, FN_NODEWEIGHT, w, 1, f, 1, 0);
    }
}

static int g_reloaded_[MAXPL];   /* this game left gameplay (death, load): puppets found afterwards are stale, make new ones */
#define g_reloaded (g_reloaded_[g_pi])
static void puppet_delete(CPU* c, Scratch* s, u64 e) {
    if (!e || !gptr(e)) return;
    u64 a2[2] = { e, 0 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
    u64 a1[1] = { e }; gcall(c, s, FN_ENT_DELETE, a1, 1, 0, 0, 0);
}
/* ---- the other player's death, replayed (CIngameMode death F_9190D58 / swap F_91917A0): glow timeline
   "death_short" on the puppet, then the puppet is hidden and a "zero suit" + "dead suit parts" pair plays deathleft /
   deathright where it stood. We spawn our own pair (charclasses samuszerolow 0x7A7C3DD8, samus_deadsuit 0x7A7C3DE0),
   so the local player's death props are never touched. Camera, fade, music and game over stay local. ---- */
static u64 g_dz_[MAXPL], g_ds_[MAXPL];   /* our death props, per other player */
static float g_death_rise_[MAXPL];   /* how far the dying puppet (then its props) has floated up */
static float g_death_base_[MAXPL][4];
#define g_dz (g_dz_[g_pi])
#define g_ds (g_ds_[g_pi])
#define g_death_rise (g_death_rise_[g_pi])
#define g_death_base (g_death_base_[g_pi])
#define CRC_DEATH_SHORT 0x25ECBADF5AB6DB03ull
#define CRC_DEATHLEFT   0xDD8B692BA1A43D3Cull
#define CRC_DEATHRIGHT  0x6525F0D565F1E1F9ull
#define CRC_POWERSUIT   0x46D3B39D6BF7EB46ull
#define CRC_FULLBODY    0xF4061FF25A2163D6ull
static u64 death_prop(CPU* c, Scratch* s, u64 G, const char* nm, u64 cc) {
    u64 e = find_entity(c, s, G, nm);
    if (!e) {
        u64 Mgr = rd64(rd64(GOT_ACTORMGR)); if (!Mgr) return 0;
        u64 pname = sc_alloc(s, 16); *(u64*)(M + pname) = sc_str(s, nm);
        u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = rd32(rd64(GOT_SPAWNFLAGS));
        u64 a[5] = { Mgr, pname, cc, fl, 0 }; gcall(c, s, FN_SPAWN, a, 5, 0, 0, 0);
        e = find_entity(c, s, G, nm);
        if (e) { u64 a1[1] = { e }; gcall(c, s, FN_POSTCREATE, a1, 1, 0, 0, 0); *(u32*)(M + e + 888) = 0; }
        logf_("death: prop %s -> %llx", nm, (unsigned long long)e);
    }
    if (e && !rd64(e + 0x1A8)) attach_puppet(c, s, e, nm, "");
    if (0 && e) {   /* lights off: user wants them kept */
        char lua[400], out[16];
        snprintf(lua, sizeof lua, "for _,k in ipairs({'OMNILIGHT','SPOTLIGHT','SEGMENTLIGHT','DIRLIGHT','LIGHTING'}) do pcall(Game.DisableEntityComponent, '%s', k) end", nm);
        lua_eval(c, s, lua, out, sizeof out);
    }
    return e;
}
static void timeline_play(CPU* c, Scratch* s, u64 e, u64 crc) {
    u64 k = sc_alloc(s, 16); *(u64*)(M + k) = crc; u64 a[3] = { e, k, 0 }; gcall(c, s, 0x8D81828ull, a, 3, 0, 0, 0);
}
static int g_death_only;   /* debug: 1 = zero suit only, 2 = parts only */
static void death_swap(CPU* c, Scratch* s, u64 G, u64 P) {
    char nz[24], np[24]; snprintf(nz, sizeof nz, "CoopDeadZero%d", g_pi); snprintf(np, sizeof np, "CoopDeadParts%d", g_pi);
    g_dz = death_prop(c, s, G, nz, 0x7A7C3DD8ull);
    g_ds = death_prop(c, s, G, np, 0x7A7C3DE0ull);
    u64 v = sc_alloc(s, 32); float* pv = (float*)(M + v);
    pv[0] = rdf(P + E_POS_X); pv[1] = rdf(P + E_POS_Y) - (g_remote.form ? 110.f : 0.f); pv[2] = rdf(P + E_POS_Z); pv[3] = 0;
    g_death_base[0] = pv[0]; g_death_base[1] = pv[1] - g_death_rise; g_death_base[2] = pv[2];   /* the rise continues from here */
    pv[4] = rdf(P + E_ANG); pv[5] = rdf(P + E_ANG + 4); pv[6] = rdf(P + E_ANG + 8); pv[7] = 0;
    int right = rdf(P + 0x38 + 8) > 0.f;
    u64 es[2] = { (g_death_only & 3) == 2 ? 0 : g_dz, (g_death_only & 3) == 1 ? 0 : g_ds };
    for (int i = 0; i < 2; i++) {
        u64 e = es[i]; if (!e) continue;
        u64 a[3] = { e, v, 1 }; gcall(c, s, rd64(rd64(e) + E_VT_SETPOS), a, 3, 0, 0, 0);
        u64 b[3] = { e, v + 16, 1 }; gcall(c, s, rd64(rd64(e) + E_VT_SETANG), b, 3, 0, 0, 0);
    }
    u64 h[2] = { P, 0 }; gcall(c, s, 0x82384FCull, h, 2, 0, 0, 0);            /* hide the puppet */
    if (rd64(P + 0x2E8)) { u64 t[1] = { rd64(P + 0x2E8) }; gcall(c, s, 0x8A30C3Cull, t, 1, 0, 0, 0); }
    { u64 k = sc_alloc(s, 16); *(u64*)(M + k) = CRC_DEATH_SHORT; u64 a[2] = { P, k }; gcall(c, s, 0x8D8194Cull, a, 2, 0, 0, 0); }
    { u64 a[2] = { P, 0 }; gcall(c, s, FN_ENABLE, a, 2, 0, 0, 0); }   /* switched off, not only hidden: the glow's box light goes with it */
    for (int i = 0; i < 2; i++) {
        u64 e = es[i]; if (!e) continue;
        u64 en[2] = { e, 1 }; gcall(c, s, FN_ENABLE, en, 2, 0, 0, 0);
        u64 an = rd64(e + 0x220);
        if (an && !(g_death_only & 8)) {
            u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = 1;
            u64 mk = sc_alloc(s, 16); *(u32*)(M + mk) = rd32(rd64(0x9CC0CE0ull));
            u64 a[7] = { an, right ? CRC_DEATHRIGHT : CRC_DEATHLEFT, CRC_FULLBODY, fl, rd64(0x9CD60D8ull), rd64(GOT_ACTCTX), mk };
            gcall(c, s, FN_PLAYACTION, a, 7, 0, 0, 0);
        }
        if (!(g_death_only & 4)) timeline_play(c, s, e, CRC_POWERSUIT);
    }
    logf_("death: swap at %.0f %.0f (%s), props %llx %llx", pv[0], pv[1], right ? "right" : "left", (unsigned long long)g_dz, (unsigned long long)g_ds);
}
/* each frame of the death: float up (puppet first, then the props); blink the props in their last second */
/* middle of my screen: camera object F_90E7080(F_8DF4CEC(G)), position at +0x38 (x, y) */
static int screen_center(CPU* c, Scratch* s, float* x, float* y) {
    u64 G = rd64(rd64(GOT_GAME)); if (!G) return 0;
    u64 a0[1] = { G }; u64 cam = gcall(c, s, 0x8DF4CECull, a0, 1, 0, 0, 0);
    if (!cam) return 0;
    u64 a1[1] = { cam }; cam = gcall(c, s, 0x90E7080ull, a1, 1, 0, 0, 0);
    if (!cam) return 0;
    *x = rdf(cam + 0x38); *y = rdf(cam + 0x3C);
    return *x != 0 || *y != 0;
}
static void death_float(CPU* c, Scratch* s, u64 P, DWORD t, int swapped) {
    /* 0-1 s: glide from where it died to the middle of my screen (my Samus + 150 up: the camera follows her);
       then rise 60 units a second */
    static float from_[MAXPL][3]; float* from = from_[g_pi];
    if (t < 20) { from[0] = rdf(P + E_POS_X); from[1] = rdf(P + E_POS_Y); from[2] = rdf(P + E_POS_Z); }
    float cx = from[0], cy = from[1];
    if (screen_center(c, s, &cx, &cy)) cy -= 100.f;   /* body centred, not the feet */
    float k = t < 1000 ? t / 1000.f : 1.f; k = k * k * (3.f - 2.f * k);   /* smoothstep */
    g_death_rise = t > 1000 ? (t - 1000) * 0.06f : 0.f;
    u64 v = sc_alloc(s, 16); float* pv = (float*)(M + v);
    if (!swapped) {
        pv[0] = from[0] + (cx - from[0]) * k; pv[1] = from[1] + (cy - from[1]) * k + g_death_rise; pv[2] = from[2]; pv[3] = 0;
        u64 a[3] = { P, v, 1 }; gcall(c, s, rd64(rd64(P) + E_VT_SETPOS), a, 3, 0, 0, 0);
        return;
    }
    pv[0] = g_death_base[0]; pv[1] = g_death_base[1] + g_death_rise; pv[2] = g_death_base[2]; pv[3] = 0;
    u64 es[2] = { g_dz, g_ds };
    for (int i = 0; i < 2; i++) if (es[i]) {
        u64 a[3] = { es[i], v, 1 }; gcall(c, s, rd64(rd64(es[i]) + E_VT_SETPOS), a, 3, 0, 0, 0);
    }
}
/* the screen fade the game's own death uses (F_9058C14(G+4160, float rgb[3], s0, s1, s2); white: 0.1 / 0.2 / 1,
   back: 0.75 / 1 / 1) */
static void screen_fade(CPU* c, Scratch* s, int white) {
    u64 G = rd64(rd64(GOT_GAME)); if (!G) return;
    u64 rgb = sc_alloc(s, 16); float* f = (float*)(M + rgb);
    f[0] = f[1] = f[2] = white ? 1.f : 0.f; f[3] = 0;
    u64 a[2] = { G + 4160, rgb };
    f[0] = f[1] = f[2] = 1.f;   /* white both ways: fade to it, then fade it out */
    float t[3] = { white ? 0.3f : 0.6f, white ? 1.f : 0.f, 1.f };   /* duration, target opacity, 1 */
    int ok = 0; gcall(c, s, 0x9058C14ull, a, 2, t, 3, &ok);
    logf_("death: screen fade %s (ok %d)", white ? "to white" : "back", ok);
}
static void death_props_off(CPU* c, Scratch* s) {
    u64 es[2] = { g_dz, g_ds };
    for (int i = 0; i < 2; i++) if (es[i]) { u64 a[2] = { es[i], 0 }; gcall(c, s, FN_ENABLE, a, 2, 0, 0, 0); }
}

static int g_wait_gone_[MAXPL] = { 1, 1, 1, 1 };   /* also at module load: a reused puppet may carry old state (death glow, camera shake) */
#define g_wait_gone (g_wait_gone_[g_pi])
/* ---- the other player on the minimap (CMinimapManager = *(G+8744); custom markers at mgr+0xD643F0: values
   (280 bytes each), ids u32*, count u32; F_8EAA584(mgr, type, float pos[2]*, CStrId* target, slot) -> id;
   F_8EA59A0(mgr, el, 0) refreshes the icon; F_8EAAA48(mgr, id) deletes). Markers are saved with the game: ours uses the
   rarest type and is removed whenever it isn't needed; leftovers of that type are cleared at start. ---- */
#define MK_TYPE 8u
static u32 g_mk_id_[MAXPL]; static int g_mk_on_[MAXPL], g_mk_swept, g_mk_selfdel;
#define g_mk_id (g_mk_id_[g_pi])
#define g_mk_on (g_mk_on_[g_pi])
static int mk_owner(u64 mgr, u64 el);
static u64 mk_mgr(u64 G) { u64 m = rd64(G + 8744); return gptr(m) ? m : 0; }
static u64 mk_find(u64 mgr, u32 id) {
    u64 vals = rd64(mgr + 0xD643F0), ids = rd64(mgr + 0xD643F0 + 8); u32 n = rd32(mgr + 0xD643F0 + 16);
    if (!gptr(vals) || !gptr(ids) || n > 64) return 0;
    for (u32 i = 0; i < n; i++) if (rd32(ids + 4 * i) == id) return vals + 280ull * i;
    return 0;
}
static void mk_delete(CPU* c, Scratch* s, u64 G) {
    u64 mgr = mk_mgr(G);
    if (g_mk_on && mgr && mk_find(mgr, g_mk_id)) { g_mk_selfdel = 1; u64 a[2] = { mgr, g_mk_id }; gcall(c, s, 0x8EAAA48ull, a, 2, 0, 0, 0); g_mk_selfdel = 0; logf_("minimap: peer marker removed"); }
    g_mk_on = 0;
}
static void mk_frame(CPU* c, Scratch* s, u64 G, int show) {
    u64 mgr = mk_mgr(G); if (!mgr) return;
    if (!g_mk_swept) {   /* leftovers of our type from an earlier session (saved with the game) */
        g_mk_swept = 1;
        for (int guard = 0; guard < 8; guard++) {
            u64 vals = rd64(mgr + 0xD643F0), ids = rd64(mgr + 0xD643F0 + 8); u32 n = rd32(mgr + 0xD643F0 + 16), id = 0;
            if (!gptr(vals) || !gptr(ids) || n > 64) break;
            for (u32 i = 0; i < n; i++) if (rd32(vals + 280ull * i) == MK_TYPE) { id = rd32(ids + 4 * i); break; }
            if (!id) break;
            u64 a[2] = { mgr, id }; gcall(c, s, 0x8EAAA48ull, a, 2, 0, 0, 0); logf_("minimap: removed a stale peer marker %u", id);
        }
    }
    if (!show) { if (g_mk_on) mk_delete(c, s, G); return; }
    float x = g_remote.x, y = g_remote.y - 110.f;   /* lines up with the local helmet icon (player y - 110) */
    u64 el = g_mk_on ? mk_find(mgr, g_mk_id) : 0;
    if (!el) {
        u64 pos = sc_alloc(s, 16); ((float*)(M + pos))[0] = x; ((float*)(M + pos))[1] = y;
        u64 tg = sc_alloc(s, 16); *(u64*)(M + tg) = rd64(rd64(0x9CBF068ull)) + 16;
        u64 a[5] = { mgr, MK_TYPE, pos, tg, 0 };
        g_mk_id = (u32)gcall(c, s, 0x8EAA584ull, a, 5, 0, 0, 0); g_mk_on = 1;
        logf_("minimap: peer marker created (id %u)", g_mk_id);
        return;
    }
    float* f = (float*)(M + el);
    f[9] = x; f[10] = y; f[11] = x - 100.f; f[12] = y; f[13] = x + 100.f; f[14] = y + 200.f;   /* +36 pos, +44 box */
    u64 a[3] = { mgr, el, 0 }; gcall(c, s, 0x8EA59A0ull, a, 3, 0, 0, 0);
}

/* hooks (game code patches): the draw pass makes our marker a tinted Samus helmet ("Samus" def [0x9D0EF28] in slot 0,
   "SamusGlow" [0x9D2D920] in the back slot, rgb at slot+32); removal is refused; on the pause map the marker is hidden
   from the marker UI and the button legend shows the player's name instead of "place marker" */
/* our own icons (mod: minimap.bmmdef defs "CoopSamus1".."4", atlas row 7): their CStrIds, made once */
static u64 g_coop_icon_key[5];
static u64 mk_def_key(u64 mgr, u64 key) {
    u64 D = rd64(mgr + 96); if (!gptr(D) || !key) return 0;
    u32 n = rd32(D + 184); u64 keys = rd64(D + 176), vals = rd64(D + 168);
    if (!gptr(keys) || !gptr(vals) || n > 4096) return 0;
    for (u32 i = 0; i < n; i++) if (rd64(keys + 8ull * i) == key) return vals + 200ull * i;
    return 0;
}
static u64 coop_icon_def(u64 mgr, int slot) { return mk_def_key(mgr, g_coop_icon_key[slot >= 1 && slot <= 4 ? slot : 1]); }
static void coop_icon_keys(CPU* c, Scratch* s) {
    if (g_coop_icon_key[1]) return;
    for (int k = 1; k <= 4; k++) {
        char nm[16]; snprintf(nm, sizeof nm, "CoopSamus%d", k);
        u64 out = sc_alloc(s, 16); *(u64*)(M + out) = 0;
        u64 a[3] = { out, sc_str(s, nm), 1 }; gcall(c, s, 0x80053D4ull, a, 3, 0, 0, 0);
        g_coop_icon_key[k] = rd64(out);
    }
    logf_("minimap: coop icon ids %llx %llx %llx %llx", (unsigned long long)g_coop_icon_key[1], (unsigned long long)g_coop_icon_key[2],
          (unsigned long long)g_coop_icon_key[3], (unsigned long long)g_coop_icon_key[4]);
}
static u64 mk_def(u64 mgr, u64 idptr) {
    u64 D = rd64(mgr + 96), key = rd64(rd64(idptr)); if (!gptr(D)) return 0;
    u32 n = rd32(D + 184); u64 keys = rd64(D + 176), vals = rd64(D + 168);
    if (!gptr(keys) || !gptr(vals) || n > 4096) return 0;
    for (u32 i = 0; i < n; i++) if (rd64(keys + 8ull * i) == key) return vals + 200ull * i;
    return 0;
}
void coop_marker_draw_impl(CPU* c) {
    M = c->mem;
    u64 el = c->x[20], mgr = c->x[19];
    if (!gptr(el) || rd32(el) != MK_TYPE) return;
    int who = mk_owner(mgr, el); if (who < 0) return;
    u64 main = c->x[24], back = c->x[26];
    u64 own = coop_icon_def(mgr, g_remote_[who].slot);   /* our helmet icon when the icon mod is installed */
    u64 d0 = own ? own : mk_def(mgr, 0x9D0EF28ull), d2 = mk_def(mgr, 0x9D2D920ull);
    const float* rgb = slot_rgb(g_remote_[who].slot);
    static const float white[3] = { 1.f, 1.f, 1.f };   /* the helmet in its own colours; the glow carries the player colour */
    if (gptr(main) && d0) { *(u64*)(M + main) = d0; memcpy(M + main + 32, white, 12); }
    if (gptr(back) && d2) { *(u64*)(M + back) = d2; memcpy(M + back + 32, rgb, 12); }
}
void coop_selficon_impl(CPU* c) {   /* my own minimap helmet: glow in my colour (player 1: as is) */
    M = c->mem;
    u64 node = c->x[23]; if (!gptr(node)) return;
    u64 G = rd64(rd64(GOT_GAME)), mgr = G ? rd64(G + 8744) : 0;
    u64 own = gptr(mgr) ? coop_icon_def(mgr, g_slot) : 0;
    if (own) { *(u64*)(M + node + 12) = own; static const float w[3] = { 1, 1, 1 }; memcpy(M + node + 12 + 32, w, 12); }
    if (g_slot != 1) memcpy(M + node + 2812 + 32, slot_rgb(g_slot), 12);
}
static int mk_owner(u64 mgr, u64 el) {   /* whose marker this element is (-1: not ours) */
    for (int i = 0; i < MAXPL; i++) if (g_mk_on_[i] && mk_find(mgr, g_mk_id_[i]) == el) return i;
    return -1;
}
static int mk_ours(u32 id) { for (int i = 0; i < MAXPL; i++) if (g_mk_on_[i] && g_mk_id_[i] == id) return 1; return 0; }
u64 coop_marker_del_impl(u64 id) {
    return !g_mk_selfdel && mk_ours((u32)id);   /* nobody but us removes the other players' markers */
}
u64 coop_marker_delall_impl(u64 cp) {   /* "remove all": every marker except the other player's */
    CPU* c = (CPU*)cp; M = c->mem;
    int any = 0; for (int i = 0; i < MAXPL; i++) any |= g_mk_on_[i];
    if (!any) return 0;
    u64 mgr = c->x[0], lr = c->x[30], sp = c->x[31];
    Scratch s = { sp - 0x1000, sp - 0x1000 };
    for (int guard = 0; guard < 16; guard++) {
        u64 vals = rd64(mgr + 0xD643F0), ids = rd64(mgr + 0xD643F0 + 8); u32 n = rd32(mgr + 0xD643F0 + 16), id = 0;
        if (!gptr(vals) || !gptr(ids) || n > 64) break;
        for (u32 i = 0; i < n; i++) { u32 k = rd32(ids + 4 * i); if (!mk_ours(k)) { id = k; break; } }
        if (!id) break;
        u64 a[2] = { mgr, id }; gcall(c, &s, 0x8EAAA48ull, a, 2, 0, 0, 0);
    }
    c->x[30] = lr; c->x[31] = sp;
    return 1;
}
/* ---- the pause map's caption (GUI label "Inspector-Label" of the map menu, F_8B3E950 keeps it at menu+592):
   the hovered icon's sInspectorLabel goes to CLabel::SetText F_91F1468(label, base::wstring*, force); the string is
   F_806BB38(str, const char* utf8) .. F_806BE44(str), +8 = u32 characters, +16 = length. The Samus icon's caption
   ("#MAP_ICON_SAMUS", our CoopSamus icons too) becomes this player's name; the other player's marker shows theirs. */
#define FN_LABEL_SETTEXT 0x91F1468ull
#define FN_WSTR_MAKE     0x806BB38ull
#define FN_WSTR_FREE     0x806BE44ull
static u64 g_insp;            /* the inspector label (the one that gets "#MAP_ICON_..." texts) */
static char g_insp_text[64];  /* what the game last put there */
static int g_label_in;
static void wstr_read(u64 str, char* out, size_t n) {
    u64 d = rd64(str + 8); u32 len = rd32(str + 16); size_t k = 0;
    if (GADDR_OK(d) && len < 256) for (u32 i = 0; i < len && k + 1 < n; i++) { u32 ch = rd32(d + 4ull * i); out[k++] = ch >= 32 && ch < 127 ? (char)ch : '?'; }
    out[k] = 0;
}
static void label_set(CPU* c, Scratch* s, u64 label, const char* text, u64 force) {
    u64 str = sc_alloc(s, 64); memset(M + str, 0, 64);
    u64 a[2] = { str, sc_str(s, text) }; gcall(c, s, FN_WSTR_MAKE, a, 2, 0, 0, 0);
    g_label_in = 1; u64 b[3] = { label, str, force }; gcall(c, s, FN_LABEL_SETTEXT, b, 3, 0, 0, 0); g_label_in = 0;
    u64 f[1] = { str }; gcall(c, s, FN_WSTR_FREE, f, 1, 0, 0, 0);
}
/* DEBUG (finding the map caption): every text a GUI label or text object gets, once per (object, text), 400 at most */
static void text_seen(const char* kind, u64 obj, const char* t) {
    static u64 seen[400]; static int n;
    u64 h = 1469598103934665603ull ^ obj; for (const char* q = t; *q; q++) h = (h ^ (u8)*q) * 1099511628211ull;
    for (int i = 0; i < n; i++) if (seen[i] == h) return;
    if (n == 400) return;
    seen[n++] = h;
    logf_("text: %s %llx \"%s\"", kind, (unsigned long long)obj, t);
}
u64 coop_ctext_text_impl(u64 cp) {   /* CText SetText F_8B8B8B0(text, wstring*): watched only, for now */
    CPU* c = (CPU*)cp; M = c->mem;
    if (!gptr(c->x[0]) || !gptr(c->x[1])) return 0;
    char t[64]; wstr_read(c->x[1], t, sizeof t);
    text_seen("ctext", c->x[0], t);
    return 0;
}
u64 coop_label_text_impl(u64 cp) {
    CPU* c = (CPU*)cp; M = c->mem;
    if (g_label_in || !gptr(c->x[0]) || !gptr(c->x[1])) return 0;
    char t[64]; wstr_read(c->x[1], t, sizeof t);
    text_seen("label", c->x[0], t);
    if (strncmp(t, "#MAP_ICON_", 10)) return 0;
    if (g_insp != c->x[0]) { g_insp = c->x[0]; logf_("map: inspector label %llx", (unsigned long long)g_insp); }
    snprintf(g_insp_text, sizeof g_insp_text, "%s", t);
    if (strcmp(t, "#MAP_ICON_SAMUS")) return 0;
    u64 lr = c->x[30], sp = c->x[31];
    Scratch s = { sp - 0x1000, sp - 0x1000 };
    label_set(c, &s, c->x[0], g_name, c->x[2]);
    c->x[30] = lr; c->x[31] = sp;
    return 1;
}

static u64 g_name_strid; static int g_hover_in; static volatile int g_peer_hover; static u32 g_peer_hover_frame;   /* hover: player id + 1 */
static volatile int g_tp_to;   /* the player teleported to (id) */
/* ---- teleport to the other player (map: A on their marker). Once a minute, same area, not while they are in Morph
   Ball (a tunnel), in a scene or dead. The map is closed first (+ press injected by coop_input); the move happens on
   the first running frame: the local Samus gets their position (entity SETPOS) and the camera snaps (F_90E96CC, as
   Game.TeleportEntityToRawPos does). ---- */
#define PAD_A    (1ull << 0)
#define PAD_PLUS (1ull << 10)
#define PAD_B    (1ull << 1)
#define TP_COOLDOWN 60000u
static volatile int g_tp_press, g_tp_inject;
static int g_tp_pending; static DWORD g_tp_asked, g_tp_last;
static char g_my_scenario[24];
static void tp_frame_(CPU* c, Scratch* s, u64 G, u64 me, int ingame, DWORD now);
static int tp_wait_s(void) { DWORD now = GetTickCount(); return g_tp_last && now - g_tp_last < TP_COOLDOWN ? (int)((TP_COOLDOWN - (now - g_tp_last) + 999) / 1000) : 0; }
static const char* tp_refusal(void) {
    if (!g_tp) return "- teleport is off in this room";
    if (!g_have_remote || GetTickCount() - g_remote_tick > 3000 || !g_remote.ingame) return "is not in the game";
    if (g_remote.dead) return "is down";
    if (g_remote.scene) return "is in a cutscene";
    if (g_remote.form) return "is in Morph Ball: try again when they stand up";
    if (g_remote.scenario[0] && g_my_scenario[0] && strcmp(g_remote.scenario, g_my_scenario)) return "is in another area (teleport works within the same area for now)";
    return 0;
}
static void tp_frame(CPU* c, Scratch* s, u64 G, u64 me, int ingame) {
    DWORD now = GetTickCount();
    int keep = g_pi; g_pi = g_tp_to & 3;
    tp_frame_(c, s, G, me, ingame, now);
    g_pi = keep;

}
static void tp_frame_(CPU* c, Scratch* s, u64 G, u64 me, int ingame, DWORD now) {
    if (g_tp_press) {
        g_tp_press = 0;
        const char* why = tp_refusal(); int w = tp_wait_s();
        if (g_tp_pending) ;
        else if (w) ov_note("Teleport ready in %d s", w);
        else if (why) ov_note("Can't teleport: %s %s", g_remote.name, why);
        else { g_tp_pending = 1; g_tp_asked = now; g_tp_inject = 6; ov_note("Teleporting to %s...", g_remote.name); logf_("teleport: asked (to %s at %.0f %.0f)", g_remote.name, g_remote.x, g_remote.y); }
    }
    if (!g_tp_pending) return;
    if (now - g_tp_asked > 8000) { g_tp_pending = 0; ov_note("Teleport cancelled"); logf_("teleport: cancelled (map still open after 8 s)"); return; }
    if (!ingame || !me || g_local_paused || g_local_cutscene) return;   /* wait for the map to close */
    const char* why = tp_refusal();
    if (why) { g_tp_pending = 0; ov_note("Can't teleport: %s %s", g_remote.name, why); return; }
    u64 v = sc_alloc(s, 16); float* pv = (float*)(M + v);
    pv[0] = g_remote.x; pv[1] = g_remote.y; pv[2] = rdf(me + E_POS_Z); pv[3] = 0;
    u64 a[3] = { me, v, 1 }; gcall(c, s, rd64(rd64(me) + E_VT_SETPOS), a, 3, 0, 0, 0);
    u64 g1[1] = { G }; u64 cam = gcall(c, s, 0x8DF4CECull, g1, 1, 0, 0, 0);
    if (cam) { u64 a2[2] = { cam, 1 }; gcall(c, s, 0x90E96CCull, a2, 2, 0, 0, 0); }
    g_tp_pending = 0; g_tp_last = now;
    ov_note("Teleported to %s", g_remote.name);
    logf_("teleport: done -> %.0f %.0f (camera %llx)", pv[0], pv[1], (unsigned long long)cam);
}
/* ---- the pause map caption (top centre, under "Items"): the map menu keeps its text at menu+1232 (a CStrId, set by
   F_8B48B30 from the hovered icon, a string assigned from const char*) and F_8B45434(menu) puts it in the caption label (menu+600) with
   F_91F1424(label, CStrId*). At that function's start the text is swapped: the Samus icon (#MAP_ICON_SAMUS) shows this
   player's name, the other player's marker theirs. */
#define FN_STR_ASSIGN  0x8083AA0ull   /* (string* dst, const string* src): copies the text (F_8083BC8: len+1 bytes, strcpy) */
#define FN_WSTR_FROMID 0x806BC00ull   /* (wstring* out, const string*) */
/* a source string for FN_STR_ASSIGN: +0 char*, +8 u32 length, +32 hash (-1: not computed, as the game's clear writes) */
static u64 str_src(Scratch* s, const char* t) {
    u64 b = sc_alloc(s, 48); memset(M + b, 0, 48);
    *(u64*)(M + b) = sc_str(s, t); *(u32*)(M + b + 8) = (u32)strlen(t); *(u64*)(M + b + 32) = ~0ull;
    return b;
}
u64 coop_map_caption_impl(u64 cp) {
    CPU* c = (CPU*)cp; M = c->mem;
    u64 menu = c->x[0];
    if (!gptr(menu) || g_call_failed) return 0;
    u64 lr = c->x[30], sp = c->x[31];
    Scratch s = { sp - 0x1000, sp - 0x1000 };
    char t[64] = "";
    {   /* the current text, read as the game does */
        u64 w = sc_alloc(&s, 64); memset(M + w, 0, 64);
        u64 a[2] = { w, menu + 1232 }; gcall(c, &s, FN_WSTR_FROMID, a, 2, 0, 0, 0);
        wstr_read(w, t, sizeof t);
        u64 f[1] = { w }; gcall(c, &s, FN_WSTR_FREE, f, 1, 0, 0, 0);
    }
    static char last[64]; static int peer_last;
    int peer = g_peer_hover;   /* set by the hover check while the cursor rests on a player's marker (id + 1) */
    if (peer) g_pi = peer - 1;
    if (strcmp(t, last) || peer != peer_last) logv_("map: caption \"%s\"%s (menu %llx)", t, peer ? " - their marker" : "", (unsigned long long)menu);
    snprintf(last, sizeof last, "%s", t); peer_last = peer;
    const char* want = 0;
    char hint[64];
    if (peer && g_remote.name[0]) {
        int w = tp_wait_s();
        if (!g_tp) snprintf(hint, sizeof hint, "%s", g_remote.name);
        else if (w) snprintf(hint, sizeof hint, "%s   TELEPORT IN %d s", g_remote.name, w);
        else snprintf(hint, sizeof hint, "%s   (A) TELEPORT", g_remote.name);
        want = hint;
    }
    else if (!strcmp(t, "#MAP_ICON_SAMUS") || !strcmp(t, "SAMUS")) want = g_name;
    if (want && strcmp(t, want)) {
        u64 a[2] = { menu + 1232, str_src(&s, want) }; gcall(c, &s, FN_STR_ASSIGN, a, 2, 0, 0, 0);
    }
    pi_focus();
    c->x[30] = lr; c->x[31] = sp; c->x[0] = menu;
    return 0;
}
u64 coop_marker_hover_impl(u64 cp) {
    CPU* c = (CPU*)cp; M = c->mem;
    int any = 0; for (int i = 0; i < MAXPL; i++) any |= g_mk_on_[i];
    if (g_hover_in || !any) return 0;
    u64 lr = c->x[30], sp = c->x[31];
    Scratch s = { sp - 0x1000, sp - 0x1000 };
    g_hover_in = 1; u64 a[1] = { c->x[0] }; u64 r = gcall(c, &s, 0x8B02628ull, a, 1, 0, 0, 0); g_hover_in = 0;
    c->x[30] = lr; c->x[31] = sp;
    int peer = gptr(r) && rd32(r) == MK_TYPE;
    int who = -1;
    if (peer) { u64 G = rd64(rd64(GOT_GAME)), mgr = G ? mk_mgr(G) : 0; who = mgr ? mk_owner(mgr, r) : -1; }
    g_peer_hover = who + 1; g_peer_hover_frame = g_frame;   /* the caption (map_caption) shows their name */
    c->x[0] = peer ? 0 : r;
    return 1;
}
static void mk_name(CPU* c, Scratch* s) {   /* the other player's name as a CStrId, once */
    static char made_[MAXPL][32];   /* per player: one shared name made it again every second with 3+ players */
    char* made = made_[g_pi];
    if (!g_remote.name[0] || !strcmp(made, g_remote.name)) return;
    u64 out = sc_alloc(s, 16); *(u64*)(M + out) = 0;
    u64 a[3] = { out, sc_str(s, g_remote.name), 1 }; gcall(c, s, 0x80053D4ull, a, 3, 0, 0, 0);
    g_name_strid = rd64(out); snprintf(made, 32, "%s", g_remote.name);
    logf_("minimap: name id for %s = %llx", g_remote.name, (unsigned long long)g_name_strid);
}

static void puppet_spawn(CPU* c, Scratch* s, u64 G) {
    u64 Mgr = rd64(rd64(GOT_ACTORMGR)), ids = rd64(GOT_IDS);
    if (!Mgr || !ids) return;
    u64 old = find_entity(c, s, G, PUPPET_NAME);          /* after a hot reload the puppet is still there */
    /* after a hot reload the puppets are kept and taken over (found existing, below): deleting one that a reloaded
       module had spawned crashed the game's deletion pass (a jump to 0), with 2 players or 4 */
    if (old && (g_reloaded || (g_wait_gone == 1 && !g_puppet && g_frame < 600))) {   /* a reload / module load: take it over */
        g_reloaded = 0; g_wait_gone = 0; logf_("puppet: %s kept after the reload", PUPPET_NAME);
    }
    g_reloaded = 0;
    if (g_wait_gone) {
        if (old || find_entity(c, s, G, BALL_NAME)) { g_spawn_tries = 0; return; }   /* still being deleted */
        g_wait_gone = 0; logf_("puppet: old puppets gone, spawning");
    }
    if (old) { g_puppet = old; g_puppet_scn = rd64(G + 0x608); logf_("puppet: found existing %llx", (unsigned long long)old); return; }
    u64 name = sc_str(s, PUPPET_NAME);
    u64 pname = sc_alloc(s, 16); *(u64*)(M + pname) = name;
    u64 fl = sc_alloc(s, 16); *(u32*)(M + fl) = rd32(rd64(GOT_SPAWNFLAGS));
    u64 a[5] = { Mgr, pname, ids + 0x1F08, fl, 0 };
    int ok; u64 r = gcall(c, s, FN_SPAWN, a, 5, 0, 0, &ok);
    u64 e = find_entity(c, s, G, PUPPET_NAME);
    logf_("puppet: spawn -> %llx (ok %d, flags %x), lookup %llx", (unsigned long long)r, ok, rd32(rd64(GOT_SPAWNFLAGS)), (unsigned long long)e);
    if (e) {
        g_puppet = e; g_puppet_scn = rd64(G + 0x608);
        u64 a1[1] = { e }; gcall(c, s, FN_POSTCREATE, a1, 1, 0, 0, 0);    /* what the player spawn does next */
        u64 a2[2] = { e, 1 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
        logf_("puppet: post-create and enable done, enabled byte %d", *(u8*)(M + e + 0x1B4));
    }
}

static void puppet_place(CPU* c, Scratch* s) {
    u64 vt = rd64(g_puppet);
    /* component IsEnabled (F_8254BC8) needs owner+0x1B4 and (owner+0x1B0 clear or owner+0x1A8 set). +0x1A8 is the container
       (area) the entity is attached to; a spawned entity has none, so all its components read disabled. Attach it to
       the local player's container, as the engine does (F_91A7770(container, entity)). */
    if (!rd64(g_puppet + 0x1A8)) {
        u64 G = rd64(rd64(GOT_GAME));
        u64 h = rd64(G + G_PLAYER_CURRENT), pl = h ? rd64(h + 0x10) : 0;
        u64 box = pl ? rd64(pl + 0x1A8) : 0;
        if (box) {
            u64 a2[2] = { box, g_puppet };
            int ok = 0; gcall(c, s, FN_ATTACH, a2, 2, 0, 0, &ok);
            logf_("puppet: attached to container %llx (ok %d) -> +0x1A8 %llx", (unsigned long long)box, ok,
                  (unsigned long long)rd64(g_puppet + 0x1A8));
            /* it is a full Samus: it must not read the pad, move, collide, take damage or shoot by itself */
            char lua[400];
            snprintf(lua, sizeof lua, "for _,k in ipairs({'INPUT','MOVEMENT','COLLISION','LIFE','AIM','GUN'}) do "
                     "pcall(Game.DisableEntityComponent, '%s', k) end", PUPPET_NAME);
            run_lua(c, s, lua);
        }
    }
    u64 v = sc_alloc(s, 16);
    float* pv = (float*)(M + v);
    pv[0] = g_remote.x; pv[1] = g_remote.y; pv[2] = g_remote.z; pv[3] = 0;
    u64 a[3] = { g_puppet, v, 1 };
    gcall(c, s, rd64(vt + E_VT_SETPOS), a, 3, 0, 0, 0);
    pv[0] = g_remote.ax; pv[1] = g_remote.ay; pv[2] = g_remote.az;
    gcall(c, s, rd64(vt + E_VT_SETANG), a, 3, 0, 0, 0);
}

/* ---- frame ---- */

/* each controller poll (main thread): a game whose window is not in front sees no input (the runtime reads the pads
   and the keyboard for every running game, and two games on one PC would both move) */
static int coop_input(SwrPad* p) {
    /* the runtime knows on every system (API 6); with older ones Windows asks itself and Linux lets it through */
#if SWR_PLUGIN_API_VERSION >= 6
    if (!(SWR_HAS(A, SwrPluginApi, window_focused) ? A->window_focused() : plat_window_focused())) return 1;
#else
    if (!plat_window_focused()) return 1;
#endif
    {   /* the join screen: the game gets nothing, B leaves it (and stays held back from the menu until it is let go) */
        static u64 pb; static int swallow; u64 b = p->buttons;
        if (g_sy_modal) {
            if ((b & PAD_B) && !(pb & PAD_B)) InterlockedExchange(&g_sy_cancel, 1);
            pb = b; swallow = 1; return 1;
        }
        pb = b;
        if (swallow) { if (b & (PAD_A | PAD_B)) p->buttons &= ~(PAD_A | PAD_B); else swallow = 0; }
    }
    /* teleport: A on the other player's map marker (the map's own A, place marker, is not given that press; X stays
       the global map); then the mod closes the pause screen with a short + press */
    static u64 prev;
    int hov = g_peer_hover;
    u64 b = p->buttons;
    if (g_tp && hov && (b & PAD_A) && !(prev & PAD_A)) { g_tp_to = hov - 1; g_tp_press = 1; }
    prev = b;
    if (g_tp && hov) p->buttons &= ~PAD_A;
    if (g_tp_inject > 0) { if (g_tp_inject > 3) p->buttons |= PAD_PLUS; else p->buttons &= ~PAD_PLUS; g_tp_inject--; }
    return 0;
}

/* ---- UI (plugin API): the ONLINE tab in the F1 menu, player cards on the HUD, notices ----
   The game thread fills the shared state below every 10 frames; the render thread draws from it. Changes made in the
   tab (name, connection) wait in g_pend until the next game frame applies them. */
typedef struct { char name[17]; u8 slot, connected, paused, boss, dead, self, ingame, have_inv; u16 life, life_max, mis, mis_max, pb, pb_max, ae, ae_max; } CoopCard;
static CoopCard g_cards[4]; static int g_ncards; static char g_status[96]; static int g_hud_hidden;
static struct { char name[17]; int name_set; int port; char peer[64]; int net_cmd, net_arg; int room_dirty; char chat[101]; int chat_set; } g_pend;
enum { CMD_NONE, CMD_OPEN, CMD_CLOSE, CMD_CONNECT, CMD_DISCONNECT, CMD_KICK, CMD_BAN, CMD_UNKICK, CMD_UNBAN, CMD_ROLE };
/* what the ONLINE tab shows of the session (filled on the game thread) */
typedef struct { int id; u8 slot, me, host; char name[17], addr[24]; } LobbyRow;
typedef struct { int net, peer_ok, connected, n, nkicked, nbanned; LobbyRow row[MAXPL]; Blocked kicked[16], banned[32]; } LobbyView;
static LobbyView g_lobby;
/* chat (render thread draws, game thread receives and sends; under g_ui) */
#define CHAT_N 8
typedef struct { char name[17]; u8 slot; char text[101]; DWORD t; } ChatLine;
static ChatLine g_chat[CHAT_N]; static int g_nchat;
static volatile LONG g_chat_open, g_chat_focus;
static char g_chat_buf[101];
static void chat_add(const char* name, int slot, const char* text) {
    AcquireSRWLockExclusive(&g_ui);
    if (g_nchat == CHAT_N) { memmove(g_chat, g_chat + 1, sizeof(ChatLine) * (CHAT_N - 1)); g_nchat--; }
    ChatLine* l = &g_chat[g_nchat++];
    snprintf(l->name, sizeof l->name, "%s", name); l->slot = (u8)slot; snprintf(l->text, sizeof l->text, "%s", text); l->t = GetTickCount();
    ReleaseSRWLockExclusive(&g_ui);
}
static const char* RULE_NAMES[4] = { "Friendly fire", "Friendly fire can knock out", "Shared bosses", "Shared items" };
static int* rule_ptr(int i) { return i == 0 ? &g_ff : i == 1 ? &g_fk : i == 2 ? &g_sb : &g_si; }
static const char* RULE_KEYS[4] = { "friendly_fire", "friendly_kill", "shared_bosses", "shared_items" };
static char g_room_host[17]; static int g_room_have;   /* a joiner: the host's name, rules received */
static int g_room_clash;                               /* two hosts */
#define COL(r, g, b, a) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | ((u32)(a) << 24))
static const u32 SLOT_COL[5] = { COL(220, 220, 220, 255), COL(235, 45, 40, 255), COL(45, 120, 255, 255), COL(255, 215, 35, 255), COL(50, 225, 80, 255) };

/* a notice to this player: the overlay's small notice, bottom centre (never the game's HUD message box, which
   stops play until it is accepted) */
static void ov_note(const char* fmt, ...) {
    char t[128]; va_list a; va_start(a, fmt); vsnprintf(t, sizeof t, fmt, a); va_end(a);
    logf_("notice: %s", t);
    A->notice(t, 4.5f);
}
/* the room rules: the host sends them (every second, 3 times on a change); a joiner applies what came and tells the
   player what changed. Two hosts: each keeps its own rules (status shows it). */
static void room_send(int copies) {
    static u32 rev; if (!rev) rev = GetTickCount() | 1;   /* a restarted host: a new rev, so changes show */
    if (copies > 1) rev++;
    RoomPkt r; memset(&r, 0, sizeof r); r.magic = ROOM_MAGIC; r.rev = rev;
    r.ff = (u8)g_ff; r.fk = (u8)g_fk; r.sb = (u8)g_sb; r.si = (u8)g_si; r.dm = (u8)g_dm; r.tp = (u8)g_tp; r.sc = (u8)g_sc; snprintf(r.host, sizeof r.host, "%s", g_name);
    for (int i = 0; i < copies; i++) net_send((const char*)&r, sizeof r);
}
static void room_frame(int fresh) {
    int dirty; AcquireSRWLockExclusive(&g_ui); dirty = g_pend.room_dirty; g_pend.room_dirty = 0; ReleaseSRWLockExclusive(&g_ui);
    int got = InterlockedExchange(&g_room_new, 0);
    g_room_clash = g_host && GetTickCount() - g_room_tick < 3000;
    if (g_host) {
        if (dirty) room_send(3);
        else if (g_frame % 60 == 0) room_send(1);
        g_room_have = 0;
        return;
    }
    if (!got) return;
    RoomPkt r = g_room_in;
    int v[4] = { r.ff, r.fk, r.sb, r.si };
    if (!g_room_have || strcmp(g_room_host, r.host)) {   /* a (new) host: take its rules */
        snprintf(g_room_host, sizeof g_room_host, "%s", r.host);
        for (int i = 0; i < 4; i++) *rule_ptr(i) = v[i];
        g_dm = r.dm <= 2 ? r.dm : 0; g_tp = r.tp != 0; g_sc = r.sc != 0;
        if ((g_room_have || fresh) && GetTickCount() - g_load_tick > 3000) ov_note("%s is the host", r.host);
        g_room_have = 1;
        return;
    }
    for (int i = 0; i < 4; i++) if (*rule_ptr(i) != v[i]) { *rule_ptr(i) = v[i]; ov_note("%s: %s %s", r.host, RULE_NAMES[i], v[i] ? "ON" : "OFF"); }
    if (r.dm <= 2 && r.dm != g_dm) { g_dm = r.dm; ov_note("%s: on death, %s", r.host, DEATH_MODES[g_dm]); }
    if ((r.tp != 0) != g_tp) { g_tp = r.tp != 0; ov_note(g_tp ? "%s: teleport ON" : "%s: teleport OFF - stay together, a path closed behind someone can leave you stuck", r.host); }
    if ((r.sc != 0) != g_sc) { g_sc = r.sc != 0; ov_note(g_sc ? "%s: stronger enemies per player ON" : "%s: stronger enemies per player OFF", r.host); }
}

/* the profile the game plays (game+2032, a CString "profileN": inline or behind a pointer; read loosely) */
static int sv_profile_now(u64 G) {
    const u8* p = M + G + 2032;
    for (int o = 0; o < 24; o++) if (!memcmp(p + o, "profile", 7) && p[o + 7] >= '0' && p[o + 7] <= '2') return p[o + 7] - '0';
    for (int k = 0; k < 3; k++) {
        u64 q = rd64(G + 2032 + 8 * k);
        if (gptr(q) && !memcmp(M + q, "profile", 7) && M[q + 7] >= '0' && M[q + 7] <= '2') return M[q + 7] - '0';
    }
    return -1;
}
static int sv_newest_profile(void) {   /* fallback: the profile saved last */
    int best = -1; FILETIME bt = { 0, 0 };
    for (int i = 0; i < 3; i++) {
        char f[MAX_PATH]; snprintf(f, sizeof f, "%suser/profile%d/common.bmssv", A->save_dir, i);
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (GetFileAttributesExA(f, GetFileExInfoStandard, &d) && CompareFileTime(&d.ftLastWriteTime, &bt) > 0) { bt = d.ftLastWriteTime; best = i; }
    }
    return best;
}
/* the blob: "DMSV", u32 files, per file { char name[32]; u32 size; bytes }, u32 fnv32 of everything before it */
static u32 sv_pack(const char* dir, u8* out, u32 cap) {
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s*.bmssv", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    u32 o = 8, nf = 0; memcpy(out, "DMSV", 4);
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || strlen(fd.cFileName) > 31) continue;
        char f[MAX_PATH]; snprintf(f, sizeof f, "%s%s", dir, fd.cFileName);
        FILE* fp = fopen(f, "rb"); if (!fp) { FindClose(h); return 0; }
        fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (sz < 0 || o + 36 + (u32)sz + 4 > cap) { fclose(fp); FindClose(h); return 0; }
        memset(out + o, 0, 32); memcpy(out + o, fd.cFileName, strlen(fd.cFileName)); o += 32;
        u32 s32 = (u32)sz; memcpy(out + o, &s32, 4); o += 4;
        size_t rd = fread(out + o, 1, s32, fp); fclose(fp);
        if (rd != s32) { FindClose(h); return 0; }
        o += s32; nf++;
    } while (FindNextFileA(h, &fd) && nf < 16);
    FindClose(h);
    if (!nf) return 0;
    memcpy(out + 4, &nf, 4);
    u32 sum = fnv32(out, o); memcpy(out + o, &sum, 4);
    return o + 4;
}
static int sv_busy(CPU* c, Scratch* s) { char o[16]; return !lua_eval(c, s, "return tostring(Game.IsSaveDataBusy())", o, sizeof o) || strcmp(o, "false"); }
/* host, each frame: answer the joiners' requests (in game only: at the menu there is no game to join yet) */
/* the save files' times (common + samus of the profile played): a change = the host saved */
static u64 sv_stamp(int prof) {
    u64 st = 0;
    for (int k = 0; k < 2 && prof >= 0; k++) {
        char f[MAX_PATH]; snprintf(f, sizeof f, "%suser/profile%d/%s", A->save_dir, prof, k ? "samus.bmssv" : "common.bmssv");
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (GetFileAttributesExA(f, GetFileExInfoStandard, &d)) st ^= ((u64)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime) + k;
    }
    return st;
}
static u64 g_svh_stamp;
static int sv_host_build(CPU* c, Scratch* s, u64 G) {   /* 0: the game is writing it, try later */
    if (sv_busy(c, s)) return 0;
    int prof = sv_profile_now(G), how = 0;
    if (prof < 0) { prof = sv_newest_profile(); how = 1; }
    if (!g_svh_blob) g_svh_blob = (u8*)malloc(SV_MAX);
    if (!g_svh_blob) return 0;
    u32 len = 0;
    if (prof >= 0) { char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%suser/profile%d/", A->save_dir, prof); len = sv_pack(dir, g_svh_blob, SV_MAX); }
    u32 x = len ? (fnv32(g_svh_blob, len) | 1) : 0;
    if (x != g_svh_xfer || len != g_svh_len)
        logf_("join: my save for the joiners: profile%d%s, %u bytes", prof, how ? " (newest on disk)" : "", (unsigned)len);
    g_svh_len = len; g_svh_xfer = x; g_svh_none = !len; g_svh_built = GetTickCount(); g_svh_stamp = sv_stamp(prof);
    return 1;
}
static void sv_host_frame(CPU* c, Scratch* s, u64 G, int ingame) {
    if (g_net != NET_HOST) { memset(g_svh_reqd, 0, sizeof g_svh_reqd); return; }
    /* saved since the last build (a save station, the ship...): build again, the joiners' next check takes it */
    if (ingame && others() && g_svh_built && g_frame % 120 == 17) {
        int prof = sv_profile_now(G); if (prof < 0) prof = sv_newest_profile();
        if (sv_stamp(prof) != g_svh_stamp) { u32 was = g_svh_xfer; if (sv_host_build(c, s, G) && g_svh_xfer != was) logf_("join: I saved: the joiners get the new save"); }
    }
    for (int i = 1; i < MAXPL; i++) {
        if (!g_svh_reqd[i]) continue;
        g_svh_reqd[i] = 0;
        if (!g_mem[i].used || !ingame) continue;
        SaveReqPkt q = g_svh_req[i];
        int fresh = !q.xfer || q.xfer != g_svh_xfer;
        if (fresh && (!g_svh_built || GetTickCount() - g_svh_built > 3000))   /* (re)read the save: it may have changed */
            if (!sv_host_build(c, s, G)) continue;   /* the game is writing it: next request */
        SaveChunkPkt k; memset(&k, 0, sizeof k); k.magic = SAVECHUNK_MAGIC;
        if (g_svh_none) { wire_to(i, &k, sizeof k); continue; }
        k.xfer = g_svh_xfer; k.total = g_svh_len; k.n = (u16)((g_svh_len + SV_CHUNK - 1) / SV_CHUNK);
        int sent = 0, same = q.xfer == g_svh_xfer;
        for (u16 j = 0; j < k.n && sent < 64; j++) {
            if (same && (q.have[j >> 3] & (1 << (j & 7)))) continue;
            k.idx = j; k.len = (u16)(g_svh_len - j * SV_CHUNK < SV_CHUNK ? g_svh_len - j * SV_CHUNK : SV_CHUNK);
            memcpy(k.data, g_svh_blob + (u32)j * SV_CHUNK, k.len);
            wire_to(i, &k, sizeof k); sent++;
        }
    }
}

/* the joiner's own saves, moved aside while they play on the host's */
static void sv_paths(char* base, char* note) {
    snprintf(base, MAX_PATH, "%suser/", A->save_dir); snprintf(note, MAX_PATH, "%scoop_session.txt", A->save_dir);
}
static int sv_swapped(void) { char b[MAX_PATH], n[MAX_PATH]; sv_paths(b, n); return GetFileAttributesA(n) != INVALID_FILE_ATTRIBUTES; }
static void sv_rmdir(const char* dir) {   /* a session profile folder: its files, then the folder */
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s/*", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { char f[MAX_PATH]; snprintf(f, sizeof f, "%s/%s", dir, fd.cFileName); DeleteFileA(f); } }
        while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}
static int sv_restore(void) {
    char base[MAX_PATH], note[MAX_PATH], bk[MAX_PATH] = ""; sv_paths(base, note);
    FILE* f = fopen(note, "r"); if (!f) return 0;
    if (!fgets(bk, sizeof bk, f)) bk[0] = 0;
    fclose(f);
    bk[strcspn(bk, "\r\n")] = 0;
    DWORD at = bk[0] ? GetFileAttributesA(bk) : INVALID_FILE_ATTRIBUTES;
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {   /* nothing to bring back: keep what is there */
        logf_("join: the backup of my saves (%s) is missing: the save folder is left as it is", bk);
        DeleteFileA(note); return 0;
    }
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        char cur[MAX_PATH], old[MAX_PATH]; snprintf(cur, sizeof cur, "%sprofile%d", base, i); snprintf(old, sizeof old, "%sprofile%d", bk, i);
        int had = GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES;
        sv_rmdir(cur);   /* the host's save (a copy) */
        if (had && !MoveFileA(old, cur)) { ok = 0; logf_("join: could not move %s back (%lu)", old, (unsigned long)GetLastError()); }
    }
    if (ok) { RemoveDirectoryA(bk); DeleteFileA(note); }
    logf_("join: my own saves are back%s", ok ? "" : " (some files stayed in the backup folder)");
    return ok;
}
/* the host's save as profile0; the joiner's own profiles moved aside first (once per session) */
static int sv_install(const u8* blob, u32 len) {
    if (len < 12 || memcmp(blob, "DMSV", 4)) return 0;
    u32 sum; memcpy(&sum, blob + len - 4, 4);
    if (fnv32(blob, len - 4) != sum) { logf_("join: the host's save is damaged (checksum)"); return 0; }
    char base[MAX_PATH], note[MAX_PATH]; sv_paths(base, note);
    if (!sv_swapped()) {
        SYSTEMTIME t; GetLocalTime(&t);
        char root[MAX_PATH], bk[MAX_PATH];
        snprintf(root, sizeof root, "%scoop_backup", A->save_dir); CreateDirectoryA(root, 0);
        snprintf(bk, sizeof bk, "%s/%04d%02d%02d-%02d%02d%02d/", root, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        if (!CreateDirectoryA(bk, 0) && GetLastError() != ERROR_ALREADY_EXISTS) { logf_("join: cannot make %s", bk); return 0; }
        FILE* f = fopen(note, "w"); if (!f) return 0;
        fprintf(f, "%s\n", bk); fclose(f);
        for (int i = 0; i < 3; i++) {
            char cur[MAX_PATH], old[MAX_PATH]; snprintf(cur, sizeof cur, "%sprofile%d", base, i); snprintf(old, sizeof old, "%sprofile%d", bk, i);
            if (GetFileAttributesA(cur) != INVALID_FILE_ATTRIBUTES && !MoveFileA(cur, old)) {
                logf_("join: could not move my %s aside (%lu)", cur, GetLastError());
                sv_restore(); return 0;
            }
        }
        logf_("join: my own saves are set aside in %s", bk);
    } else for (int i = 0; i < 3; i++) { char cur[MAX_PATH]; snprintf(cur, sizeof cur, "%sprofile%d", base, i); sv_rmdir(cur); }
    char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%sprofile0", base); CreateDirectoryA(dir, 0);
    u32 nf; memcpy(&nf, blob + 4, 4);
    u32 o = 8;
    for (u32 k = 0; k < nf; k++) {
        if (o + 36 > len - 4) return 0;
        char nm[33]; memcpy(nm, blob + o, 32); nm[32] = 0; o += 32;
        u32 sz; memcpy(&sz, blob + o, 4); o += 4;
        if (o + sz > len - 4 || strpbrk(nm, "/\\:") || !nm[0]) return 0;
        char f[MAX_PATH], tmp[MAX_PATH]; snprintf(f, sizeof f, "%s/%s", dir, nm); snprintf(tmp, sizeof tmp, "%s.tmp", f);
        FILE* fp = fopen(tmp, "wb"); if (!fp) return 0;
        size_t w = fwrite(blob + o, 1, sz, fp); fclose(fp);
        if (w != sz || !MoveFileExA(tmp, f, MOVEFILE_REPLACE_EXISTING)) return 0;
        o += sz;
    }
    logf_("join: the host's save is in profile0 (%u files)", (unsigned)nf);
    return 1;
}

/* the join screen (a modal over the main menu): the game thread runs it, the HUD draws it, the pad filter takes B */
enum { SY_OFF, SY_WAIT, SY_FETCH, SY_LOADPROF, SY_LOADGAME, SY_IN };
static int g_sy; static DWORD g_sy_t, g_sy_req_t;
static char g_sy_text[96], g_sy_sub[96]; static float g_sy_frac;   /* under g_ui; frac < 0: a spinner */
static void sy_show(const char* text, const char* sub, float frac) {
    AcquireSRWLockExclusive(&g_ui);
    snprintf(g_sy_text, sizeof g_sy_text, "%s", text); snprintf(g_sy_sub, sizeof g_sy_sub, "%s", sub ? sub : ""); g_sy_frac = frac;
    ReleaseSRWLockExclusive(&g_ui);
    InterlockedExchange(&g_sy_modal, 1);
}
static void sy_close(void) { InterlockedExchange(&g_sy_modal, 0); }
/* the main menu (title and all) hidden, as the mode exit to CREDITS does (F_919639C): CMainMenu = *(*(game+8776)+16) */
static u64 sy_menu(u64 G) { u64 h = rd64(G + 8776), menu = gptr(h) ? rd64(h + 16) : 0; return gptr(menu) && rd64(menu) == 0x9AA1100ull ? menu : 0; }
static void sy_menu_hide(CPU* c, Scratch* s, u64 G) {
    u64 menu = sy_menu(G);
    if (!menu) { logf_("join: main menu not found"); return; }
    u64 a[2] = { menu, 0 };
    gcall(c, s, 0x91D42A4ull, a, 2, 0, 0, 0); gcall(c, s, 0x91D2CE8ull, a, 2, 0, 0, 0);
    logf_("join: main menu %llx hidden", (unsigned long long)menu);
}static void sy_frame(CPU* c, Scratch* s, u64 G, const char* modename, int ingame) {
    int menu = !strcmp(modename, "MAINMENU");
    InterlockedExchange(&g_at_menu, menu);
    int joined = g_net == NET_JOIN;
    /* out of a session, at the menu: the joiner's own saves come back */
    if (!joined && menu && g_frame % 30 == 5 && sv_swapped() && !sv_busy(c, s)) sv_restore();
    if (!joined) { if (g_sy) { g_sy = SY_OFF; sy_close(); } InterlockedExchange(&g_sy_open, 0); return; }
    static int was_ok;
    int ok = g_peer_ok;
    if (ok && !was_ok && menu && g_sy == SY_OFF) InterlockedExchange(&g_sy_open, 1);   /* just connected: straight to the join screen */
    was_ok = ok;
    if (InterlockedExchange(&g_sy_open, 0) && menu && g_sy == SY_OFF) { g_sy = SY_WAIT; g_sy_t = GetTickCount(); logf_("join: join screen"); }
    if (g_sy == SY_IN && menu) g_sy = SY_OFF;   /* back at the menu after playing */
    if (InterlockedExchange(&g_sy_cancel, 0) && g_sy >= SY_WAIT && g_sy <= SY_FETCH) {
        g_sy = SY_OFF; sy_close(); g_title_reset = GetTickCount() | 1; ov_note("Press A to join the host's game again"); logf_("join: cancelled");
    }
    if (g_sy >= SY_WAIT && g_sy <= SY_LOADPROF && !menu) { g_sy = SY_OFF; sy_close(); }   /* left the menu some other way */
    const char* host = g_mem[0].name[0] ? g_mem[0].name : "the host";
    int host_seen = g_have_remote_[0] && GetTickCount() - g_remote_tick_[0] < 3000;
    int host_in = host_seen && g_remote_[0].ingame;
    char sub[96];
    switch (g_sy) {
    case SY_WAIT:
        if (!ok) { sy_show("Connecting to the host...", "B: back to the menu", -1); break; }
        if (host_in) { g_sy = SY_FETCH; g_sy_t = GetTickCount(); g_sy_req_t = 0; g_svg_none = 0;
                      g_svg_xfer = 0; g_svg_total = 0; g_svg_n = 0; g_svg_cnt = 0; memset(g_svg_have, 0, sizeof g_svg_have); break; }   /* always the host's save as it is now */
        snprintf(sub, sizeof sub, "%s is at the main menu.   B: back to the menu", host);
        sy_show("Waiting for host to start a game", sub, -1);
        break;
    case SY_FETCH: {
        if (!host_in) { g_sy = SY_WAIT; break; }
        int done = g_svg_xfer && g_svg_n && g_svg_cnt >= g_svg_n;
        if (!done && GetTickCount() - g_sy_req_t > 250) {
            g_sy_req_t = GetTickCount();
            SaveReqPkt q; memset(&q, 0, sizeof q); q.magic = SAVEREQ_MAGIC; q.xfer = g_svg_xfer; memcpy(q.have, g_svg_have, sizeof q.have);
            net_send(&q, sizeof q);
        }
        if (g_svg_none) { snprintf(sub, sizeof sub, "%s has not saved yet: waiting for their first save.   B: back", host); sy_show("Syncing game state...", sub, -1); break; }
        if (!done) { sy_show("Syncing game state...", "B: back to the menu", g_svg_n ? (float)g_svg_cnt / g_svg_n : 0.f); break; }
        if (!sv_install(g_svg_blob, g_svg_total)) {
            g_svg_xfer = 0; g_svg_cnt = 0; memset(g_svg_have, 0, sizeof g_svg_have);
            if (GetTickCount() - g_sy_t > 20000) { g_sy = SY_OFF; sy_close(); ov_note("Could not take the host's save: see the log"); }
            break;
        }
        g_svg_inst = g_svg_xfer;
        snprintf(sub, sizeof sub, "%s's game", host); sy_show("Joining host game...", sub, -1);
        g_sy = SY_LOADPROF; g_sy_t = GetTickCount();
        /* still at "Press A": the title's own exit first (as after A: title +24 timer, +16 sub-state 3), or its logo
           stays drawn over the game; hiding the menu does not take it down */
        { u64 m = sy_menu(G);
          if (m && rd32(m + 776) == 1) { *(float*)(M + m + 760 + 24) = 0.5f; *(u32*)(M + m + 776) = 3; logf_("join: the title fades out first"); break; } }
        g_sy_t = 0; }
        /* fall through: load now */
    case SY_LOADPROF: {   /* the title fading out, then the load */
        if (g_sy_t && GetTickCount() - g_sy_t < 1200) break;
        sy_menu_hide(c, s, G);   /* loading from the menu does not take it down (it stayed over the game) */
        char o[64]; lua_eval(c, s, "local ok,e=pcall(Game.LoadProfile,'profile0',true) return tostring(ok)..' '..tostring(e)", o, sizeof o);
        logf_("join: LoadProfile -> %s", o);
        g_sy = SY_LOADGAME; g_sy_t = GetTickCount();   /* LoadProfile(name, true) loads the game too */
        break; }
    case SY_IN: {   /* playing on the host's save: a newer one (the host saved) replaces the session copy */
        if (!ok || !host_in) break;
        int done = g_svg_xfer && g_svg_n && g_svg_cnt >= g_svg_n;
        if (done && g_svg_xfer != g_svg_inst) {
            if (sv_busy(c, s)) break;   /* our own save job: later */
            if (sv_install(g_svg_blob, g_svg_total)) { g_svg_inst = g_svg_xfer; ov_note("%s saved: your Continue point is theirs", host); logf_("join: the host's new save is in place"); }
            else { g_svg_xfer = 0; g_svg_cnt = 0; memset(g_svg_have, 0, sizeof g_svg_have); }
            break;
        }
        if (GetTickCount() - g_sy_req_t > (done ? 5000u : 300u)) {
            g_sy_req_t = GetTickCount();
            SaveReqPkt q; memset(&q, 0, sizeof q); q.magic = SAVEREQ_MAGIC; q.xfer = g_svg_xfer; memcpy(q.have, g_svg_have, sizeof q.have);
            net_send(&q, sizeof q);
        }
        break; }
    case SY_LOADGAME:
        if (ingame) { g_sy = SY_IN; sy_close(); ov_note("Joined %s's game", host); logf_("join: in the host's game"); }
        else if (GetTickCount() - g_sy_t > 45000) { g_sy = SY_OFF; sy_close(); ov_note("The host's game did not load: see the log"); logf_("join: load timed out (mode %s)", modename); }
        break;
    }
}

/* coop_cmd.txt beside the game (tests without the keyboard): host | join | leave | play | cancel | continue | state;
   read once and deleted */
static DWORD g_test_cont;   /* "continue" asked: when the title began fading out */
static void test_cmd(CPU* c, Scratch* s, u64 G, const char* modename) {
    char path[MAX_PATH]; GetModuleFileNameA(0, path, MAX_PATH);
    char* sl = strrchr(path, PLAT_SEP); if (sl) strcpy(sl + 1, "coop_cmd.txt");
    if (g_test_cont && GetTickCount() - g_test_cont >= 1200) {   /* "continue", once the title has faded out */
        g_test_cont = 0; sy_menu_hide(c, s, G); char o[64];
        lua_eval(c, s, "local ok,e=pcall(Game.LoadProfile,'profile0',true) return tostring(ok)..' '..tostring(e)", o, sizeof o); logf_("test: LoadProfile -> %s", o);
    }
    FILE* f = fopen(path, "rb"); if (!f) return;
    char cmd[64] = ""; fread(cmd, 1, sizeof cmd - 1, f); fclose(f); DeleteFileA(path);
    cmd[strcspn(cmd, "\r\n")] = 0;
    logf_("test: %s", cmd);
    if (!strcmp(cmd, "host")) { g_host = 1; net_host(g_port); }
    else if (!strcmp(cmd, "join")) { g_host = 0; net_join(g_join_text, 0); }
    else if (!strcmp(cmd, "leave")) net_stop(1);
    else if (!strcmp(cmd, "ents") && g_local_ent) {   /* every entity within 5000 units: name, faction, life, AI */
        float mx = rdf(g_local_ent + E_POS_X), my = rdf(g_local_ent + E_POS_Y);
        for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) {
            u64 e = rd64(nd + 8); if (!gptr(e)) continue;
            float ex = rdf(e + E_POS_X), ey = rdf(e + E_POS_Y), dx = ex - mx, dy = ey - my;
            const char* nm0 = ent_name(e);
            if (dx * dx + dy * dy > 5000.f * 5000.f && !(nm0 && strstr(nm0, "fist"))) continue;
            if (nm0 && strstr(nm0, "fist")) logf_("ents: %s at %.0f %.0f (me %.0f %.0f) ent %llx", nm0, ex, ey, mx, my, (unsigned long long)e);
            u64 fac = rd64(e + 0x268), life = rd64(e + 0x1B8), ai = rd64(e + 0x240), mv = rd64(e + 0x218);
            const char* nm = ent_name(e);
            logf_("ents: %-40s d %5.0f fac %d life %s%.0f st %d ai %d mv %d enemy %d scr %d",
                  nm ? nm : "?", sqrtf(dx * dx + dy * dy), gptr(fac) ? (int)rd32(fac + 0x70) : -1,
                  gptr(life) ? "" : "-", gptr(life) ? rdf(life + 0x54) : 0.f, gptr(life) ? (int)rd32(life + 0x70) : -1,
                  gptr(ai) ? *(u8*)(M + ai + 0x20) : 9, gptr(mv) ? *(u8*)(M + mv + 0x20) : 9, is_enemy(e), scr_has(ent_id(e)));
        }
    }
    else if (!strcmp(cmd, "hurt") && g_local_ent) {   /* a 10 hit to the nearest living enemy, then that enemy's 4 hit to me
                                                         (scaling: the enemy loses 10 / x, I lose 4 x) */
        float mx = rdf(g_local_ent + E_POS_X), my = rdf(g_local_ent + E_POS_Y), best = 1e18f; u64 en = 0;
        for (u64 nd = rd64(G + 0x2638); gptr(nd); nd = rd64(nd + 16)) {
            u64 e = rd64(nd + 8); if (!gptr(e) || !is_enemy(e) || rd32(rd64(e + 0x1B8) + 0x70) == 2) continue;   /* alive */
            float dx = rdf(e + E_POS_X) - mx, dy = rdf(e + E_POS_Y) - my;
            if (dx * dx + dy * dy < best) { best = dx * dx + dy * dy; en = e; }
        }
        if (!en) logf_("test: hurt: no enemy");
        else {
            u64 tg[2] = { rd64(en + 0x1B8), rd64(g_local_ent + 0x1B8) }; float dm[2] = { 10.f, 4.f };
            for (int k = 0; k < 2; k++) {
                u64 life = tg[k]; if (!gptr(life)) continue;
                float before = rdf(life + 0x54);
                u64 info = sc_alloc(s, 0x140); memset(M + info, 0, 0x140);
                u64 a1[1] = { info }; gcall(c, s, FN_DMG_INIT, a1, 1, 0, 0, 0);
                float f[1] = { dm[k] }; gcall(c, s, FN_DMG_SET, a1, 1, f, 1, 0);
                u64 hb = sc_alloc(s, 32); memset(M + hb, 0, 32); *(u64*)(M + hb + 0x10) = en; *(u64*)(M + info + 8) = hb;   /* instigator: the enemy */
                u64 a2[2] = { life, info }; gcall(c, s, rd64(rd64(life) + 0x188), a2, 2, 0, 0, 0);
                *(u64*)(M + info + 8) = 0; gcall(c, s, FN_DMG_FREE, a1, 1, 0, 0, 0);
                logf_("test: hurt %s: hit %.0f, energy %.1f -> %.1f (x%.2f)", k ? "me" : ent_name(en), dm[k], before, rdf(life + 0x54), diff_mult());
            }
        }
    }
    else if (!strcmp(cmd, "debug on")) { g_debug = 1; logf_("test: debug logging on"); }
    else if (!strcmp(cmd, "debug off")) { logf_("test: debug logging off"); g_debug = 0; }
    else if (!strcmp(cmd, "play")) InterlockedExchange(&g_sy_open, 1);
    else if (!strcmp(cmd, "cancel")) InterlockedExchange(&g_sy_cancel, 1);
    else if (!strncmp(cmd, "colour ", 7)) InterlockedExchange(&g_col_want, atoi(cmd + 7));
    else if (!strcmp(cmd, "accept") || !strcmp(cmd, "decline")) { if (g_ask_on) InterlockedExchange(&g_ask_ans, cmd[0] == 'a' ? 1 : -1); }
    else if (!strcmp(cmd, "press")) { u64 m = sy_menu(G); if (m && rd32(m + 776) == 1) { *(float*)(M + m + 760 + 24) = 0.5f; *(u32*)(M + m + 776) = 3; } }   /* the title as after A (title +24 timer, +16 sub-state 3) */
    else if (!strcmp(cmd, "continue")) {   /* the title fades out first (as after A), then the save loads */
        u64 m = sy_menu(G);
        if (m && rd32(m + 776) == 1) { *(float*)(M + m + 760 + 24) = 0.5f; *(u32*)(M + m + 776) = 3; g_test_cont = GetTickCount(); logf_("test: the title fades out first"); }
        else g_test_cont = GetTickCount() - 1200;
    }
    u64 menu = sy_menu(G);
    logf_("test: colour %s, ask %d; mode %s, menu %llx state %u req %u title sub %u, join step %d, modal %d, swapped %d", COL_NAME[g_slot], (int)g_ask_on, modename, (unsigned long long)menu,
          menu ? rd32(menu + 632) : 0, menu ? rd32(menu + 640) : 0, menu ? rd32(menu + 776) : 0, g_sy, (int)g_sy_modal, sv_swapped());
}
static void ov_frame(const StatePkt* me) {
    int any_fresh = 0;
    for (g_pi = 0; g_pi < MAXPL; g_pi++) {
    int fresh = g_have_remote && GetTickCount() - g_remote_tick < 4000;
    any_fresh |= fresh;
    {   /* the other player joined / left */
        static int was_[MAXPL]; static char who_[MAXPL][17];
        int* was_p = &was_[g_pi]; char* who = who_[g_pi];
#define was (*was_p)
        int inn = g_have_remote && g_mem[g_pi].used && g_pi != g_my_id;   /* in the session (a load pauses their packets: not gone) */
        if (inn && !was) {   /* not right after a module (re)load: they were already here */
            if (GetTickCount() - g_load_tick > 3000) ov_note("%s joined", g_remote.name);
            g_remote_joined = GetTickCount();
        }
        if (!inn && was) ov_note("%s left", who);
        if (inn) snprintf(who, 17, "%s", g_remote.name);
        was = inn;
#undef was
    }
    {   /* shared_bosses=0: each fights their own boss; tell the other player */
        static u8 was_boss_[MAXPL]; static DWORD since_[MAXPL]; static u8 cand_[MAXPL];
#define was_boss (was_boss_[g_pi])
#define since (since_[g_pi])
#define cand (cand_[g_pi])
        /* debounced: the flag must hold 3 s, and not in the first seconds after they join */
        DWORD nw = GetTickCount();
        if (!fresh || !g_remote.ingame) { cand = was_boss; since = nw; }
        else if (g_remote.boss != cand) { cand = g_remote.boss; since = nw; }
        if (fresh && g_remote.ingame && cand != was_boss && nw - since > 3000 && nw - g_remote_joined > 8000) {
            was_boss = cand;
            ov_note(was_boss ? "%s is fighting a boss" : "%s finished a boss fight", g_remote.name);
        }
#undef was_boss
#undef since
#undef cand
    }
    {   /* the other player changed their name */
        static char known_[MAXPL][17]; char* known = known_[g_pi];
        if (fresh && known[0] && strcmp(known, g_remote.name)) ov_note("%s renamed to %s", known, g_remote.name);
        if (fresh) snprintf(known, 17, "%s", g_remote.name);
    }
    }
    pi_focus();
    room_frame(any_fresh);
    col_frame();
    {   /* chat to send (typed on the render thread) */
        char msg[101] = "";
        AcquireSRWLockExclusive(&g_ui); if (g_pend.chat_set) { memcpy(msg, g_pend.chat, sizeof msg); g_pend.chat_set = 0; } ReleaseSRWLockExclusive(&g_ui);
        if (msg[0]) {
            ChatPkt cp; memset(&cp, 0, sizeof cp); cp.magic = CHAT_MAGIC; cp.seq = ++g_chat_seq; cp.slot = (u8)g_slot;
            snprintf(cp.name, sizeof cp.name, "%s", g_name); snprintf(cp.text, sizeof cp.text, "%s", msg);
            for (int i = 0; i < 3; i++) net_send((const char*)&cp, sizeof cp);
            chat_add(g_name, g_slot, msg); logf_("chat: %s: %s", g_name, msg);
        }
    }
    {   /* the ONLINE tab's changes */
        char nn[17] = ""; int cmd, arg, port; char peer[64];
        AcquireSRWLockExclusive(&g_ui);
        if (g_pend.name_set) { memcpy(nn, g_pend.name, sizeof nn); g_pend.name_set = 0; }
        cmd = g_pend.net_cmd; arg = g_pend.net_arg; port = g_pend.port; memcpy(peer, g_pend.peer, sizeof peer); g_pend.net_cmd = 0;
        ReleaseSRWLockExclusive(&g_ui);
        if (nn[0]) { snprintf(g_name, sizeof g_name, "%s", nn); ini_set("name", g_name); ov_note("You are now %s", g_name); }
        switch (cmd) {
        case CMD_OPEN:
            g_port = port; ini_set_int("port", g_port);
            if (net_host(g_port)) ov_note("Server open on UDP %d", g_port);
            break;
        case CMD_CLOSE: net_stop(1); ov_note("Server closed"); logf_("session: server closed"); break;
        case CMD_CONNECT:
            if (!g_at_menu) { ov_note("Join from the main menu: you play on the host's save"); break; }
            snprintf(g_join_text, sizeof g_join_text, "%s", peer); ini_set("join", g_join_text);
            if (net_join(g_join_text, 0)) ov_note("Connecting to %s...", g_join_text);
            break;
        case CMD_DISCONNECT: net_stop(1); ov_note("Disconnected"); logf_("session: disconnected"); break;
        case CMD_KICK: kick_or_ban(arg, 0); break;
        case CMD_BAN: kick_or_ban(arg, 1); break;
        case CMD_UNKICK: unblock(0, arg); break;
        case CMD_UNBAN: unblock(1, arg); break;
        case CMD_ROLE: if (g_net != NET_OFF) { net_stop(1); ov_note(arg ? "Left the server: you host now" : "Server closed: you join now"); } break;
        }
    }
    if (g_frame % 10) return;
    /* one card per other player (this player's own state is on the game's HUD), in slot order */
    CoopCard pl[3]; memset(pl, 0, sizeof pl); int n = 0;
    for (g_pi = 0; g_pi < MAXPL && n < 3; g_pi++) if (g_have_remote && g_pi != g_my_id) {
        int fresh = GetTickCount() - g_remote_tick < 4000;
        CoopCard* b = &pl[n++];
        snprintf(b->name, sizeof b->name, "%s", g_remote.name); b->slot = g_remote.slot ? g_remote.slot : (u8)(g_slot == 1 ? 2 : 1);
        b->connected = (u8)fresh; b->paused = g_remote.paused; b->boss = g_remote.boss; b->dead = g_remote.dead && g_remote.ingame;
        b->ingame = g_remote.ingame; b->have_inv = g_remote.have_inv;
        b->life = g_remote.life; b->life_max = g_remote.life_max; b->mis = g_remote.mis; b->mis_max = g_remote.mis_max;
        b->pb = g_remote.pb; b->pb_max = g_remote.pb_max; b->ae = g_remote.ae; b->ae_max = g_remote.ae_max;
    }
    pi_focus();
    char st[96];
    if (g_net == NET_HOST) {
        int k = others();
        if (k) snprintf(st, sizeof st, "Server open on UDP %d - %d of 4 players", g_port, k + 1);
        else snprintf(st, sizeof st, "Server open on UDP %d - waiting for players", g_port);
    } else if (g_net == NET_JOIN) {
        if (g_peer_ok) snprintf(st, sizeof st, "In %s's server - %d of 4 players", g_mem[0].name[0] ? g_mem[0].name : g_join_text, others() + 1);
        else snprintf(st, sizeof st, "Connecting to %s...", g_join_text);
    } else snprintf(st, sizeof st, "%s", g_host ? "Server closed" : "Not connected");
    AcquireSRWLockExclusive(&g_ui);
    g_lobby.net = g_net; g_lobby.peer_ok = g_peer_ok; g_lobby.connected = g_net != NET_OFF && g_peer_ok;
    g_lobby.n = 0;
    if (g_net != NET_OFF) { me_member(); for (int i = 0; i < MAXPL; i++) if (g_mem[i].used) {
        LobbyRow* w = &g_lobby.row[g_lobby.n++]; w->id = i; w->slot = g_mem[i].slot; w->me = i == g_my_id; w->host = i == 0;
        snprintf(w->name, sizeof w->name, "%s", g_mem[i].name[0] ? g_mem[i].name : "(joining)");
        snprintf(w->addr, sizeof w->addr, "%s", g_net == NET_HOST && i ? ip_str(g_mem[i].addr.sin_addr.s_addr) : "");
    } }
    g_lobby.nkicked = g_nkicked; memcpy(g_lobby.kicked, g_kicked, sizeof g_kicked);
    g_lobby.nbanned = g_nbanned; memcpy(g_lobby.banned, g_banned, sizeof g_banned);
    memcpy(g_cards, pl, sizeof pl); g_ncards = n; memcpy(g_status, st, sizeof st);
    /* only with the game's HUD: in play, not paused (pause menu, map, Samus menu), no cutscene, not down, not aiming */
    g_hud_hidden = !me->ingame || me->paused || g_local_cutscene || me->dead || me->aim_st == 2 || me->aim_st == 3;
    ReleaseSRWLockExclusive(&g_ui);
}

static int all_alnum(const char* s) { for (; *s; s++) if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z'))) return 0; return 1; }
static void mute_toggle(const char* name) {
    int on = !is_muted(name); mute_set(name, on);
    char m[64]; snprintf(m, sizeof m, on ? "%s muted: their chat is hidden" : "%s unmuted", name); A->notice(m, 3.f);
}
static void mute_row(const SwrUi* ui, const char* name) {   /* older builds: one button per row */
    char id[40], lab[48]; snprintf(id, sizeof id, "##coop_mute_%s", name); snprintf(lab, sizeof lab, "Chat from %s", name);
    if (ui->row_button(id, lab, is_muted(name) ? "UNMUTE" : "MUTE", 1)) mute_toggle(name);
}
static void pend_cmd(int cmd, int arg);
/* one player in the lobby: the host gets KICK / BAN / MUTE on the others, a joiner MUTE */
static void lobby_row(const SwrUi* ui, int pg, const LobbyRow* w, int host) {
    char lab[48], id[32];
    snprintf(lab, sizeof lab, "%s%s", w->name, w->me ? (w->host ? " (you, host)" : " (you)") : w->host ? " (host)" : "");
    snprintf(id, sizeof id, "##coop_lobby%d", w->id);
    if (w->me) { ui->row_text(lab, "Here"); return; }
    int mu = is_muted(w->name);
    if (pg) {
        if (host) {
            int b = ui->row_buttons(id, lab, (const char* const[]){ "KICK", "BAN", mu ? "UNMUTE" : "MUTE" }, 3, w->addr);
            if (b == 0) pend_cmd(CMD_KICK, w->id); else if (b == 1) pend_cmd(CMD_BAN, w->id); else if (b == 2) mute_toggle(w->name);
        } else if (ui->row_buttons(id, lab, (const char* const[]){ mu ? "UNMUTE" : "MUTE" }, 1, "") == 0) mute_toggle(w->name);
        return;
    }
    if (host) {
        char who[64], bid[40];
        snprintf(who, sizeof who, "Kick %s (%s)", w->name, w->addr); snprintf(bid, sizeof bid, "%s_kick", id);
        if (ui->row_button(bid, who, "KICK", 1)) pend_cmd(CMD_KICK, w->id);
        snprintf(who, sizeof who, "Ban %s (%s)", w->name, w->addr); snprintf(bid, sizeof bid, "%s_ban", id);
        if (ui->row_button(bid, who, "BAN", 1)) pend_cmd(CMD_BAN, w->id);
    } else ui->row_text(lab, "Here");
    mute_row(ui, w->name);
}
static void pend_cmd(int cmd, int arg) { AcquireSRWLockExclusive(&g_ui); g_pend.net_cmd = cmd; g_pend.net_arg = arg; ReleaseSRWLockExclusive(&g_ui); }
/* the ONLINE tab. With plugin API 4 it is a sidebar of pages (Player, Connection with a connected dot, Room rules, Chat
   and help); an older game draws the same rows as sections on one page. */
static void coop_tab(const SwrUi* ui) {
    static char ed_name[17], ed_port[8], ed_peer[64]; static int init;
    char status[96];
    static LobbyView L;
    AcquireSRWLockShared(&g_ui); memcpy(status, g_status, sizeof status); memcpy(&L, &g_lobby, sizeof L); ReleaseSRWLockShared(&g_ui);
    if (!init) { init = 1; snprintf(ed_name, sizeof ed_name, "%s", g_name); snprintf(ed_port, sizeof ed_port, "%d", g_port); snprintf(ed_peer, sizeof ed_peer, "%s", g_join_text); }
    const int pg = SWR_HAS(ui, SwrUi, page);

    if (!pg || ui->page("player", "Player", 0)) {
        if (!pg) ui->section("PLAYER");
        if (ui->row_input("##coop_name", "Name", ed_name, sizeof ed_name, SWR_INPUT_ALNUM)) {
            size_t l = strlen(ed_name);
            if (l < 1 || l > 16 || !all_alnum(ed_name)) A->notice("A name is 1 to 16 letters and digits", 3.f);
            else if (strcmp(ed_name, g_name)) { AcquireSRWLockExclusive(&g_ui); memcpy(g_pend.name, ed_name, sizeof ed_name); g_pend.name_set = 1; ReleaseSRWLockExclusive(&g_ui); }
        }
        ui->help_text("Letters and digits, 1 to 16 characters. Press Enter to use the new name.");
        static const char* const COLS[] = { "Red (player 1)", "Blue (player 2)", "Yellow (player 3)", "Green (player 4)" };
        int idx = (g_slot >= 1 && g_slot <= 4 ? g_slot : 1) - 1;
        if (ui->row_choice("##coop_slot", "Colour", &idx, COLS, 4, 0)) InterlockedExchange(&g_col_want, idx + 1);
        ui->help_text("One colour per player. A colour someone else has: they are asked, and it swaps if they agree.");
    }

    u32 dot = L.connected ? ui->color(SWR_COL_GOOD) : ui->color(SWR_COL_TEXT_DIM);
    if (!pg || ui->page("conn", "Connection", dot)) {
        if (!pg) ui->section("CONNECTION");
        int changed, role;
        if (pg) { int seg = g_host ? 0 : 1; changed = ui->segmented("##coop_role", "Mode", &seg, (const char* const[]){ "HOST", "JOIN" }, 2); role = seg == 0; }
        else { role = g_host ? 1 : 0; changed = ui->row_choice("##coop_role", "I want to", &role, (const char* const[]){ "Join a server", "Host a server" }, 2, 0); }
        if (changed) {
            g_host = role; ini_set_int("host", role);
            AcquireSRWLockExclusive(&g_ui); g_pend.net_cmd = CMD_ROLE; g_pend.net_arg = role; if (role) g_pend.room_dirty = 1; ReleaseSRWLockExclusive(&g_ui);
        }
        if (pg) ui->row_status("Status", status[0] ? status : "Not connected", dot);
        else ui->row_text(L.connected ? "Status (connected)" : "Status", status[0] ? status : "Not connected");
        if (g_host) {
            if (L.net == NET_HOST) {
                if (ui->row_button("##coop_close", "Server", "CLOSE SERVER", 1)) pend_cmd(CMD_CLOSE, 0);
                ui->help_text("Players join with your public address and this port. Closing the server sends everyone back to playing alone.");
            } else {
                ui->row_input("##coop_port", "Server port (UDP)", ed_port, sizeof ed_port, SWR_INPUT_NUMBER);
                if (ui->row_button("##coop_open", "Server", "OPEN SERVER", 1)) {
                    int port = atoi(ed_port);
                    if (port < 1 || port > 65535 || strspn(ed_port, "0123456789") != strlen(ed_port)) A->notice("The port is a number from 1 to 65535", 3.f);
                    else { AcquireSRWLockExclusive(&g_ui); g_pend.port = port; g_pend.net_cmd = CMD_OPEN; ReleaseSRWLockExclusive(&g_ui); }
                }
                ui->help_text("Make this UDP port reachable from the internet (a port forward on your router, or a tunnel such as "
                              "PortHole), then open the server. Nothing goes online until you do.");
            }
            ui->section("LOBBY");
            if (L.net != NET_HOST) { char me[48]; snprintf(me, sizeof me, "%s (you, host)", g_name); ui->row_text(me, "Server closed"); }
            for (int i = 0; i < L.n; i++) lobby_row(ui, pg, &L.row[i], 1);
            if (L.net == NET_HOST && L.n <= 1) ui->help_text("No players yet.");
            ui->help_text("Kick: out of this server until you let them back or close it. Ban: never again from that address, "
                          "kept until you unban it. Mute: their chat messages are hidden from you.");
            if (L.nkicked || L.nbanned) ui->section("KICKED AND BANNED");
            for (int i = 0; i < L.nkicked; i++) {
                char id[24], who[64]; snprintf(id, sizeof id, "##coop_unkick%d", i);
                if (pg) { snprintf(who, sizeof who, "%s (kicked)", L.kicked[i].name);
                          if (ui->row_buttons(id, who, (const char* const[]){ "LET BACK" }, 1, ip_str(L.kicked[i].ip)) == 0) pend_cmd(CMD_UNKICK, i); }
                else { snprintf(who, sizeof who, "Kicked: %s (%s)", L.kicked[i].name, ip_str(L.kicked[i].ip));
                       if (ui->row_button(id, who, "LET BACK", 1)) pend_cmd(CMD_UNKICK, i); }
            }
            for (int i = 0; i < L.nbanned; i++) {
                char id[24], who[64]; snprintf(id, sizeof id, "##coop_unban%d", i);
                if (pg) { snprintf(who, sizeof who, "%s (banned)", L.banned[i].name);
                          if (ui->row_buttons(id, who, (const char* const[]){ "UNBAN" }, 1, ip_str(L.banned[i].ip)) == 0) pend_cmd(CMD_UNBAN, i); }
                else { snprintf(who, sizeof who, "Banned: %s (%s)", L.banned[i].name, ip_str(L.banned[i].ip));
                       if (ui->row_button(id, who, "UNBAN", 1)) pend_cmd(CMD_UNBAN, i); }
            }
        } else {
            if (L.net == NET_JOIN) {
                if (ui->row_button("##coop_disc", "Server", "DISCONNECT", 1)) pend_cmd(CMD_DISCONNECT, 0);
                ui->section("LOBBY");
                for (int i = 0; i < L.n; i++) lobby_row(ui, pg, &L.row[i], 0);
                if (!L.connected) ui->help_text("The players show here once you are in.");
                ui->help_text("Mute: their chat messages are hidden from you.");
            } else {
                ui->row_input("##coop_peer", "Server (address:port)", ed_peer, sizeof ed_peer, SWR_INPUT_HOSTPORT);
                if (ui->row_button("##coop_connect", "Server", "CONNECT", 1)) {
                    const char* colon = strrchr(ed_peer, ':');
                    if (!colon || colon == ed_peer || atoi(colon + 1) < 1 || atoi(colon + 1) > 65535) A->notice("Enter the server as address:port", 3.f);
                    else { AcquireSRWLockExclusive(&g_ui); snprintf(g_pend.peer, sizeof g_pend.peer, "%s", ed_peer); g_pend.net_cmd = CMD_CONNECT; ReleaseSRWLockExclusive(&g_ui); }
                }
                {   /* the servers on this network (LAN discovery, lan_frame): JOIN fills the address and connects */
                    LanServer ls[MAXLAN]; int nl; char nets[64];
                    g_lan_view = GetTickCount();
                    AcquireSRWLockShared(&g_ui); nl = g_nlan_ui; memcpy(ls, g_lan_ui, sizeof ls); memcpy(nets, g_lan_nets, sizeof nets); ReleaseSRWLockShared(&g_ui);
                    for (int i = 0; i < nl; i++) {
                        char id[32], lab[48], det[80], ip[20]; struct in_addr ia; ia.s_addr = ls[i].ip;
                        inet_ntop(AF_INET, &ia, ip, sizeof ip);
                        snprintf(id, sizeof id, "##coop_lan%08x", ls[i].server);
                        snprintf(lab, sizeof lab, "%s's server", ls[i].name);
                        snprintf(det, sizeof det, "%s:%u  -  %u/%u players, %s", ip, ls[i].port, ls[i].players, ls[i].maxp, ls[i].ingame ? "in a game" : "at the menu");
                        int hit;
                        if (pg) hit = ui->row_buttons(id, lab, (const char* const[]){ "JOIN" }, 1, det) == 0;
                        else { char l2[128]; snprintf(l2, sizeof l2, "%s (%s)", lab, det); hit = ui->row_button(id, l2, "JOIN", 1); }
                        if (hit) {
                            if (ls[i].players >= ls[i].maxp) A->notice("That server is full", 3.f);
                            else { snprintf(ed_peer, sizeof ed_peer, "%s:%u", ip, ls[i].port);
                                   AcquireSRWLockExclusive(&g_ui); snprintf(g_pend.peer, sizeof g_pend.peer, "%s", ed_peer); g_pend.net_cmd = CMD_CONNECT; ReleaseSRWLockExclusive(&g_ui); }
                        }
                    }
                    char t[128];
                    if (nl) snprintf(t, sizeof t, "On your network (%s): JOIN connects to it.", nets);
                    else snprintf(t, sizeof t, nets[0] ? "Looking for servers on your network (%s)..." : "Looking for servers on your network...", nets);
                    ui->help_text(t);
                }
                if (!g_at_menu) ui->warn_text("Go back to the main menu to join: everyone plays on the host's save.");
                ui->help_text("The host gives you their public address and port. You need no port forward to join. You play on "
                              "the host's save: your own saves are put aside while you are in, and come back when you leave.");
            }
        }
    }

    if (!pg || ui->page("rules", "Room rules", 0)) {
        if (!pg) ui->section("ROOM RULES");
        static const char* const TAGS[4] = { 0, 0, "SOON", 0 };
        static const char* const DM_LABELS[3] = { "Each on their own", "Shared death", "Hardcore" };
        static const char* const RULE_HELP[4] = {
            "Your shots hurt the other players, and theirs hurt you.",
            "With friendly fire on: a hit can take a player down. Off: friendly fire never takes anyone below 1 energy.",
            "Everyone fights the same boss. Not built yet: each player fights their own.",
            "An item one player picks up is theirs too for the others." };
        const char* scaling_help = "For every player in the session, enemies get 25% more energy and deal 25% more damage. "
                                   "2 players: x1.5, 3: x1.75, 4: x2, so with 4 players an enemy that takes 3 shots takes 6 "
                                   "and hits twice as hard.";
        static const char* const DEATH_HELP[3] = {
            "A player who goes down goes back to their own checkpoint; the others play on.",
            "When one player goes down, everyone does, and each goes back to their own checkpoint.",
            "When one player goes down, everyone does and the run starts over from a fresh save (until the shared session "
            "save brings that fresh save, it plays as Shared death)." };
        const char* death_help = DEATH_HELP[g_dm >= 0 && g_dm <= 2 ? g_dm : 0];
        if (g_host) {
            ui->help_text("You are the host: changes apply at once, for every player.");
            for (int i = 0; i < 4; i++) {
                int v = *rule_ptr(i); char id[24]; snprintf(id, sizeof id, "##coop_rule%d", i);
                if (ui->row_bool(id, RULE_NAMES[i], &v, TAGS[i])) {
                    *rule_ptr(i) = v; ini_set_int(RULE_KEYS[i], v);
                    AcquireSRWLockExclusive(&g_ui); g_pend.room_dirty = 1; ReleaseSRWLockExclusive(&g_ui);
                    char m[80]; snprintf(m, sizeof m, "%s %s", RULE_NAMES[i], v ? "ON" : "OFF"); A->notice(m, 3.f);
                }
                ui->help_text(RULE_HELP[i]);
            }
            int dm = g_dm;
            if (ui->row_choice("##coop_death", "On death", &dm, DM_LABELS, 3, 0)) {
                g_dm = dm; ini_set_int("death_mode", dm);
                AcquireSRWLockExclusive(&g_ui); g_pend.room_dirty = 1; ReleaseSRWLockExclusive(&g_ui);
                char m[80]; snprintf(m, sizeof m, "On death: %s", DEATH_MODES[dm]); A->notice(m, 3.f);
            }
            ui->help_text(death_help);
            int tp = g_tp;
            if (ui->row_bool("##coop_tp", "Teleport to a player", &tp, 0)) {
                g_tp = tp; ini_set_int("teleport", tp);
                AcquireSRWLockExclusive(&g_ui); g_pend.room_dirty = 1; ReleaseSRWLockExclusive(&g_ui);
                A->notice(tp ? "Teleport ON" : "Teleport OFF: players who don't walk together can get stuck", 4.f);
            }
            if (!g_tp) ui->warn_text("Teleport is off: a player left behind a path someone else closed (a door, a collapsed "
                                     "passage, a one-way drop) can get stuck. Only turn it off if you all walk together.");
            else ui->help_text("On the map, A on another player's marker puts you next to them, once a minute.");
            int sc = g_sc;
            if (ui->row_bool("##coop_scaling", "Stronger enemies per player", &sc, 0)) {
                g_sc = sc; ini_set_int("scaling", sc);
                AcquireSRWLockExclusive(&g_ui); g_pend.room_dirty = 1; ReleaseSRWLockExclusive(&g_ui);
                A->notice(sc ? "Stronger enemies per player ON" : "Stronger enemies per player OFF", 3.f);
            }
            ui->help_text(scaling_help);
        } else {
            char h[96];
            if (g_room_have) snprintf(h, sizeof h, "Set by the host, %s.", g_room_host);
            else snprintf(h, sizeof h, "The host sets these. No host yet.");
            ui->help_text(h);
            for (int i = 0; i < 4; i++) { ui->row_text(RULE_NAMES[i], g_room_have ? (*rule_ptr(i) ? "On" : "Off") : "-"); ui->help_text(RULE_HELP[i]); }
            ui->row_text("On death", g_room_have ? DM_LABELS[g_dm] : "-");
            ui->help_text(death_help);
            ui->row_text("Teleport to a player", g_room_have ? (g_tp ? "On" : "Off") : "-");
            if (g_room_have && !g_tp) ui->warn_text("Teleport is off: stay with the others, or a path closed behind someone can leave you stuck.");
            else ui->help_text("On the map, A on another player's marker puts you next to them, once a minute.");
            {   char t[48];
                if (!g_room_have) snprintf(t, sizeof t, "-");
                else if (!g_sc) snprintf(t, sizeof t, "Off");
                else snprintf(t, sizeof t, "On (now x%.2f)", diff_mult());
                ui->row_text("Stronger enemies per player", t); }
            ui->help_text(scaling_help);
        }
    }
    if (!pg || ui->page("help", "Chat and help", 0)) {
        ui->section("CHAT");
        ui->help_text("Press T in game to chat, Enter to send, Esc to cancel.");
        if (SWR_HAS(A, SwrPluginApi, bug_report)) {   /* plugin API 3 */
            ui->section("HELP");
            if (ui->row_button("##coop_bug", "Found a bug?", "REPORT", 1)) {
                const char* zip = A->bug_report(0);
                if (zip) { A->notice("Logs packed: drag the zip into the issue page that just opened", 5.f); logf_("bug report: %s", zip); }
                else A->notice("Could not pack the logs", 3.f);
            }
            ui->help_text(g_debug ? "Debug mode is on: the logs hold everything. Packs them and opens a new issue on GitHub."
                                  : "Packs the logs and opens a new issue on GitHub. For more detail, turn on Debug mode "
                                    "(Mods > Online Co-op > Options) and play until it happens again.");
            if (ui->row_button("##coop_site", "Project page", "OPEN", 1)) A->open_url("https://github.com/InfinityMP/MetroidCoop");
        }
    }
}

static void badge(const SwrUi* ui, float* x, float y, const char* text, u32 bg, float fs) {
    float w, h; ui->text_size(fs, text, &w, &h);
    float pad = fs * 0.4f;
    ui->rect(*x, y, *x + w + pad * 2, y + h + pad * 0.5f, bg, fs * 0.25f);
    ui->text(*x + pad, y + pad * 0.25f, fs, COL(255, 255, 255, 255), text);
    *x += w + pad * 2 + fs * 0.35f;
}
/* chat, bottom left: the last lines (12 s each; all of them while typing) and the line being typed */
static void chat_close(void) { InterlockedExchange(&g_chat_open, 0); g_chat_buf[0] = 0; A->hud_keyboard(0); }
static void chat_draw(const SwrUi* ui, int hidden) {   /* hidden: nothing unless typing */
    ChatLine l[CHAT_N]; int n;
    AcquireSRWLockShared(&g_ui); n = g_nchat; memcpy(l, g_chat, sizeof l); ReleaseSRWLockShared(&g_ui);
    int open = g_chat_open != 0;
    if (hidden && !open) return;
    float s = ui->scale, fs = 22 * s, x = 28 * s, w = 640 * s, y = ui->height - 150 * s;
    if (open) {
        float lw, lh; ui->text_size(fs, "Say:", &lw, &lh);
        ui->text(x, y + 9 * s, fs, ui->color(SWR_COL_ACCENT2), "Say:");
        int r = ui->input_line("coop_chat", x + lw + 12 * s, y, w - lw - 12 * s, g_chat_buf, sizeof g_chat_buf, InterlockedExchange(&g_chat_focus, 0));
        if (r == 1) {
            if (g_chat_buf[0]) { AcquireSRWLockExclusive(&g_ui); memcpy(g_pend.chat, g_chat_buf, sizeof g_chat_buf); g_pend.chat_set = 1; ReleaseSRWLockExclusive(&g_ui); }
            chat_close();
        } else if (r == -1) chat_close();
    }
    float ly = y - 8 * s; DWORD now = GetTickCount();
    for (int i = n - 1; i >= 0; i--) {
        DWORD age = now - l[i].t;   /* 3 s, then a 3 s fade; all the lines while typing */
        if (!open && age > 6000) continue;
        float a = open || age < 3000 ? 1.f : (6000 - age) / 3000.f;
        char nm[24]; snprintf(nm, sizeof nm, "%s:", l[i].name);
        float nw, th, tw; ui->text_size(fs, nm, &nw, &th); ui->text_size(fs, l[i].text, &tw, &th);
        ly -= th + 10 * s;
        ui->rect(x - 8 * s, ly - 3 * s, x + nw + 10 * s + tw + 8 * s, ly + th + 3 * s, (ui->color(SWR_COL_PANEL) & 0x00FFFFFFu) | ((u32)(170 * a) << 24), 4 * s);
        u32 col = SLOT_COL[l[i].slot <= 4 ? l[i].slot : 0];
        ui->text(x, ly, fs, (col & 0x00FFFFFFu) | ((u32)(255 * a) << 24), nm);
        ui->text(x + nw + 10 * s, ly, fs, (ui->color(SWR_COL_TEXT) & 0x00FFFFFFu) | ((u32)(255 * a) << 24), l[i].text);
    }
}
static int coop_key(int k) {   /* window thread */
    if (g_sy_modal) { if (k == SWR_KEY_ESCAPE) InterlockedExchange(&g_sy_cancel, 1); return k == SWR_KEY_ESCAPE; }
    if (k != 'T' || g_chat_open) return 0;
    g_chat_buf[0] = 0; InterlockedExchange(&g_chat_focus, 1); InterlockedExchange(&g_chat_open, 1);
    A->hud_keyboard(1);
    return 1;
}
/* the join screen: the screen dimmed, a panel in the middle with what is happening */
static void sy_draw(const SwrUi* ui) {
    char t[96], sb[96]; float fr;
    AcquireSRWLockShared(&g_ui); memcpy(t, g_sy_text, sizeof t); memcpy(sb, g_sy_sub, sizeof sb); fr = g_sy_frac; ReleaseSRWLockShared(&g_ui);
    float s = ui->scale, W = ui->width, H = ui->height;
    ui->rect(0, 0, W, H, COL(0, 0, 0, 175), 0);
    float pw = 820 * s, ph = 210 * s, x0 = (W - pw) * 0.5f, y0 = (H - ph) * 0.5f;
    ui->chamfer(x0, y0, x0 + pw, y0 + ph, 14 * s, (ui->color(SWR_COL_PANEL) & 0x00FFFFFFu) | (245u << 24), ui->color(SWR_COL_ACCENT2));
    ui->text(x0 + 30 * s, y0 + 18 * s, 17 * s, ui->color(SWR_COL_TEXT_DIM), "ONLINE CO-OP");
    float cx = x0 + 70 * s, cy = y0 + 112 * s, rr = 28 * s, tx = x0 + 128 * s;
    if (SWR_HAS(ui, SwrUi, ring)) {
        u32 track = (ui->color(SWR_COL_LINE) & 0x00FFFFFFu) | (120u << 24), acc = ui->color(SWR_COL_ACCENT2);
        if (fr >= 0) { ui->ring(cx, cy, rr, 1.f, track, 5 * s); ui->ring(cx, cy, rr, fr, acc, 5 * s); }
        else {   /* always clockwise: the arc grows from 12 o'clock, then its tail follows it round */
            float f = (GetTickCount() % 1600) / 800.f;
            if (f < 1.f) { ui->ring(cx, cy, rr, 1.f, track, 5 * s); ui->ring(cx, cy, rr, f, acc, 5 * s); }
            else { ui->ring(cx, cy, rr, 1.f, acc, 5 * s); ui->ring(cx, cy, rr, f - 1.f, ui->color(SWR_COL_PANEL) | 0xFF000000u, 6 * s); ui->ring(cx, cy, rr, f - 1.f, track, 5 * s); }
        }
    }
    float tw, th; ui->text_size(32 * s, t, &tw, &th);
    ui->text(tx, cy - th * 0.5f - 14 * s, 32 * s, ui->color(SWR_COL_TEXT), t);
    if (fr >= 0) { char pc[16]; snprintf(pc, sizeof pc, "%d%%", (int)(fr * 100 + 0.5f)); ui->text(tx + tw + 16 * s, cy - th * 0.5f - 14 * s, 32 * s, ui->color(SWR_COL_ACCENT2), pc); }
    if (sb[0]) ui->text(tx, cy + th * 0.5f - 4 * s, 19 * s, ui->color(SWR_COL_TEXT_DIM), sb);
}
static void coop_hud(const SwrUi* ui) {
    CoopCard pl[3]; int n, hidden;
    AcquireSRWLockShared(&g_ui); n = g_ncards; memcpy(pl, g_cards, sizeof pl); hidden = g_hud_hidden; ReleaseSRWLockShared(&g_ui);
    if (g_sy_modal) { sy_draw(ui); return; }
    if (g_ask_on && SWR_HAS(ui, SwrUi, hold_prompt)) {
        char id[24], txt[96]; snprintf(id, sizeof id, "coop-colour-%d", g_ask_n);
        snprintf(txt, sizeof txt, "%s wants to play as %s. Hold {button} to accept", g_ask_name, COL_NAME[g_ask_want]);
        int r = ui->hold_prompt(id, txt, SWR_BTN_MINUS, 1.0f, 15.0f);
        if (r) InterlockedExchange(&g_ask_ans, r);
    } else if (g_ask_on) InterlockedExchange(&g_ask_ans, -1);   /* an old game: no prompt, no swap */
    chat_draw(ui, 0);   /* chat stays visible while aiming */
    if (hidden || n < 1) return;   /* alone: nothing to show */
    /* three cards fit where two of the old ones did: 614 px at 1080p */
    float s = ui->scale, gap = 10 * s, cw = (614 * s - 2 * gap) / 3, chh = 66 * s, strip = 20 * s;
    float fs = 19 * s, ls = 14 * s, bs = 11 * s;
    float x = (ui->width - (n * cw + (n - 1) * gap)) * 0.5f, y = 14 * s;
    for (int i = 0; i < n; i++, x += cw + gap) {
        const CoopCard* p = &pl[i];
        u32 col = SLOT_COL[p->slot <= 4 ? p->slot : 0];
        u32 a = p->connected ? 225 : 130;
        ui->chamfer(x, y, x + cw, y + chh, 8 * s, (ui->color(SWR_COL_PANEL) & 0x00FFFFFFu) | (a << 24), (col & 0x00FFFFFFu) | (170u << 24));
        /* status: a badge down the left side, its text turned to read upward */
        const char* st; u32 sc;
        if (!p->connected) { st = "OFFLINE"; sc = COL(90, 90, 90, 235); }
        else if (!p->ingame) { st = "MENU"; sc = COL(70, 80, 100, 235); }
        else if (p->dead) { st = "DOWN"; sc = COL(170, 30, 30, 235); }
        else if (p->boss) { st = "BOSS"; sc = COL(150, 40, 150, 235); }
        else if (p->paused) { st = "PAUSED"; sc = COL(120, 110, 40, 235); }
        else { st = "IN GAME"; sc = COL(30, 110, 60, 235); }
        ui->rect(x + 3 * s, y + 3 * s, x + strip, y + chh - 3 * s, sc, 2 * s);
        float tw, th; ui->text_size(bs, st, &tw, &th);
        if (SWR_HAS(ui, SwrUi, text_up)) ui->text_up(x + 3 * s + (strip - 3 * s - th) * 0.5f, y + (chh + tw) * 0.5f, bs, ui->color(SWR_COL_TEXT), st);
        float tx = x + strip + 8 * s;
        ui->text(tx, y + 5 * s, fs, p->connected ? ui->color(SWR_COL_TEXT) : ui->color(SWR_COL_TEXT_DIM), p->name);
        if (p->connected && p->ingame && p->have_inv) {   /* what the game's HUD shows, in two small lines */
            char l1[48], l2[48];
            int n1 = snprintf(l1, sizeof l1, "E %u/%u", p->life, p->life_max);
            if (p->ae_max) snprintf(l1 + n1, sizeof l1 - n1, "   AE %u", p->ae);
            int n2 = snprintf(l2, sizeof l2, "M %u/%u", p->mis, p->mis_max);
            if (p->pb_max) snprintf(l2 + n2, sizeof l2 - n2, "   PB %u/%u", p->pb, p->pb_max);
            u32 dim = ui->color(SWR_COL_TEXT_DIM);
            ui->text(tx, y + 28 * s, ls, p->life * 4 <= p->life_max ? ui->color(SWR_COL_BAD) : dim, l1);
            ui->text(tx, y + 45 * s, ls, dim, l2);
        }
    }
}
static void coop_impl_unload(void) {
    logf_("module unloading");
    if (g_chat_open) chat_close();
    session_save();
    if (g_sock != INVALID_SOCKET) closesocket(g_sock);
    g_sock = INVALID_SOCKET;
    if (g_log) fclose(g_log);
    g_log = 0;
}

/* one other player (g_pi), each frame in game: their puppets (Samus and Morph Ball) placed, animated and shooting, their
   death replayed, their minimap marker; removed when they leave */
/* a checkpoint reload (a death, a load in place) frees every entity, ours too, without leaving the game mode: what we
   keep of the current other player is checked against the game's own lookup by name, and forgotten (never deleted
   again: deleting a freed entity crashed in its components' teardown) when the game no longer has it */
static void pup_check(CPU* c, Scratch* s, u64 G) {
    char nz[24], np[24]; snprintf(nz, sizeof nz, "CoopDeadZero%d", g_pi); snprintf(np, sizeof np, "CoopDeadParts%d", g_pi);
    struct { u64* e; const char* nm; const char* what; } k[4] = {
        { &g_puppet, PUPPET_NAME, "puppet" }, { &g_ball, BALL_NAME, "ball" }, { &g_dz, nz, "death prop" }, { &g_ds, np, "death prop" } };
    for (int i = 0; i < 4; i++) if (*k[i].e && find_entity(c, s, G, k[i].nm) != *k[i].e) {
        logf_("puppet: player %d's %s is gone (reload) -> forgotten", g_pi, k[i].what);
        *k[i].e = 0;
        if (i < 2) { g_spawn_tries = 0; g_pup_form = -1; }
    }
}
static void peer_frame(CPU* c, Scratch* s, u64 G) {
    static int remote_in_[MAXPL], hidden_[MAXPL], swapped_[MAXPL], flashed_[MAXPL], stale_[MAXPL], cut_hidden_[MAXPL];
    static DWORD dead_since_[MAXPL];
#define remote_in  (remote_in_[g_pi])
#define hidden     (hidden_[g_pi])
#define swapped    (swapped_[g_pi])
#define flashed    (flashed_[g_pi])
#define stale      (stale_[g_pi])
#define cut_hidden (cut_hidden_[g_pi])
#define dead_since (dead_since_[g_pi])
    if ((g_puppet || g_ball || g_dz || g_ds) && (g_frame % 5 == (u32)g_pi || !g_have_remote || g_pi == g_my_id)) pup_check(c, s, G);
    if (!g_puppet) g_pup_laser = 0;
    if (!g_have_remote || g_pi == g_my_id) {   /* not in the session (left, kicked, or my own id): their things go */
        if (g_puppet || g_ball) { puppet_delete(c, s, g_puppet); puppet_delete(c, s, g_ball); logf_("puppet: player %d left, puppets removed", g_pi); }
        if (g_dz || g_ds) death_props_off(c, s);
        if (g_mk_on) mk_delete(c, s, G);
        g_puppet = 0; g_ball = 0; g_spawn_tries = 0; g_misn = 0; g_shotn = 0;
        remote_in = 0; hidden = 0; swapped = 0; flashed = 0; stale = 0; cut_hidden = 0; dead_since = 0;
        return;
    }
    do {
    {   /* the other player died or is loading: drop the puppets (they carry its death effects), make new ones later */
        if (g_have_remote && remote_in && !g_remote.ingame && g_puppet) {
            pup_check(c, s, G);
            puppet_delete(c, s, g_puppet); puppet_delete(c, s, g_ball);
            g_puppet = 0; g_ball = 0; g_spawn_tries = 0;
            logf_("puppet: peer left gameplay, puppets removed");
        }
        if (g_have_remote) remote_in = g_remote.ingame;
        /* the other player died: its puppet plays the death (mirrored), then is hidden when the game over screen
           comes; if it comes back without a load (energy restored), make fresh puppets */
        {   /* DEBUG: coop_test.txt "glow" / "swap" / "off" replays a death step on the puppet */
            static DWORD tk; if (g_puppet && GetTickCount() - tk > 500) { tk = GetTickCount();
                FILE* tf = fopen("coop_test.txt", "rb"); if (tf) { char cmd[16] = {0}; fread(cmd, 1, 15, tf); fclose(tf); remove("coop_test.txt");
                    if (!strncmp(cmd, "glow", 4)) timeline_play(c, s, g_puppet, CRC_DEATH_SHORT);
                    else if (!strncmp(cmd, "swap", 4)) { g_death_only = atoi(cmd + 4); death_swap(c, s, G, g_puppet); g_death_only = 0; }
                    else if (!strncmp(cmd, "off", 3)) { death_props_off(c, s); u64 h[2] = { g_puppet, 1 }; gcall(c, s, 0x82384FCull, h, 2, 0, 0, 0); }
                    logf_("test: %s", cmd); } } }
        if (g_have_remote && g_remote.ingame && g_remote.dead && g_puppet) {
            u64 P = g_remote.form && g_ball ? g_ball : g_puppet;
            if (!dead_since) { dead_since = GetTickCount(); swapped = 0; timeline_play(c, s, P, CRC_DEATH_SHORT); logf_("puppet: peer died"); }
            DWORD t = GetTickCount() - dead_since;
            if (!swapped && t > 2200) { swapped = 1; death_swap(c, s, G, P); }
            if (!hidden) death_float(c, s, P, t, swapped);
            if (t < 2200) flashed = 0;
            if (swapped && flashed == 0 && t > 4300) { flashed = 1; screen_fade(c, s, 1); }          /* white */
            if (flashed == 1 && t > 4900) { flashed = 2; death_props_off(c, s); screen_fade(c, s, 0); }   /* gone, back */
            if (!hidden && t > 5500) {
                death_props_off(c, s);
                u64 a1[2] = { g_puppet, 0 }, a2[2] = { g_ball, 0 };
                gcall(c, s, FN_ENABLE, a1, 2, 0, 0, 0); if (g_ball) gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0);
                hidden = 1; logf_("puppet: hidden (peer at game over)");
            }
        } else if (dead_since) {
            if (swapped && !hidden) death_props_off(c, s);
            dead_since = 0;
            if (hidden && g_puppet) pup_check(c, s, G);
            if (hidden && g_puppet && g_remote.ingame) {
                /* fresh puppets (a reused one keeps the death glow and its camera shake); the spawn waits until the old
                   ones have really left the entity list (reusing a half-deleted one crashed) */
                puppet_delete(c, s, g_puppet); puppet_delete(c, s, g_ball); g_puppet = 0; g_ball = 0; g_spawn_tries = 0;
                g_wait_gone = 1;
                logf_("puppet: peer is back, new puppets");
            }
            hidden = 0;
        }
        if (hidden) return;
    }                   /* menus, loads: entities are gone or not ours */
    if (g_puppet && rd64(G + 0x608) != g_puppet_scn) { g_puppet = 0; g_ball = 0; }   /* new scenario: the old puppet went with it */
    int fresh = g_have_remote && g_remote.ingame && GetTickCount() - g_remote_tick < 3000;
    {   /* the peer stopped sending (crash, quit): its puppet goes away after 4 s and comes back with the first packet */
        int quiet = g_puppet && g_have_remote && GetTickCount() - g_remote_tick > 4000;
        if (quiet != stale && g_puppet) {
            stale = quiet;
            u64 a1[2] = { g_puppet, (u64)!quiet }; gcall(c, s, FN_ENABLE, a1, 2, 0, 0, 0);
            if (quiet && g_ball) { u64 a2[2] = { g_ball, 0 }; gcall(c, s, FN_ENABLE, a2, 2, 0, 0, 0); }
            logf_("puppet: peer %s", quiet ? "silent -> hidden" : "back -> shown");
        }
        if (stale) return;
    }
    {   /* my cutscene: the other player is not in it (hidden while it plays, shown again after) */
        int want = g_local_cutscene && g_puppet;
        if (want != cut_hidden) {
            cut_hidden = want;
            u64 es[2] = { g_puppet, g_ball };
            for (int i = 0; i < 2; i++) if (es[i]) { u64 h[2] = { es[i], (u64)!want }; gcall(c, s, 0x82384FCull, h, 2, 0, 0, 0); }
            logf_("puppet: %s (my cutscene)", want ? "hidden" : "shown again");
        }
    }
    if (!g_puppet && fresh && g_spawn_tries < 5 && g_frame % 60 == 0) { g_spawn_tries++; puppet_spawn(c, s, G); }
    if (g_frame % 60 == 1 && g_have_remote) mk_name(c, s);
    if (g_frame % 6 == 0) mk_frame(c, s, G, g_puppet && fresh && !g_remote.dead);
    if (g_puppet && fresh) { ball_frame(c, s, G); hurt_apply(c, s, g_remote.form && g_ball ? g_ball : g_puppet, g_remote.hurt ? g_remote.hurt : g_remote.paused ? 2 : 0); }
    if (g_puppet && fresh && !g_remote.form) { if (!g_remote.dead) puppet_place(c, s); anim_apply(c, s, g_puppet, &g_remote); aim_apply(g_puppet, &g_remote); laser_apply(c, s, g_puppet, &g_remote); shots_apply(c, s, g_puppet); missiles_apply(c, s, g_puppet); }
    else { g_shotn = 0; g_misn = 0; }
    } while (0);
#undef remote_in
#undef hidden
#undef swapped
#undef flashed
#undef stale
#undef cut_hidden
#undef dead_since
}

void coop_frame_impl(CPU* c) {
    if (g_call_failed) return;
    M = c->mem;
    g_frame++;
    Scratch s = { c->x[31] - 0x200, c->x[31] - 0x200 };
    s.cur = s.top;

    u64 G = rd64(rd64(GOT_GAME));
    if (!G) return;
    u64 mode = rd64(G + G_MODE);
    const char* modename = mode && rd64(mode + 8) ? (const char*)(M + rd64(mode + 8)) : "?";
    int ingame = !strcmp(modename, "INGAME");
    u64 hcur = rd64(G + G_PLAYER_CURRENT), hmorph = rd64(G + G_PLAYER_MORPH);
    u64 ent = hcur ? rd64(hcur + 0x10) : 0;
    g_local_ent = ent;

    StatePkt p = { 0 };
    p.magic = MAGIC; p.seq = ++g_seq; p.ingame = (u8)(ingame && ent);
    snprintf(p.name, sizeof p.name, "%s", g_name);
    if (ent) {
        p.x = rdf(ent + E_POS_X); p.y = rdf(ent + E_POS_Y); p.z = rdf(ent + E_POS_Z);
        p.ax = rdf(ent + E_ANG); p.ay = rdf(ent + E_ANG + 4); p.az = rdf(ent + E_ANG + 8);
        p.form = hcur == hmorph;
        if (!p.form) { anim_read(ent, &p); aim_read(ent, &p); }
        {   /* damage flash (F_9169F0C): life +0x334 time left, +0x33C elapsed, +0x340 mode (1 hit) */
            u64 lf = rd64(ent + 0x1C0);
            if (gptr(lf) && rdf(lf + 0x334) > 0)
                p.hurt = (rd32(lf + 0x340) == 1 && rdf(lf + 0x33C) < 0.3f) ? 1 : 2;
        }
        {   /* paused (asked 4 times a second) */
            static u8 paused, boss; static u32 tk;
            if (tk % 30 == 3) { char ob[16]; boss = lua_eval(c, &s, "return tostring(Game.GetBoss() ~= nil)", ob, sizeof ob) && !strcmp(ob, "true"); }
            p.boss = boss; p.slot = (u8)g_slot;
            static u8 scene; static char cut[32];
            if (tk++ % 15 == 0) {
                char o[64];
                if (lua_eval(c, &s, "local c=Game.IsCutscenePlaying() return (Game.IsGamePaused() and \"1\" or \"0\")..(c and \"1\" or \"0\")..(c and tostring(Game.GetCurrentCutsceneStr()) or \"\")", o, sizeof o) && strlen(o) >= 2) {
                    scene = o[1] == '1'; paused = o[0] == '1' || scene;
                    snprintf(cut, sizeof cut, "%s", scene ? o + 2 : "");
                }
                scene_skip(c, &s, cut);
            }
            if (!paused) g_peer_hover = 0;   /* map closed: no marker under the cursor */
            p.paused = paused; p.scene = scene; p.room = room_now(c, &s); memcpy(p.cut, cut, sizeof p.cut);
            {   /* the area (scenario id, e.g. s010_cave): teleport to a player works within the same area */
                static char scn[24]; static u32 tks;
                if (tks++ % 60 == 0) { char o[32]; if (lua_eval(c, &s, "return tostring(Game.GetScenarioID())", o, sizeof o)) snprintf(scn, sizeof scn, "%s", o); }
                memcpy(p.scenario, scn, sizeof p.scenario); memcpy(g_my_scenario, scn, sizeof g_my_scenario);
            }
            tp_frame(c, &s, G, ent, p.ingame);
            if (paused != g_local_paused) {
                char o2[96] = "";
                lua_eval(c, &s, "return tostring(Game.IsGamePaused())..\" cutscene \"..tostring(Game.IsCutscenePlaying())..\" area \"..tostring(Game.GetCurrentSubAreaId())", o2, sizeof o2);
                logf_("pause: %s (%s)", paused ? "PAUSED" : "running", o2);
                g_local_cutscene = paused && strstr(o2, "cutscene true") != 0;
            }
            g_local_paused = paused;
        }
        { u64 lf = rd64(ent + 0x1B8); p.dead = lf && (rdf(lf + 0x54) <= 0.f || rd32(lf + 0x70) == 2); }
        death_rule_frame(c, &s, ent, p.ingame, p.dead);
        pi_focus();
        {   /* stuck black screen (the other player's puppet set off half of a scripted transition, e.g. an E.M.M.I. zone
               entry: faded out, never faded in): faded out for 5 s with no load, pause, cutscene or death -> fade in */
            static DWORD since; static u32 tk;
            if (tk++ % 30 == 11) {
                char o[16] = "";
                int stuck = !p.dead && lua_eval(c, &s, "return tostring(Game.IsInFadeOut() and not Game.IsLoadingScreenActive() and not Game.IsCutscenePlaying() and not Game.IsGamePaused())", o, sizeof o) && !strcmp(o, "true");
                if (!stuck) since = 0;
                else if (!since) since = GetTickCount();
                else if (GetTickCount() - since > 5000) {
                    char r[32]; lua_eval(c, &s, "Game.FadeIn(0.5,0.5) return tostring(Game.IsInFadeOut())", r, sizeof r);
                    logf_("fade: stuck faded out for %u ms (area %s), faded back in -> fadeout %s", (unsigned)(GetTickCount() - since), "?", r);
                    since = 0;
                }
            }
        }
        {   /* the inventory the HUD shows (top left): energy, missiles, power bombs, aeion; twice a second */
            static u16 inv[8]; static u8 have; static u32 tk;
            if (tk++ % 30 == 7) {
                char o[96]; unsigned v[8];
                if (lua_eval(c, &s, "local i=Game.GetPlayer().INVENTORY local function g(k) return math.floor(i:GetItemAmount(k)) end "
                                    "return g(\"ITEM_CURRENT_LIFE\")..\" \"..g(\"ITEM_MAX_LIFE\")..\" \"..g(\"ITEM_WEAPON_MISSILE_CURRENT\")..\" \"..g(\"ITEM_WEAPON_MISSILE_MAX\")..\" \"..g(\"ITEM_WEAPON_POWER_BOMB_CURRENT\")..\" \"..g(\"ITEM_WEAPON_POWER_BOMB_MAX\")..\" \"..g(\"ITEM_CURRENT_SPECIAL_ENERGY\")..\" \"..g(\"ITEM_MAX_SPECIAL_ENERGY\")", o, sizeof o)
                    && sscanf(o, "%u %u %u %u %u %u %u %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
                    for (int i = 0; i < 8; i++) inv[i] = (u16)(v[i] > 65535 ? 65535 : v[i]);
                    have = 1;
                }
            }
            { u64 lf = rd64(ent + 0x1B8); if (have && lf) inv[0] = (u16)(rdf(lf + 0x54) > 0 ? rdf(lf + 0x54) + 0.5f : 0); }   /* energy: every frame */
            p.have_inv = have; p.life = inv[0]; p.life_max = inv[1]; p.mis = inv[2]; p.mis_max = inv[3];
            p.pb = inv[4]; p.pb_max = inv[5]; p.ae = inv[6]; p.ae_max = inv[7];
        }
        if (p.form) { u64 N = ball_node(c, &s, ent), x = N ? rd64(N + 0x28) : 0; if (x) memcpy(p.roll, M + x + 0x18, 64); }
    }
    net_tick();
    net_send((const char*)&p, sizeof p);
    g_my_ingame = p.ingame;
    net_poll();
    lan_frame();
    ov_frame(&p);
    sv_host_frame(c, &s, G, p.ingame);
    sy_frame(c, &s, G, modename, p.ingame);
    if (g_frame % 30 == 9) test_cmd(c, &s, G, modename);

    if (g_frame % 120 == 1)
        logv_("frame %u mode %s G %llx player %llx pos %.1f %.1f %.1f form %d | peer %s %d pos %.1f %.1f %.1f puppet %llx",
              g_frame, modename, (unsigned long long)G, (unsigned long long)ent, p.x, p.y, p.z, p.form,
              g_have_remote ? g_remote.name : "-", g_have_remote ? g_remote.ingame : 0,
              g_remote.x, g_remote.y, g_remote.z, (unsigned long long)g_puppet);

    if (g_frame % 60 == 0) { lua_console(c, &s); comp_dump(c, &s, G, g_puppet, ent); }
    if (ent && g_frame % 120 == 2)
        logv_("lifeptrs: state %u +1b8 %llx vt %llx life %.1f | +1c0 %llx vt %llx life %.1f", rd32(rd64(ent + 0x1B8) + 0x70), (unsigned long long)rd64(ent + 0x1B8), (unsigned long long)rd64(rd64(ent + 0x1B8)),
              rdf(rd64(ent + 0x1B8) + 0x54), (unsigned long long)rd64(ent + 0x1C0), (unsigned long long)rd64(rd64(ent + 0x1C0)), rdf(rd64(ent + 0x1C0) + 0x54));
    if (g_puppet && g_frame % 120 == 1)
        logv_("puppet %llx pos %.1f %.1f %.1f flags378 %x b3a4 %d ncomp %u en %d | player flags378 %x b3a4 %d ncomp %u en %d",
              (unsigned long long)g_puppet, rdf(g_puppet + E_POS_X), rdf(g_puppet + E_POS_Y), rdf(g_puppet + E_POS_Z),
              rd32(g_puppet + 0x378), *(u8*)(M + g_puppet + 0x3A4), rd32(g_puppet + 0xB0), *(u8*)(M + g_puppet + 0x1B4),
              ent ? rd32(ent + 0x378) : 0, ent ? *(u8*)(M + ent + 0x3A4) : 0, ent ? rd32(ent + 0xB0) : 0, ent ? *(u8*)(M + ent + 0x1B4) : 0);
    pi_focus();
    ff_frame();
    if (p.ingame) missiles_ff_frame(c, &s, G); else g_ntrk = 0;
    pi_focus();
    pickups_frame(c, &s, G, p.ingame);
    pi_focus(); enemies_frame(c, &s, G, ent, p.ingame);
    trig_frame(c, &s, G, p.ingame);   /* before doors_frame: it empties the event queue */
    pi_focus();
    doors_frame(c, &s, G, p.ingame);
    if (!p.ingame) {
        for (g_pi = 0; g_pi < MAXPL; g_pi++) { g_puppet = 0; g_ball = 0; g_dz = 0; g_ds = 0; g_spawn_tries = 0; g_reloaded = 1; g_pup_laser = 0; }
        pi_focus(); return;
    }
    if (g_slot != 1 && g_local_ent) {   /* my own laser in my colour (player 1 keeps the game's red) */
        u64 aim = rd64(g_local_ent + 0x2B0);
        if (aim >= 0x8000000ull && aim < 0x200000000ull && *(u8*)(M + aim + 0x528)) laser_tint(c, &s, aim, slot_rgb(g_slot));
    }
    if (g_frame % 60 == 2) coop_icon_keys(c, &s);
    for (g_pi = 0; g_pi < MAXPL; g_pi++) peer_frame(c, &s, G);
    pi_focus();
    if (g_frame % 15 == 0 && g_puppet && g_aimtrace && rd64(g_puppet + 0x2B0)) {
        u64 pa = rd64(g_puppet + 0x2B0), pc = rd64(pa + 0x50), pan = rd64(g_puppet + 0x220);
        logf_("aimtrace pup: a340 %.2f a2b8 %.2f cur id %u n %u animst %u | remote ang %.2f st %u animst %u laser %d",
              rdf(pa + 0x340), rdf(pa + 0x2B8), pc ? rd32(pc + 0x10) : 99, rd32(pa + 0x60), pan ? rd32(pan + 0x530) : 0,
              g_remote.aim_angle, g_remote.aim_st, g_remote.anim_state, g_remote.laser);
    }
    if (g_frame % 15 == 0 && ent && g_aimtrace) {
        u64 aim = rd64(ent + 0x2B0); u64 st = aim ? rd64(aim + 0x50) : 0;
        logf_("aimtrace: a340 %.2f a2b8 %.2f a33c %.2f st %u mode %u animst %u ang %.2f %.2f %.2f m00 %.2f m02 %.2f",
              aim ? rdf(aim + 0x340) : 0, aim ? rdf(aim + 0x2B8) : 0, aim ? rdf(aim + 0x33C) : 0, st ? rd32(st + 0x10) : 0,
              aim ? rd32(aim + 0x358) : 0, p.anim_state, rdf(ent + E_ANG), rdf(ent + E_ANG + 4), rdf(ent + E_ANG + 8),
              rdf(ent + 0x38), rdf(ent + 0x40));
    }
    if (g_frame % 30 == 3 && ent && g_puppet && 0) {   /* laser debug trace (off) */
        u64 es[2] = { ent, g_puppet };
        for (int k = 0; k < 2; k++) {
            u64 aim = rd64(es[k] + 0x2B0); if (!aim) continue;
            u64 L = rd64(aim + 0x4F0), fx = rd64(es[k] + 0x280);
            if (!*(u8*)(M + aim + 0x528)) continue;
            if (L) { char b[1400]; int o = 0;
                for (int q = 0; q < 0x180 && o < 1380; q += 4) o += snprintf(b + o, sizeof b - o, "%s%08x", (q & 0x1F) ? " " : (q ? " |" : ""), rd32(L + q));
                logf_("laserL %s: %s", k ? "pup" : "loc", b); }
            logf_("lasertrace %s: on %d L %llx L121 %d fxen %d seg %.0f %.0f %.0f -> %.0f %.0f %.0f prev %.0f %.0f %.0f -> %.0f %.0f %.0f pos %.0f %.0f",
                  k ? "pup" : "loc", *(u8*)(M + aim + 0x528), (unsigned long long)L, L ? *(u8*)(M + L + 0x121) : 9, fx ? *(u8*)(M + fx + 0x20) : 9,
                  rdf(aim + 0x4F8), rdf(aim + 0x4FC), rdf(aim + 0x500), rdf(aim + 0x504), rdf(aim + 0x508), rdf(aim + 0x50C),
                  rdf(aim + 0x510), rdf(aim + 0x514), rdf(aim + 0x518), rdf(aim + 0x51C), rdf(aim + 0x520), rdf(aim + 0x524),
                  rdf(es[k] + E_POS_X), rdf(es[k] + E_POS_Y));
        }
    }
    if (g_frame % 240 == 7 && ent && g_puppet && 0) {
        u64 es[2] = { ent, g_puppet };
        for (int k = 0; k < 2; k++) {
            u64 aim = rd64(es[k] + 0x2B0); if (!aim) continue;
            u64 sm = rd64(aim + 0x40), cur = rd64(aim + 0x50);
            char b[600]; int o = snprintf(b, sizeof b, "%s aim %llx sm %llx cur %llx id %u |", k ? "pup" : "loc",
                (unsigned long long)aim, (unsigned long long)sm, (unsigned long long)cur, cur ? rd32(cur + 0x10) : 99);
            for (int q = 0x30; q < 0x90 && o < 560; q += 8) { u64 v = rd64(aim + q); o += snprintf(b + o, sizeof b - o, " %x:%llx", q, (unsigned long long)v); }
            logf_("aimsm: %s", b);
        }
    }
    if (g_frame % 120 == 2 && ent) {
        logv_("aim: local %.2f state %u | remote %.2f | puppet %.2f", p.aim_angle, p.anim_state, g_remote.aim_angle,
              g_puppet && rd64(g_puppet + 0x2B0) ? rdf(rd64(g_puppet + 0x2B0) + 0x340) : 0.f);
        logv_("anim: local %d layers, l0 %016llx t %.2f | remote %d l0 %016llx t %.2f | puppet l0 %016llx t %.2f",
              p.nlayers, (unsigned long long)p.anim[0].action, p.anim[0].time, g_remote.nlayers,
              (unsigned long long)g_remote.anim[0].action, g_remote.anim[0].time,
              g_puppet ? (unsigned long long)inst_action(anim_inst(g_puppet, 0, 0)) : 0ull,
              g_puppet && anim_inst(g_puppet, 0, 0) ? rdf(anim_inst(g_puppet, 0, 0) + 0x64) : 0.f);
    }
}

/* main menu gates: joined to a host, PLAY (and, as a safety net, a SAMUS FILES slot) opens the join screen: a joiner
   never picks or makes a save of their own */
/* PLAY = CMainMenu SetState F_8B3A704(menu, 3 = SAMUS FILES, 1) from the title (return address 0x8B58F84), called
   every frame until the screen opens: skipped, the title waits (labels hidden) while the join screen is up. When the
   join screen is closed with B, the title goes back to "Press A" (title = menu+760: +28 = 0, +32 = 0.01, +36/+37 = 0,
   sub-state +16 = 2). */
static uint64_t gate_(uint64_t cpu, int which) {
    CPU* c = (CPU*)(uintptr_t)cpu;
    if (which == GATE_PLAY && (c->x[1] != 3 || c->x[30] != 0x8B58F84ull)) return 0;
    if (g_net != NET_JOIN) return 0;
    if (which == GATE_PLAY) {
        DWORD r = g_title_reset;
        if (r && GetTickCount() - r < 1500) {
            u64 t = c->x[0] + 760;
            M[t + 28] = 0; *(float*)(M + t + 32) = 0.01f; M[t + 36] = 0; M[t + 37] = 0; *(u32*)(M + t + 16) = 2;
            g_title_reset = 0; logf_("join: back to Press A");
            return 1;
        }
        if (!g_sy_modal && !g_sy_open) logf_("join: PLAY pressed -> the join screen");
    } else logf_("join: a save slot pressed -> the join screen");
    InterlockedExchange(&g_sy_open, 1);
    return 1;
}

/* ---- the module's table (coop_impl.h), called by the plugin ---- */
static u64 target_(u64 e) { return e ? coop_target_impl(e) : 0; }
static int input_(SwrPad* p) { return coop_input(p); }
static CoopImpl g_impl = {
    sizeof(CoopImpl), COOP_IMPL_VERSION, coop_impl_unload,
    coop_frame_impl, coop_shot_impl, coop_missile_impl, coop_spawn_test_impl, coop_marker_draw_impl, coop_selficon_impl,
    coop_replaying_impl, coop_is_puppet_impl, target_, coop_is_puppet_life_impl, coop_ff_hit_impl,
    coop_marker_del_impl, coop_marker_delall_impl, coop_marker_hover_impl, coop_label_text_impl, coop_ctext_text_impl, coop_map_caption_impl, coop_trigger_impl,
    input_, coop_tab, coop_hud, coop_key, gate_, coop_damage_impl,
};
PLAT_EXPORT const CoopImpl* coop_impl_get(const SwrPluginApi* api) {
    A = api; M = api->guest_mem; g_load_tick = GetTickCount();
    char path[MAX_PATH]; snprintf(path, sizeof path, "%smetroidcoop.log", api->mod_dir);
    if (!g_log) g_log = fopen(path, "a");
    g_debug = !strcmp(api->setting_get("debug", "0"), "1");
    logf_("dread_coop loaded (plugin API %u, runtime %s, debug mode %s)", api->version, api->runtime_version, g_debug ? "on" : "off");
    read_ini();
    bans_load();
    mutes_load();
    session_load();   /* a module reload in the same run keeps the session; a new run starts offline */
    return &g_impl;
}
