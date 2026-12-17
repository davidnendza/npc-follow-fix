// NPC Follow Fix: following NPCs stop getting stuck on breadcrumbs and stop giving up on their own.
//
// Game code (build 0x6b21ad68, Stormworks v1.15.33 of 2026-12-16; all addresses below are RVAs in that build):
// - 0x7cbd50(P, character) runs every tick for a following character (state +0x28c == 5), called from the character
//   update at 0x7c457a. *P + 0x6568 is the world the character code passes on (0x7c5bd3).
// - The leader drops breadcrumbs every 0.25 m into the follower's ring at +0x748 (data, +8 capacity, +0xc head,
//   +0x10 count; 0x88-byte entries, type at +0, world position at +0x70). Type 1 = ground.
// - A crumb counts as reached within 0.5 m in 3D, so a crumb 1 m up (the player stepped onto something) can never
//   be reached: the NPC circles under it, its stuck counter +0x7e0 passes 240 and the game sets the give-up flag
//   +0x796 (0x7cc119, the only writer). The world tick (0x7a869d) then ends the follow. The same flag is set when
//   the NPC is more than 8 m from both the leader and its next crumb (the leash).
//
// What this mod does, in a hook on 0x7cbd50:
// - Before the game runs: counts a ground crumb as reached when it is within 0.5 m sideways and up to 2 m up or
//   down; after 2 s stuck below or beside a crumb it lifts the NPC onto it with the character's own set-position
//   method (vtable +0x128, the call the character update itself makes at 0x7c41c4); after 3.5 s it drops the crumb
//   it can't reach; past the 8 m leash it walks the NPC after the player (move command 0x545b20) instead of
//   letting the game give up.
// - 0.2.0: after 1 s stuck it makes the NPC jump toward the crumb by setting the character's own Jump input bit
//   (+0x798 bit 5, latched into +0x23a0 by the character update 0x5394f0; the movement code 0x544550 turns it into a
//   jump request +0x264 when the character is on the ground and in a state of mask 0xad, which includes follow = 5).
//   A crumb lower down (the player jumped off something) can be lifted onto from further away (drop_max_distance),
//   and after several skips in a row with no crumb reached the NPC is moved onto the next crumb (unstick).
//   A front crumb that hasn't changed for stall_seconds is skipped whatever its type (a seat crumb left behind when
//   the player got up again could hold the NPC still forever, since the game counts no stuck time on it).
//   Shortcut: when a later ground crumb (newest first) is within shortcut_distance of the NPC at about its height,
//   the older crumbs are dropped, so after getting stuck it doesn't retrace the whole path when the player is near.
//   A swimming NPC (+0x60c submerged fraction) drops crumbs well below it (a sunk boat: it can't dive), and no lift or
//   move ever puts an NPC onto a crumb below sea level (world y 0).
// - 0.2.1: the lift also works on vehicle crumbs (an NPC that fell through a hatch); an NPC put onto a vehicle crumb is
//   set 0.25 m above it so it can't start inside the deck (that kicked a small boat hard enough to nearly capsize it);
//   the shortcut only cuts a real detour (path skipped >= 6 m and >= 2.5x the straight distance), never a walk
//   around a hatch.
// - After the game runs: clears the give-up flag, so only "stop following", carrying, the leader leaving or a mission
//   ends a follow. Reached crumbs are handed to the next NPC in the line, the way the game does (0x7cc2ff).
// - 0.2.4: the RVAs here are the addresses on build 0x6b21ad68; addr_find (game_addrs.h) finds the same code on the
//   running build, so the mod keeps working after a game update unless that code changed.
#include "addr_find.h"
#include "game.h"
#include "game_addrs.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"
#include "sdk_v2.hpp"

#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
constexpr uintptr_t kFollowRva = 0x7cbd50, kPushRva = 0x920020, kPopRva = 0x91ffb0, kMoveRva = 0x545b20,
                    kCopyRva = 0x5a7d40, kSetPosRva = 0x53fc70,
                    kRefreshRva = 0x7cb6e0;
constexpr uintptr_t kState = 0x28c, kLeader = 0x738, kNext = 0x740, kRing = 0x748, kCounter = 0x7e0,
                    kNotNear = 0x795, kGiveUp = 0x796, kOnLadder = 0x2168, kPos = 0x68, kWorldOff = 0x6568,
                    kSetPosSlot = 0x128, kInput = 0x798, kSubmerged = 0x60c;
constexpr uint64_t kInputJump = 0x20;
constexpr uint32_t kFreezeAt = 0xf0, kTypeGround = 1;
constexpr double kLeash = 8.0;

struct Check { uintptr_t rva; uint8_t len; uint8_t b[32]; };
const Check kChecks[] = {
    // follower: state == 5 test (past the entry, which another mod may have hooked)
    {0x7cbd5d, 13, {0x83, 0xba, 0x8c, 0x02, 0x00, 0x00, 0x05, 0x48, 0x8b, 0xf2, 0x4c, 0x8b, 0xe1}},
    // follower: stuck counter > 0xf0 early-out, counter reset on reach
    {0x7cbdcb, 10, {0x81, 0xbe, 0xe0, 0x07, 0x00, 0x00, 0xf0, 0x00, 0x00, 0x00}},
    {0x7cbfb0, 7, {0x44, 0x89, 0xae, 0xe0, 0x07, 0x00, 0x00}},
    // follower: the only write of the give-up flag
    {0x7cc119, 7, {0xc6, 0x86, 0x96, 0x07, 0x00, 0x00, 0x01}},
    // follower: hand a reached crumb to the next follower (push, copy 0x5a7d40, pop)
    {0x7cc2ff, 19, {0x48, 0x8b, 0x8e, 0x40, 0x07, 0x00, 0x00, 0x48, 0x85, 0xc9, 0x74, 0x17, 0x48, 0x81, 0xc1, 0x48,
                    0x07, 0x00, 0x00}},
    {0x7cc312, 24, {0xe8, 0x09, 0x3d, 0x15, 0x00, 0x48, 0x8b, 0xc8, 0x48, 0x8b, 0xd3, 0xe8, 0x1e, 0xba, 0xdd, 0xff,
                    0x48, 0x8b, 0xcf, 0xe8, 0x86, 0x3c, 0x15, 0x00}},
    // type-1 crumb: +0x10 copied to +0x70 every tick
    {0x7cbd0f, 27, {0x48, 0x8b, 0x46, 0x10, 0x48, 0x89, 0x46, 0x70, 0x48, 0x8b, 0x46, 0x18, 0x48, 0x89, 0x46, 0x78,
                    0x48, 0x8b, 0x46, 0x20, 0x48, 0x89, 0x86, 0x80, 0x00, 0x00, 0x00}},
    // world tick: give-up flag -> stop following (0x5a4fa0), world = [game] + 0x6568
    {0x7a869d, 25, {0x80, 0xba, 0x96, 0x07, 0x00, 0x00, 0x00, 0x74, 0x28, 0x49, 0x8b, 0x0c, 0x24, 0x48, 0x81, 0xc1,
                    0x68, 0x65, 0x00, 0x00, 0xe8, 0x3a, 0xe3, 0xdf, 0xff}},
    // character update: set-position call with [P] + 0x6568, and the follower call
    {0x7c5bd3, 11, {0x49, 0x8b, 0x55, 0x00, 0x48, 0x81, 0xc2, 0x68, 0x65, 0x00, 0x00}},
    {0x7c5bf1, 9, {0x48, 0x8b, 0xce, 0xff, 0x90, 0x28, 0x01, 0x00, 0x00}},
    {0x7c5f9e, 17, {0x41, 0x83, 0x3e, 0x01, 0x75, 0x0b, 0x48, 0x8b, 0xd6, 0x49, 0x8b, 0xcd, 0xe8, 0xa1, 0x5d, 0x00,
                    0x00}},
    // ring push / pop, entry copy, move command, set-position method
    {0x920020, 32, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x8b, 0x49, 0x10, 0x44, 0x8b, 0x43, 0x08,
                    0x41, 0x3b, 0xc8, 0x75, 0x1d, 0x43, 0x8d, 0x14, 0x00, 0xb8, 0x20, 0x00, 0x00, 0x00, 0x3b, 0xd0}},
    {0x91ffb0, 24, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xc0, 0x8b, 0x49, 0x08, 0x44, 0x8b,
                    0x4b, 0x0c, 0x44, 0x8d, 0x41, 0xff, 0x45, 0x3b}},
    {0x5a7d40, 24, {0x8b, 0x02, 0x89, 0x01, 0x8b, 0x42, 0x04, 0x89, 0x41, 0x04, 0x8b, 0x42, 0x08, 0x89, 0x41, 0x08,
                    0x48, 0x8b, 0x42, 0x10, 0x48, 0x89, 0x41, 0x10}},
    {0x545b20, 26, {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x55, 0x57, 0x41, 0x54, 0x41,
                    0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0x38, 0xff, 0xff, 0xff}},
    // crumb refresh (rewrites +0x70 from the entry's type and source), as the follower calls it per entry at 0x7ca37d
    {0x7cb6e0, 17, {0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x49, 0x8d, 0x6b, 0xb8, 0x48, 0x81, 0xec, 0x38, 0x01, 0x00, 0x00,
                    0x48}},
    {0x7cbda7, 11, {0x49, 0x8b, 0xcc, 0x48, 0x03, 0x17, 0xe8, 0x2e, 0xf9, 0xff, 0xff}},
    {0x53fc70, 26, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x40, 0x41, 0x0f, 0x10, 0x00, 0x48, 0x8b,
                    0xda, 0x48, 0x8b, 0xf9, 0xf2, 0x41, 0x0f, 0x10, 0x48, 0x10}},
};

using FollowFn = void(__fastcall*)(void*, void*);
using PushFn = uint8_t*(__fastcall*)(void*);
using PopFn = void(__fastcall*)(void*);
using CopyFn = void(__fastcall*)(void*, const void*);
using MoveFn = void(__fastcall*)(void*, const double*, bool);
using SetPosFn = void(__fastcall*)(void*, void*, const double*);
using RefreshFn = void(__fastcall*)(void*, void*);
FollowFn g_follow = nullptr;
PushFn g_push = nullptr;
PopFn g_pop = nullptr;
CopyFn g_copy = nullptr;
MoveFn g_move = nullptr;
RefreshFn g_refresh = nullptr;
uintptr_t g_setpos = 0; // expected address of the character's vtable slot 0x128
uintptr_t g_follow_at = 0; // the follower function on the running build
bool g_ready = false;
uintptr_t g_vt_char = 0;

// settings
bool s_keep = true, s_reach = true, s_catch_up = true, s_jump = true;
double s_reach_height = 2.0, s_hop_height = 2.5, s_hop_drop = 3.0, s_hop_dist = 3.0, s_drop_dist = 6.0;
uint32_t s_hop_ticks = 120, s_drop_ticks = 210, s_jump_ticks = 60, s_unstick_skips = 3;
ULONGLONG s_stall_ms = 8000;
bool s_shortcut = true;
double s_shortcut_dist = 2.5;
constexpr double kShortcutHeight = 1.0;
constexpr ULONGLONG kShortcutEveryMs = 500;
constexpr double kShortcutMinPath = 6.0, kShortcutMinRatio = 2.5;
constexpr double kVehicleLift = 0.25; // put an NPC this far above a vehicle crumb (ground crumbs: 0.05)
constexpr uint32_t kJumpGap = 45, kJumpHold = 3; // ticks between jump tries, ticks the jump bit is held
constexpr double kJumpMaxUp = 1.5;               // a jump can't get the NPC higher than this
ULONGLONG s_catch_up_tp_ms = 10000;

std::mutex g_mx;
ULONGLONG g_t0 = 0;

struct Npc {
    ULONGLONG last_seen = 0, last_kept_log = 0, catch_since = 0, catch_best_at = 0;
    double catch_best = 1e9;
    bool catching = false;
    uint32_t blocked = 0; // stuck cycles on a ladder crumb
    uint32_t jump_hold = 0, jumps = 0, skips_in_row = 0, prev_counter = 0;
    bool jump_release = false; // clear our Jump bit once after the hold (the game also clears the word each tick)
    ULONGLONG last_jump = 0, front_since = 0, last_shortcut = 0;
    uint32_t front_head = ~0u, front_count = 0;
    bool we_reset = false;
};
std::unordered_map<uintptr_t, Npc> g_npcs;

// totals for the periodic summary
struct Totals {
    uint32_t reach = 0, hop = 0, drop = 0, kept = 0, catch_ticks = 0, catch_tp = 0, jump = 0, unstick = 0, cut = 0;
} g_tot;
ULONGLONG g_last_summary = 0, g_last_prune = 0, g_last_peer_check = 0;
bool g_multiplayer = false;

uintptr_t rd(uintptr_t a) { return *reinterpret_cast<const uintptr_t*>(a); }
template <class T> T rv(uintptr_t a) { return *reinterpret_cast<const T*>(a); }
template <class T> void wv(uintptr_t a, T v) { *reinterpret_cast<T*>(a) = v; }
double secs() { return double(GetTickCount64() - g_t0) / 1000.0; }
unsigned id_of(uintptr_t ch) { return unsigned(ch & 0xffffff); }
double hdist(const double* a, const double* b) { return std::hypot(a[0] - b[0], a[2] - b[2]); }
double dist3(const double* a, const double* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}
bool finite3(const double* p) { return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]); }

struct View {
    uint32_t state, cap, head, count, counter, front_type;
    uint8_t not_near, on_ladder;
    float submerged;
    double pos[3], front[3], lpos[3];
    bool leader_ok;
};

// The game refreshes every crumb's world position (+0x70) inside the follower call; do the same for the front crumb
// before we read it (a crumb pushed into an empty ring is still zero there, and vehicle crumbs move).
void refresh_front(void* p_arg, uintptr_t ch) {
    __try {
        if (rd(ch) != g_vt_char) return;
        const uintptr_t ring = ch + kRing, data = rd(ring);
        const uint32_t cap = rv<uint32_t>(ring + 8), count = rv<uint32_t>(ring + 0x10);
        if (!count || !cap || !data) return;
        g_refresh(p_arg, reinterpret_cast<void*>(data + uintptr_t(rv<uint32_t>(ring + 0xc) % cap) * 0x88));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool read_view(uintptr_t ch, View& v) {
    __try {
        memset(&v, 0, sizeof v);
        if (rd(ch) != g_vt_char) return false;
        v.state = rv<uint32_t>(ch + kState);
        if (v.state != 5) return true;
        for (int i = 0; i < 3; ++i) v.pos[i] = rv<double>(ch + kPos + 8 * i);
        v.on_ladder = rd(ch + kOnLadder) != 0;
        v.counter = rv<uint32_t>(ch + kCounter);
        v.not_near = rv<uint8_t>(ch + kNotNear);
        v.submerged = rv<float>(ch + kSubmerged);
        const uintptr_t ring = ch + kRing;
        v.cap = rv<uint32_t>(ring + 8);
        v.head = rv<uint32_t>(ring + 0xc);
        v.count = rv<uint32_t>(ring + 0x10);
        if (v.count && v.cap && rd(ring)) {
            const uintptr_t e = rd(ring) + uintptr_t(v.head % v.cap) * 0x88;
            v.front_type = rv<uint32_t>(e);
            // type 1: the source position (+0x10) is what the game copies to +0x70
            const uintptr_t off = v.front_type == kTypeGround ? 0x10 : 0x70;
            for (int i = 0; i < 3; ++i) v.front[i] = rv<double>(e + off + 8 * i);
        } else {
            v.count = 0;
        }
        const uintptr_t l = rd(ch + kLeader);
        if (l && rd(l) == g_vt_char) {
            v.leader_ok = true;
            for (int i = 0; i < 3; ++i) v.lpos[i] = rv<double>(l + kPos + 8 * i);
        }
        return finite3(v.pos);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Same as the game at 0x7cc2ff: hand the front crumb to the next follower in the line, then pop it.
bool consume_front(uintptr_t ch) {
    __try {
        const uintptr_t ring = ch + kRing;
        const uint32_t cap = rv<uint32_t>(ring + 8), count = rv<uint32_t>(ring + 0x10);
        if (!count || !cap || !rd(ring)) return false;
        const uintptr_t front = rd(ring) + uintptr_t(rv<uint32_t>(ring + 0xc) % cap) * 0x88;
        const uintptr_t next = rd(ch + kNext);
        if (next && rd(next) == g_vt_char) {
            uint8_t* e = g_push(reinterpret_cast<void*>(next + kRing));
            // the push may have grown the next follower's ring, never ours, so `front` is still valid
            if (e) g_copy(e, reinterpret_cast<const void*>(front));
        }
        g_pop(reinterpret_cast<void*>(ring));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Index (from the front) of the newest ground crumb within reach of the NPC at about its height, or 0 when none past the
// front. Ground crumbs keep their source position at +0x10.
uint32_t shortcut_index(uintptr_t ch, const double* pos) {
    __try {
        const uintptr_t ring = ch + kRing, data = rd(ring);
        const uint32_t cap = rv<uint32_t>(ring + 8), head = rv<uint32_t>(ring + 0xc), count = rv<uint32_t>(ring + 0x10);
        if (!data || !cap || count < 2 || count > cap) return 0;
        for (uint32_t i = count - 1; i >= 1; --i) {
            const uintptr_t e = data + uintptr_t((head + i) % cap) * 0x88;
            if (rv<uint32_t>(e) != kTypeGround) continue;
            double p[3];
            for (int k = 0; k < 3; ++k) p[k] = rv<double>(e + 0x10 + 8 * k);
            if (!finite3(p)) continue;
            if (hdist(p, pos) > s_shortcut_dist || std::fabs(p[1] - pos[1]) > kShortcutHeight) continue;
            // only a real detour: the path it would skip (NPC -> crumb 0 -> ... -> crumb i) is long
            double len = 0, prev[3] = {pos[0], pos[1], pos[2]};
            for (uint32_t k = 0; k <= i; ++k) {
                const uintptr_t ek = data + uintptr_t((head + k) % cap) * 0x88;
                const uintptr_t off = rv<uint32_t>(ek) == kTypeGround ? 0x10 : 0x70;
                double q[3];
                for (int c = 0; c < 3; ++c) q[c] = rv<double>(ek + off + 8 * c);
                if (!finite3(q)) continue;
                len += dist3(prev, q);
                memcpy(prev, q, sizeof prev);
            }
            const double direct = dist3(p, pos);
            if (len >= kShortcutMinPath && len >= kShortcutMinRatio * std::fmax(direct, 0.5)) return i;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

constexpr double kSeaGuard = -0.5; // never put an NPC onto a crumb lower than this (world y; sea level is 0)
bool set_pos(uintptr_t ch, void* p_arg, const double* pos) {
    if (!(pos[1] >= kSeaGuard)) return false;
    __try {
        const uintptr_t fn = rd(rd(ch) + kSetPosSlot);
        if (fn != g_setpos) return false;
        void* world = reinterpret_cast<void*>(rd(reinterpret_cast<uintptr_t>(p_arg)) + kWorldOff);
        reinterpret_cast<SetPosFn>(fn)(reinterpret_cast<void*>(ch), world, pos);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool call_move(uintptr_t ch, const double* target, bool run) {
    __try {
        g_move(reinterpret_cast<void*>(ch), target, run);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool set_counter(uintptr_t ch, uint32_t v) {
    __try {
        wv<uint32_t>(ch + kCounter, v);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Returns true when the game's follow logic should be skipped this tick.
bool before_follow(void* p_arg, uintptr_t ch, ULONGLONG now) {
    refresh_front(p_arg, ch);
    View v;
    if (!read_view(ch, v) || v.state != 5 || !v.leader_ok || v.on_ladder) return false;
    Npc& n = g_npcs[ch];
    n.last_seen = now;
    // the game resets the stuck counter when it reaches a crumb: that's progress, so stop counting skips
    if (v.counter < n.prev_counter && !n.we_reset) n.skips_in_row = 0, n.jumps = 0;
    n.we_reset = false;
    n.prev_counter = v.counter;
    // the front crumb changes when one is reached or dropped (head moves) or the ring was empty
    if (v.head != n.front_head || (v.count && !n.front_count)) n.front_head = v.head, n.front_since = now;
    n.front_count = v.count;

    // 1) a ground crumb straight above or below counts as reached
    if (s_reach) {
        for (int i = 0; i < 16 && v.count && v.front_type == kTypeGround; ++i) {
            const double h = hdist(v.front, v.pos), dy = v.front[1] - v.pos[1];
            if (h >= 0.5 || std::fabs(dy) > s_reach_height || dist3(v.front, v.pos) < 0.5) break;
            if (!consume_front(ch)) return false;
            set_counter(ch, 0);
            n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
            ++g_tot.reach;
            refresh_front(p_arg, ch);
            if (!read_view(ch, v)) return false;
        }
    }

    // 1a) swimming: crumbs well below (on a sunk boat, the sea floor) can't be reached; drop them now
    if (v.submerged > 0.3f) {
        uint32_t sunk = 0;
        for (; sunk < 256 && v.count && (v.front_type == kTypeGround || v.front_type == 2) && finite3(v.front) &&
               v.front[1] < v.pos[1] - 2.0;
             ++sunk) {
            if (!consume_front(ch)) break;
            refresh_front(p_arg, ch);
            if (!read_view(ch, v)) return false;
        }
        if (sunk) {
            set_counter(ch, 0);
            n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
            g_tot.drop += sunk;
            swlog("[%.1f] npc %06x: swimming, dropped %u steps of the path that are under water below it", secs(),
                  id_of(ch), sunk);
        }
    }

    // 1b) shortcut: a later crumb of the path is right next to the NPC, so drop the older ones in front of it
    if (s_shortcut && v.count > 1 && now - n.last_shortcut >= kShortcutEveryMs) {
        n.last_shortcut = now;
        const uint32_t cut = shortcut_index(ch, v.pos);
        if (cut) {
            uint32_t dropped = 0;
            while (dropped < cut && consume_front(ch)) ++dropped;
            set_counter(ch, 0);
            n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
            g_tot.cut += dropped;
            if (dropped >= 8)
                swlog("[%.1f] npc %06x: shortcut, dropped %u steps of the path it no longer needs", secs(), id_of(ch),
                      dropped);
            refresh_front(p_arg, ch);
            if (!read_view(ch, v)) return false;
        }
    }

    // 2) leash: more than 8 m from both the player and the next crumb. The game would give up; walk after them.
    const double lead_h = hdist(v.lpos, v.pos);
    const bool has_ground = v.count && v.front_type == kTypeGround && finite3(v.front);
    const double crumb_d = v.count ? dist3(v.front, v.pos) : 1e9;
    // Only along ground crumbs (a path the player walked). With none (player seated, swimming, flying, teleported)
    // the game's leash makes the NPC stand still, and after_follow keeps it following: it waits for the player.
    if (s_catch_up && has_ground && !v.not_near && std::fmin(lead_h, crumb_d) > kLeash) {
        const double* target = v.front;
        const double d = crumb_d;
        if (!n.catching) {
            n.catching = true;
            n.catch_since = n.catch_best_at = now;
            n.catch_best = d;
            swlog("[%.1f] npc %06x: %.1f m behind (leash is 8 m), walking after the player instead of giving up",
                  secs(), id_of(ch), lead_h);
        }
        if (d < n.catch_best - 1.0) n.catch_best = d, n.catch_best_at = now;
        // no progress for a while: put it on the next crumb (a spot the player stood on)
        if (s_catch_up_tp_ms && has_ground && now - n.catch_best_at > s_catch_up_tp_ms) {
            double p[3] = {v.front[0], v.front[1] + (v.front_type == 2 ? kVehicleLift : 0.05), v.front[2]};
            if (set_pos(ch, p_arg, p)) {
                consume_front(ch);
                set_counter(ch, 0);
                n.blocked = 0;
                ++g_tot.catch_tp;
                swlog("[%.1f] npc %06x: no progress catching up for %.0f s, moved it %.1f m to the next crumb", secs(),
                      id_of(ch), double(s_catch_up_tp_ms) / 1000.0, crumb_d);
                n.catch_best = 1e9, n.catch_best_at = now;
                return true;
            }
        }
        if (call_move(ch, target, true)) {
            ++g_tot.catch_ticks;
            return true;
        }
        return false;
    }
    if (n.catching) {
        n.catching = false;
        swlog("[%.1f] npc %06x: caught up after %.1f s (%.1f m from the player)", secs(), id_of(ch),
              double(now - n.catch_since) / 1000.0, lead_h);
    }

    if (!v.count) return false;
    const double h = hdist(v.front, v.pos), dy = v.front[1] - v.pos[1];

    // 0) stalled: the same front crumb for too long with more of the path behind it. Ladder crumbs are left to the
    // ladder code; a seat crumb with nothing behind it means the player is still seated, so it stays.
    const bool ladder_front = v.front_type >= 4 && v.front_type <= 6;
    if (s_stall_ms && v.count > 1 && !ladder_front && now - n.front_since > s_stall_ms) {
        const bool can_put = (v.front_type == kTypeGround || v.front_type == 2) && finite3(v.front) && h <= 30.0;
        if (can_put && s_unstick_skips && n.skips_in_row + 1 >= s_unstick_skips) {
            double p[3] = {v.front[0], v.front[1] + (v.front_type == 2 ? kVehicleLift : 0.05), v.front[2]};
            if (set_pos(ch, p_arg, p)) {
                consume_front(ch);
                set_counter(ch, 0);
                n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
                ++g_tot.unstick;
                swlog("[%.1f] npc %06x: stalled %.0f s, moved it %.2f m (%+.2f m up) onto the next crumb", secs(),
                      id_of(ch), double(now - n.front_since) / 1000.0, h, dy);
                return true;
            }
        }
        if (consume_front(ch)) {
            ++n.skips_in_row;
            ++g_tot.drop;
            set_counter(ch, 0);
            n.we_reset = true;
            swlog("[%.1f] npc %06x: stalled %.0f s on a %s crumb %.2f m away, %+.2f m up: skipped it", secs(),
                  id_of(ch), double(now - n.front_since) / 1000.0,
                  v.front_type == kTypeGround ? "ground" : v.front_type == 2 ? "vehicle" : v.front_type == 3 ? "seat"
                  : "other",
                  h, dy);
            n.front_since = now;
            return false;
        }
    }

    // 3a) stuck: jump toward the crumb, as the player would (the game only jumps when on the ground)
    if (s_jump && s_jump_ticks && v.counter >= s_jump_ticks && v.counter <= kFreezeAt && has_ground && h >= 0.4 &&
        dy <= kJumpMaxUp && now - n.last_jump >= kJumpGap * 1000 / 60) {
        n.last_jump = now;
        n.jump_hold = kJumpHold;
        ++n.jumps;
        ++g_tot.jump;
        swlog("[%.1f] npc %06x: stuck %.1f s on a crumb %.2f m away, %+.2f m up: jump %u", secs(), id_of(ch),
              v.counter / 60.0, h, dy, n.jumps);
    }

    // 3b) stuck below or beside a ground crumb: lift it on. A crumb well below (the player jumped down) may be further.
    const double reach_h = dy < -1.0 ? std::fmax(s_hop_dist, s_drop_dist) : s_hop_dist;
    const bool walkable = has_ground || (v.count && v.front_type == 2 && finite3(v.front));
    if (s_hop_ticks && v.counter >= s_hop_ticks && v.counter <= kFreezeAt && walkable && h <= reach_h &&
        dy <= s_hop_height && dy >= -s_hop_drop) {
        double p[3] = {v.front[0], v.front[1] + (v.front_type == 2 ? kVehicleLift : 0.05), v.front[2]};
        if (set_pos(ch, p_arg, p)) {
            consume_front(ch);
            set_counter(ch, 0);
            n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
            ++g_tot.hop;
            swlog("[%.1f] npc %06x: stuck %.1f s on a crumb %.2f m away, %+.2f m up: lifted it on", secs(), id_of(ch),
                  v.counter / 60.0, h, dy);
            return true;
        }
    }

    // 4) still stuck: drop the crumb it can't reach. Ground and vehicle crumbs go at once; ladder crumbs (4/5/6) get
    // one more try first. Seat crumbs (3) are left to the game.
    if (s_drop_ticks && v.counter >= s_drop_ticks) {
        const bool ladder = v.front_type >= 4 && v.front_type <= 6;
        if (v.front_type == kTypeGround || v.front_type == 2 || (ladder && ++n.blocked >= 2)) {
            // several skips in a row and nothing reached: put it on the crumb instead of skipping it
            if (s_unstick_skips && n.skips_in_row >= s_unstick_skips &&
                (v.front_type == kTypeGround || v.front_type == 2) && finite3(v.front) && h <= 30.0) {
                double p[3] = {v.front[0], v.front[1] + (v.front_type == 2 ? kVehicleLift : 0.05), v.front[2]};
                if (set_pos(ch, p_arg, p)) {
                    consume_front(ch);
                    set_counter(ch, 0);
                    n.blocked = 0, n.skips_in_row = 0, n.jumps = 0, n.we_reset = true;
                    ++g_tot.unstick;
                    swlog("[%.1f] npc %06x: still stuck after %u skips, moved it %.2f m (%+.2f m up) onto the next crumb",
                          secs(), id_of(ch), s_unstick_skips, h, dy);
                    return true;
                }
            }
            if (consume_front(ch)) {
                n.blocked = 0;
                ++n.skips_in_row;
                ++g_tot.drop;
                swlog("[%.1f] npc %06x: stuck %.1f s on a %s crumb %.2f m away, %+.2f m up: skipped it", secs(),
                      id_of(ch), v.counter / 60.0,
                      v.front_type == 2 ? "vehicle" : ladder ? "ladder" : "ground", h, dy);
            }
        }
        set_counter(ch, 0);
        n.we_reset = true;
    }
    return false;
}

// Press the character's Jump input after the game's follow logic ran (its move command rewrites other bits of the same
// word with read-modify-write, so ours survives until the character update latches it).
void press_jump(uintptr_t ch) {
    auto it = g_npcs.find(ch);
    if (it == g_npcs.end()) return;
    Npc& n = it->second;
    if (!n.jump_hold && !n.jump_release) return;
    __try {
        if (rd(ch) != g_vt_char) { n.jump_hold = 0, n.jump_release = false; return; }
        const uint64_t in = rv<uint64_t>(ch + kInput);
        if (n.jump_hold && rv<uint32_t>(ch + kState) == 5) {
            --n.jump_hold;
            n.jump_release = true;
            wv<uint64_t>(ch + kInput, in | kInputJump);
        } else {
            n.jump_hold = 0, n.jump_release = false;
            wv<uint64_t>(ch + kInput, in & ~kInputJump);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n.jump_hold = 0, n.jump_release = false;
    }
}

void after_follow(uintptr_t ch, ULONGLONG now) {
    press_jump(ch);
    if (!s_keep) return;
    uint8_t gave_up = 0;
    uint32_t counter = 0;
    __try {
        if (rd(ch) != g_vt_char || rv<uint32_t>(ch + kState) != 5) return;
        gave_up = rv<uint8_t>(ch + kGiveUp);
        counter = rv<uint32_t>(ch + kCounter);
        if (gave_up) wv<uint8_t>(ch + kGiveUp, 0);
        // never let the counter sit past the game's freeze point (it early-outs for good above 240)
        if (counter > kFreezeAt) wv<uint32_t>(ch + kCounter, s_drop_ticks ? s_drop_ticks : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (gave_up) {
        ++g_tot.kept;
        Npc& n = g_npcs[ch];
        if (now - n.last_kept_log > 5000) {
            n.last_kept_log = now;
            swlog("[%.1f] npc %06x: the game wanted to give up following (counter %u); kept it following", secs(),
                  id_of(ch), counter);
        }
    }
}

void housekeeping(ULONGLONG now) {
    if (now - g_last_summary >= 30000) {
        g_last_summary = now;
        if (g_tot.reach || g_tot.hop || g_tot.drop || g_tot.kept || g_tot.catch_ticks || g_tot.catch_tp || g_tot.jump ||
            g_tot.unstick || g_tot.cut)
            swlog("[%.1f] last 30 s: %u crumbs reached sideways, %u cut by shortcuts, %u jumps, %u lifts, %u skipped "
                  "crumbs, %u unsticks, %u give-ups blocked, %.1f s catching up, %u catch-up moves",
                  secs(), g_tot.reach, g_tot.cut, g_tot.jump, g_tot.hop, g_tot.drop, g_tot.unstick, g_tot.kept,
                  g_tot.catch_ticks / 60.0, g_tot.catch_tp);
        g_tot = Totals{};
    }
    if (now - g_last_prune >= 60000) {
        g_last_prune = now;
        for (auto it = g_npcs.begin(); it != g_npcs.end();)
            it = now - it->second.last_seen > 60000 ? g_npcs.erase(it) : std::next(it);
    }
}

void __fastcall follow_detour(void* p_arg, void* chp) {
    const uintptr_t ch = reinterpret_cast<uintptr_t>(chp);
    if (!g_ready || !ch || !p_arg) {
        g_follow(p_arg, chp);
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_last_peer_check >= 1000) {
        g_last_peer_check = now;
        std::vector<swml_peer> peers;
        const bool mp = swml2::peers(peers) == SWML_OK && !peers.empty();
        if (mp != g_multiplayer) {
            g_multiplayer = mp;
            swlog("[%.1f] %s", secs(), mp ? "other players connected: off until you play alone (follow state isn't "
                                            "synced between players yet)"
                                          : "playing alone: on");
        }
    }
    if (g_multiplayer) {
        g_follow(p_arg, chp);
        return;
    }
    bool skip;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        housekeeping(now);
        skip = before_follow(p_arg, ch, now);
    }
    if (!skip) g_follow(p_arg, chp);
    std::lock_guard<std::mutex> lk(g_mx);
    after_follow(ch, now);
}

bool install_hook() {
    if (!g_ready) return true;
    if (!hook_address(g_follow_at, reinterpret_cast<void*>(&follow_detour),
                      reinterpret_cast<void**>(&g_follow))) {
        g_ready = false;
        mod_status("Off: couldn't hook the follower function (see npc_follow.log)");
        swlog("hook on rva %llx failed", static_cast<unsigned long long>(kFollowRva));
        return false;
    }
    swlog("hooked the follower function at rva %llx", static_cast<unsigned long long>(kFollowRva));
    return true;
}
HookRegistrar g_reg{{"npc follow fix", false, &install_hook}};

bool read_double(const wchar_t* name, double& out, double lo, double hi) {
    std::wstring v;
    if (swml2::setting(L"follow", name, v) != SWML_OK || v.empty()) return false;
    const double d = _wtof(v.c_str());
    if (!(d >= lo && d <= hi)) {
        swlog("setting %ls=%ls out of range (%.1f..%.1f), keeping %.2f", name, v.c_str(), lo, hi, out);
        return false;
    }
    out = d;
    return true;
}
// Accepts exactly what the launcher's schema bool accepts (any case): 1/true/yes/on and 0/false/no/off.
void read_bool(const wchar_t* name, bool& out) {
    std::wstring v;
    if (swml2::setting(L"follow", name, v) != SWML_OK || v.empty()) return;
    for (const wchar_t* t : {L"1", L"true", L"yes", L"on"})
        if (_wcsicmp(v.c_str(), t) == 0) return void(out = true);
    for (const wchar_t* f : {L"0", L"false", L"no", L"off"})
        if (_wcsicmp(v.c_str(), f) == 0) return void(out = false);
    swlog("setting %ls=%ls is not on or off, keeping %s", name, v.c_str(), out ? "on" : "off");
}

bool setup() {
    g_t0 = GetTickCount64();
    const uintptr_t base = game_base();
    swlog("NPC Follow Fix 0.2.4");
    const int failed = addr_find::init(game_addrs::kRecipes, game_addrs::kChecks,
                                       [](const char* name) { swlog("not found: %s", name); });
    swlog("game build %08x; addresses found at run time (reference build %08x)", game_build(), game_addrs::kRefBuild);
    if (failed) swlog("%d of %zu game addresses not found", failed, std::size(game_addrs::kRecipes));
    for (const Check& c : kChecks)
        if (!addr_find::same(uint32_t(c.rva), c.b, c.len)) {
            swlog("code at rva %llx doesn't match this game version: off", static_cast<unsigned long long>(c.rva));
            mod_status("Off: the game code it needs looks different (new game version?)");
            return true;
        }
    // the checks above cover every other function (same() fails on an address it couldn't find); the follower's entry
    // has none, since another mod may have hooked it
    g_follow_at = addr_find::live(kFollowRva);
    if (!g_follow_at) {
        swlog("follower function (rva %llx) not found in this game version: off",
              static_cast<unsigned long long>(kFollowRva));
        mod_status("Off: the game code it needs looks different (new game version?)");
        return true;
    }
    g_vt_char = native_find_vtable("c_scene_object_character");
    if (!g_vt_char) {
        mod_status("Off: character class not found");
        swlog("c_scene_object_character vtable not found: off");
        return true;
    }
    g_setpos = addr_find::live(kSetPosRva);
    if (rd(g_vt_char + kSetPosSlot) != g_setpos) {
        mod_status("Off: character set-position method not where expected");
        swlog("vtable slot 0x128 is %llx, expected rva %llx: off",
              static_cast<unsigned long long>(rd(g_vt_char + kSetPosSlot) - base),
              static_cast<unsigned long long>(addr_find::here(kSetPosRva)));
        return true;
    }
    read_bool(L"keep_following", s_keep);
    read_bool(L"sideways_reach", s_reach);
    read_bool(L"catch_up", s_catch_up);
    read_bool(L"jump", s_jump);
    read_bool(L"shortcut", s_shortcut);
    read_double(L"shortcut_distance", s_shortcut_dist, 0.5, 6.0);
    read_double(L"reach_height", s_reach_height, 0.0, 5.0);
    double hop_s = s_hop_ticks / 60.0, drop_s = s_drop_ticks / 60.0, tp_s = s_catch_up_tp_ms / 1000.0,
           jump_s = s_jump_ticks / 60.0, unstick = s_unstick_skips;
    read_double(L"jump_after_seconds", jump_s, 0.0, 3.9);
    read_double(L"drop_max_distance", s_drop_dist, 0.0, 10.0);
    read_double(L"unstick_after_skips", unstick, 0.0, 20.0);
    double stall_s = s_stall_ms / 1000.0;
    read_double(L"stall_seconds", stall_s, 0.0, 120.0);
    s_stall_ms = ULONGLONG(stall_s * 1000.0 + 0.5);
    s_jump_ticks = uint32_t(jump_s * 60.0 + 0.5);
    s_unstick_skips = uint32_t(unstick + 0.5);
    read_double(L"lift_after_seconds", hop_s, 0.0, 3.9);
    read_double(L"skip_after_seconds", drop_s, 0.0, 3.9);
    read_double(L"lift_max_height", s_hop_height, 0.0, 5.0);
    read_double(L"lift_max_drop", s_hop_drop, 0.0, 10.0);
    read_double(L"lift_max_distance", s_hop_dist, 0.0, 6.0);
    read_double(L"catch_up_move_after_seconds", tp_s, 0.0, 600.0);
    s_hop_ticks = uint32_t(hop_s * 60.0 + 0.5);
    s_drop_ticks = uint32_t(drop_s * 60.0 + 0.5);
    s_catch_up_tp_ms = ULONGLONG(tp_s * 1000.0 + 0.5);
    g_push = reinterpret_cast<PushFn>(addr_find::live(kPushRva));
    g_pop = reinterpret_cast<PopFn>(addr_find::live(kPopRva));
    g_copy = reinterpret_cast<CopyFn>(addr_find::live(kCopyRva));
    g_move = reinterpret_cast<MoveFn>(addr_find::live(kMoveRva));
    g_refresh = reinterpret_cast<RefreshFn>(addr_find::live(kRefreshRva));
    g_ready = true;
    swlog("ready: keep following %d, sideways reach %d (up to %.1f m), jump %d after %.1f s, lift after %.1f s (up "
          "%.1f / down %.1f m, within %.1f m, %.1f m when dropping), skip after %.1f s, unstick after %u skips, stall "
          "%.0f s, shortcut %d (%.1f m), catch up %d (move after %.1f s)",
          s_keep, s_reach, s_reach_height, s_jump, s_jump_ticks / 60.0, s_hop_ticks / 60.0, s_hop_height, s_hop_drop,
          s_hop_dist, s_drop_dist, s_drop_ticks / 60.0, s_unstick_skips, s_stall_ms / 1000.0, s_shortcut, s_shortcut_dist, s_catch_up, s_catch_up_tp_ms / 1000.0);
    mod_status("OK");
    return true;
}
ModSetup registration{setup};
} // namespace
