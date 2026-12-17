// AutoWalk — walks the player to a target picked with the object scanner.
//
//   Idle -> Walking -> (arrive | stuck | cancel) -> Idle
//
// Movement = how a sighted player actually moves: TURN toward the goal with
// mouse-look (the engine's own turn path — writing player->rotZ directly fights
// the movement controller and makes the player spin), and hold FORWARD (W) once
// roughly facing it. Forward-only can't orbit a target the way pure strafing
// can. We follow navmesh waypoints when a path was found, else a straight line.
// The player hears distance callouts and a clear stop reason.

#include "f3a/modules.h"
#include "f3a/game_access.h"
#include "f3a/navmesh.h"
#include "f3a/polling_loop.h"
#include "f3a/player_mover.h"
#include "f3a/roadnet.h"
#include "f3a/worlddoors.h"
#include "f3a/questobjs.h"
#include "f3a/noteseries.h"
#include "f3a/merchants.h"
#include "f3a/questgivers.h"
#include "f3a/itemvalue.h"
#include "f3a/menu_dispatch.h"
#include "f3a/hotkeys.h"
#include "f3a/tolk_bridge.h"
#include "f3a/strings.h"
#include "f3a/config.h"
#include "f3a/logger.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace f3a::modules::autowalk {
namespace {

enum class State { Idle, Walking };

State        g_state = State::Idle;
DWORD        g_walk_since = 0;     // GetTickCount when this walk began (StartTo)
game::Vec3   g_target_pos{};
std::string  g_target_name;
const void*  g_target_refr = nullptr;   // destination ref (for Alt+Home teleport)
uint32_t     g_target_form = 0;
// Where the target's model is, from its origin (x, y): walked to instead of
// the origin when they are far apart (game::RefModelCenter). 0, 0 = the origin.
game::Vec3   g_target_off{};
bool TargetOffModel() { return g_target_off.x != 0.0f || g_target_off.y != 0.0f; }
// One drop of this walk could not be taken: no more drops on it. A balcony's
// rim is many ledges side by side (83 on the Vault 101 atrium's mesh), a
// railing stands along all of it, and the wall probe saw through it at
// one of them - banning the ledges one at a time sent a friend's walk to the
// Overseer's office back to the same rail again and again (2026-11-01).
bool         g_no_drops = false;
// Quest mode: re-read the live objective marker each tick instead of walking to
// the position it had when the key was pressed. Objectives advance mid-route
// (and DLC quests can hijack the tracked slot), so a cached marker walks you to
// the wrong place. The beacon already worked this way.
bool         g_follow_quest = false;

// Navmesh path (waypoints from player to target). When present we steer to the
// current waypoint instead of straight at the target — that routes around
// walls. Empty = straight-line.
std::vector<game::Vec3> g_waypoints;
size_t       g_wp_index   = 0;
bool         g_have_path  = false;
// Places this walk must route round: locked doors met on the way.
std::vector<game::Vec3> g_avoid;
// Armed mines met in this place (MineCheck), each logged once. Points of one
// place's coordinates.
std::vector<game::Vec3> g_mine_avoid;
uint32_t g_mine_space = 0;
// The walk goes TO a mine (to disarm it with End): it stops short of it -
// outside the 100 units that set it off, within End's 300.
bool g_target_mine = false;
constexpr float kMineArrive = 230.0f;
// Where this walk has been (every 40 units), and the way back along it out
// of a pocket off the walkable mesh (BeginBacktrack) - once per walk.
std::vector<game::Vec3> g_trail;
bool g_backtracked  = false;
bool g_backtracking = false;
// Lost-the-path check: how far off the route counts as lost, and how often a
// new route may be worked out (a rebuild every tick would be its own problem).
constexpr float kLostDist       = 450.0f;
bool g_lost_said = false;   // "lost the route" already said in this episode
constexpr float kRebuildEvery   = 3.0f;
float        g_rebuild_cooldown = 0.0f;
// Advance when this close: a little over the turning circle (160 u/s at
// 4 rad/s = 40 units), as the FNV mod does (32, or 1.2 x the turn radius).
// It was 96 - the walk turned for the next point a metre and a half before
// each corner and cut every one of them into the wall (a sighted friend: "it
// bumps into every wall").
constexpr float kWaypointRadius = 48.0f;
// How far a corner of the engine's route is moved off the wall it turns
// round: the player's half-width and a margin.
constexpr float kCornerClearance = 40.0f;
// The walk's own speed now (the game's walk or run), its turning circle
// capped at 64 units as the mover caps it in turns.
float TurnRadius()
{
    const float speed = mover::CurrentSpeed();
    return (speed < 256.0f ? speed : 256.0f) / 4.0f;
}
float WaypointRadius()
{
    const float turn = TurnRadius();
    return turn * 1.2f > kWaypointRadius ? turn * 1.2f : kWaypointRadius;
}

// The engine's pathfinder is the PRIMARY route, as in the FNV mod; ours (the
// navmesh A*) is worked out too, but only walked when the engine has nothing.
game::Vec3 g_route_goal{};          // where the last engine request is to lead
bool   g_route_engine   = false;    // the route being walked is the engine's
bool   g_route_partial  = false;    // ...and it ends short of its goal
float  g_leg_start_dist = 0.0f;     // distance to the goal when that leg began
int    g_route_legs     = 0;        // engine legs asked for on this walk
float  g_engine_wait    = 0.0f;     // s left to stand and wait for its answer
bool   g_engine_given_up = false;   // a short leg gained nothing: ours from here
bool   g_engine_said_none = false;  // its last answer was "no route"
bool   g_cross_engine   = false;    // cross mode: the game's route to the TARGET is awaited
game::Vec3 g_probe_pos{};           // where the player stood at the last stall probe
constexpr float kEngineWaitSecs  = 1.5f;
constexpr int   kMaxRouteLegs    = 100;     // the FNV mod's cap
constexpr float kPartialResidual = 256.0f;  // route ends this far short = partial
constexpr float kLegMinGain      = 500.0f;  // a leg must gain this to ask for another
// --- Long walks: legs along the roads ------------------------------------------
// A far goal in this worldspace is walked in legs — points ~1500 units apart
// on the walk graph (roadnet::Route: the navmesh worked out offline, roads
// preferred), or, with no graph, pieces of the straight line — and each leg
// is asked of the engine as a point. g_legs holds the intermediate goals;
// the walk's own goal (g_target_pos) is not among them.
std::vector<game::Vec3> g_legs;
size_t g_leg = 0;
bool   g_legs_road = false;
int    g_leg_skips = 0;                   // legs given up on in a row
constexpr float kLegArrive = 250.0f;      // this near a leg's point: on to the next
// Beyond this the walk is cut into legs. Nearer, the engine sees the whole way
// (the loaded cells reach ~8000 units out) and routes it better than any
// coarse graph: in Megaton, at 3700 units, the graph took the player down into
// the crater under Moira's shop instead of along the walkway to its door.
constexpr float kLongWalk  = 7000.0f;
constexpr float kLegMax    = 3500.0f;     // a straight leg is at most this long
bool OnLegs() { return g_leg < g_legs.size(); }
// Legs from the walk graph carry the ground's real height: a leg counts as
// reached only on its own level (a deck straight above is not reached).
bool g_legs_graph = false;
constexpr float kLegLevel = 220.0f;

bool LegLevelOk(const game::Vec3& leg, const game::Vec3& pp)
{
    return !g_legs_graph || std::fabs(leg.z - pp.z) <= kLegLevel;
}
game::Vec3 LegGoal();                     // defined below (needs g_target_pos)

// --- A door far away, on the way to another place --------------------------------
// The world-door table can name a door that is not loaded yet (Megaton's gate,
// seen from the Vault 101 exit). It is walked to like an ordinary target — the
// legs above — and crossed once it is in reach. The real target waits here.
bool        g_far_door = false;
uint32_t    g_far_door_form = 0;
std::string g_far_door_name;
int         g_far_travel = 0;       // the far "door" is a DLC travel point (worlddoors::Hop::travel)
game::Vec3  g_far_door_pos{};
game::Vec3  g_final_pos{};
std::string g_final_name;
const void* g_final_refr = nullptr;
uint32_t    g_final_form = 0;
uint32_t    g_final_space = 0;   // its place, when given (g_target_space_hint)

// While we have no path, keep retrying BuildPath as we move — once we near the
// stairs / a connected mesh region the path (which handles height) is found.
float        g_path_retry_timer = 0.0f;
bool         g_floor_warned     = false;   // announced the "other floor" hint once
constexpr float kPathRetryEvery = 2.0f;    // seconds between path retries

// Stuck detection: track PROGRESS TOWARD THE TARGET over a sliding window, not
// raw movement — otherwise circling in place (moving, but not getting closer)
// reads as "not stuck" and the walker spins forever near an unreachable marker.
float        g_last_probe_dist = 0.0f;  // distance-to-target at the last probe
float        g_probe_timer  = 0.0f;
constexpr float kProbeEvery  = 2.0f;   // seconds
constexpr float kMinProgress = 16.0f;  // must get this many units CLOSER per window

// No distance callouts during a walk: the player asked for a quiet walk, and
// the beacon/scanner say how far on request.
float        g_close_timer   = 0.0f;   // seconds spent within kNearArrive

// Door-opening: when blocked, the obstacle is usually a closed door (e.g. the
// Overseer's office). Open the nearest one with the native Activate and resume.
// Track the last door tried so that, if we're STILL stuck against it after a
// grace period, we give up instead of toggling it shut again.
uint32_t     g_last_door     = 0;
float        g_door_cooldown = 0.0f;
// The door we just opened: hold still while it swings, then check it really
// opened before walking on.
float        g_door_hold     = 0.0f;
const void*  g_door_refr     = nullptr;
uint32_t     g_door_form     = 0;
std::string  g_door_name;
int          g_door_checks   = 0;        // state checks left before giving up
constexpr float kDoorHoldSecs  = 0.9f;   // stand still while the door swings
constexpr float kDoorGraceSecs = 2.0f;   // then don't count the doorway as stuck
constexpr float kDoorReach   = 300.0f;   // ~4.7 m — a door we've walked up to
// Stopping the walk at a door is an interruption, so it needs a tighter test
// than merely noticing one nearby: close, and roughly in the direction we are
// actually walking.
constexpr float kDoorStopReach = 200.0f;  // ~3 m
constexpr float kDoorStopCone  = 55.0f;   // degrees either side of the heading

// --- Cross-worldspace routing ----------------------------------------------
// When the target sits in a DIFFERENT coordinate frame (another cell/worldspace)
// we can't walk straight at its coordinates — we travel the LOAD DOORS that
// connect the spaces. We steer to a chosen load door, activate it to pass
// through, wait for the cell to load, then re-evaluate on the far side and
// repeat. Preference goes to a door that leads directly into the target's space;
// otherwise the nearest load door that doesn't just send us back where we came
// from. If no connecting door is reachable, or we get wedged, we teleport to the
// target as a last resort — so the player ALWAYS arrives.
bool         g_cross            = false;          // routing to a door to change space
const void*  g_cross_door_refr  = nullptr;        // door we're walking to
uint32_t     g_cross_door_form  = 0;
game::Vec3   g_cross_door_pos{};
std::string  g_cross_door_name;
// Transition tracking: after activating a door (or teleporting) we wait for the
// player's CELL to actually change, then let it settle a beat before reading the
// new position. g_cross_wait counts DOWN as an overall timeout for the change to
// happen (a locked/failed door never changes the cell → fall back); it only
// ticks while gameplay is active, so a load screen doesn't burn it. >0 means "a
// transition is in progress".
float        g_cross_wait       = 0.0f;
float        g_cross_settle     = 0.0f;           // settle timer after the cell changed
const void*  g_cross_prev_cell  = nullptr;        // cell at activation (detect the change)
int          g_hop_count        = 0;              // load doors traversed this trip
int          g_hop_limit        = 0;              // ...allowed: kMaxHops, or the table's chain + 6
int          g_cross_stuck      = 0;              // stalls while approaching a door
int          g_cross_person     = 0;              // ...of them with a person in the way
bool         g_cross_teleported = false;          // already used the teleport fallback
const void*  g_cross_from_cell  = nullptr;        // cell we left (skip the door back)
// Doors taken on this walk. They are DEPRIORITISED, not banned: a route that
// has to back out of a dead end still needs them, and in a vault that happens.
std::vector<uint32_t> g_cross_used_doors;
// Doors the world-door table named that were not there when the walk arrived
// (switched off by a quest): asked for again without them.
std::vector<uint32_t> g_table_missing;
bool         g_target_indoors   = false;          // is the destination inside?
constexpr int   kMaxHops        = 12;             // give up chaining doors past this
constexpr float kCrossTimeout   = 8.0f;           // s of active play w/o a cell change → fallback
constexpr float kCrossSettle    = 0.8f;           // s to settle after the cell changes
constexpr float kCrossDoorReach = 160.0f;         // close enough to use a load door
constexpr int   kCrossMaxStuck  = 4;              // stalls before the teleport fallback
constexpr int   kCrossScan      = 6000;           // radius to hunt for a load door

// --- Spots the game checks with a trigger box --------------------------------
// Some objectives mark a person, but what the game actually waits for is the
// player standing inside a small trigger box near them, often facing someone.
// Arriving "at arm's length" of the marked person never sets those off, so
// for these the walk goes to the box itself and stops ON it.
struct QuestSpot {
    uint32_t    marked;        // the reference the objective marks
    game::Vec3  spots[2];      // where to stand: the trigger boxes' centres
    int         count;
    uint32_t    face;          // who to face there (0 = nobody)
    const char* say;           // spoken on arrival (Polish)
    const char* say_en;        // ...and in English
};
const QuestSpot kQuestSpots[] = {
    // "Stań obok taty i pozwól Jonasowi zrobić zdjęcie" (CG02, Szybkie
    // dorastanie). The objective marks Dad, but the photo waits for the player
    // inside one of two small CG02PlayerPictureTrigger boxes (recorded bounds
    // 13 x 18 and 13 x 23 units) facing Jonas within 45 degrees —
    // CG02PlayerPictureTriggerSCRIPT in Fallout3.esm. The walk used to stop
    // beside Dad, and nothing happened.
    { 0x000300EF, { { 1654.0f, -12604.0f, 7100.0f }, { 1652.0f, -12749.0f, 7100.0f } }, 2,
      0x000300E8, "Stoisz na miejscu do zdjęcia, przodem do Jonasa.",
      "You're standing on the photo spot, facing Jonas." },
};
bool        g_precise = false;        // walking to a spot to stand ON
uint32_t    g_face_form = 0;          // turn to this person on arrival
std::string g_precise_say;
game::Vec3  g_marked_pos{};           // where the objective's marker was (quest walks)
// The boxes' recorded bounds are 13 x 18 units; whether those are half or
// whole sizes is not certain, so the mover aims for the middle. The walk
// counts as there a little wider: it looks only every 80 ms, and in play the
// photo was taken ("Uśmiech!") with the player 9 units from the middle while
// the walk, wanting 7, sidestepped about beside it until stopped by hand.
constexpr float kSpotRadius   = 5.0f;   // what the mover aims for
constexpr float kSpotArrive   = 12.0f;  // what counts as standing on it
constexpr float kSpotStall    = 40.0f;  // stalled this near: as near as it gets
constexpr float kSpotApproach = 64.0f;  // from here on, straight onto the spot
uint32_t    g_marked_form = 0;          // the person the objective marks (Dad)
const void* g_marked_refr = nullptr;

// The spot to walk to instead of the marked reference, if this is one of
// those walks. Only while the marked person is near the spot: Dad is marked at
// the party too, rooms away from where the photo is taken.
const QuestSpot* SpotFor(uint32_t form, const game::Vec3& marked, game::Vec3* spot)
{
    for (const auto& q : kQuestSpots) {
        if (q.marked != form) continue;
        auto pp = game::GetPlayerPosition();
        const game::Vec3* best = nullptr;
        float bestd = 1e30f;
        for (int i = 0; i < q.count; ++i) {
            const auto& s = q.spots[i];
            float mx = s.x - marked.x, my = s.y - marked.y;
            float md2 = mx * mx + my * my;
            if (!(md2 <= 600.0f * 600.0f)) continue;   // the person is elsewhere
            if (md2 < 40.0f * 40.0f) continue;          // they stand on this one
            float px = s.x - pp.x, py = s.y - pp.y;
            float d = px * px + py * py;
            if (d < bestd) { bestd = d; best = &s; }
        }
        if (best) { *spot = *best; return &q; }
    }
    return nullptr;
}

// --- Locked doors on a route ---------------------------------------------------
// The game's pathfinder routes the player through any door, locked or not, and
// so does our own mesh (a doorway is walkable floor). A walk along such a route
// ends at a door the player cannot open — in the prologue a friend could not
// reach Dad that way and had to teleport. So a route is checked BEFORE it is
// walked: a locked door near one of its legs goes on the avoid list and the
// route is worked out again round it.
constexpr float kDoorOnRoute = 70.0f;   // a leg this close passes through the door

float SegDist2D(const game::Vec3& p, const game::Vec3& a, const game::Vec3& b)
{
    float sx = b.x - a.x, sy = b.y - a.y;
    float len2 = sx * sx + sy * sy;
    float t = len2 > 1.0f ? ((p.x - a.x) * sx + (p.y - a.y) * sy) / len2 : 0.0f;
    if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
    float dx = a.x + t * sx - p.x, dy = a.y + t * sy - p.y;
    return std::sqrt(dx * dx + dy * dy);
}

bool AlreadyAvoided(const game::Vec3& p)
{
    for (const auto& a : g_avoid) {
        float dx = a.x - p.x, dy = a.y - p.y;
        if (dx * dx + dy * dy < 16.0f * 16.0f && std::fabs(a.z - p.z) < 64.0f) return true;
    }
    return false;
}

// The first locked door (not yet avoided) that the route passes, starting from
// where the player stands. Load doors are left out: a route inside one area
// ends at those, it does not pass through them.
bool LockedDoorOnRoute(const std::vector<game::Vec3>& wp, game::WorldEntity* out)
{
    if (wp.empty()) return false;
    auto pp = game::GetPlayerPosition();
    float reach = 0.0f;
    for (const auto& p : wp) {
        float dx = p.x - pp.x, dy = p.y - pp.y;
        float d = std::sqrt(dx * dx + dy * dy);
        if (d > reach) reach = d;
    }
    reach += 200.0f;
    if (reach > 9000.0f) reach = 9000.0f;
    auto ents = game::ScanNearby((int)reach, 400, /*actors_only*/false, false);
    const game::WorldEntity* best = nullptr;
    size_t bestLeg = (size_t)-1;
    for (const auto& e : ents) {
        if (e.kind != game::WorldEntity::Kind::Door || !e.locked || !e.refr) continue;
        if (e.load_door == 1 || e.open_state == 1) continue;
        if (AlreadyAvoided(e.position)) continue;
        // Its key in the pocket: the door opens like any other.
        if (uint32_t key = game::LockKeyForm(e.refr, e.form_id))
            if (game::GetPlayerItemCount(key) > 0) continue;
        game::Vec3 a = pp;
        for (size_t i = 0; i < wp.size() && i < bestLeg; ++i) {
            const auto& b = wp[i];
            bool level = std::fabs(e.position.z - a.z) < 160.0f ||
                         std::fabs(e.position.z - b.z) < 160.0f;
            if (level && SegDist2D(e.position, a, b) <= kDoorOnRoute) {
                best = &e; bestLeg = i;
                break;
            }
            a = b;
        }
    }
    if (!best) return false;
    *out = *best;
    return true;
}

// What the lock on a door is, in words.
std::string LockWords(int level)
{
    // The game's own rating (up to 25 easy, up to 50 average...) and the
    // Lockpick skill it needs, as the game's own message says it.
    const int i = level < 0 ? 5 : game::LockTier(level);
    if (i >= 5) return strings::T("potrzebny klucz", "requires a key");
    static const char* const kPl[] = { "zamek bardzo łatwy", "zamek łatwy", "zamek średni",
                                       "zamek trudny", "zamek bardzo trudny" };
    static const char* const kEn[] = { "very easy lock", "easy lock", "average lock",
                                       "hard lock", "very hard lock" };
    char buf[96];
    std::snprintf(buf, sizeof(buf), strings::T("%s, wytrychy %d", "%s, lockpick %d"),
                  strings::T(kPl[i], kEn[i]), game::LockSkillNeeded(i));
    return buf;
}

// What the player has for a lock: the key's name for one only a key opens,
// else their Lockpick skill and bobby pins (form 0x0000000A, "Spinka").
std::string LockAdvice(const void* refr, uint32_t form, int level)
{
    const int tier = level < 0 ? 5 : game::LockTier(level);
    if (tier >= 5) {
        std::string keyName;
        game::LockKeyForm(refr, form, &keyName);
        return keyName.empty() ? std::string()
                               : strings::T(" Klucz: ", " The key: ") + keyName + ".";
    }
    const float skill = game::GetPlayerAV(36);              // eActorVal_Lockpick
    const int pins = game::GetPlayerItemCount(0x0000000A);
    char buf[128];
    if (skill >= 0.0f)
        std::snprintf(buf, sizeof(buf), strings::T(" Twoje otwieranie zamków: %d, spinek: %d.",
                                                   " Your Lockpick: %d, bobby pins: %d."),
                      (int)skill, pins < 0 ? 0 : pins);
    else
        std::snprintf(buf, sizeof(buf), strings::T(" Spinek: %d.", " Bobby pins: %d."),
                      pins < 0 ? 0 : pins);
    return buf;
}

// --- Something on the way that a switch opens ------------------------------------
// A door or a moving fixture the hand does not open - the secret door at the
// end of the Overseer's tunnel, the desk that slides off the tunnel - stands
// on a route that the game and our mesh both draw straight through it, so the
// walk ran into it, worked the same route out again and circled. Now the walk
// goes to its switch instead, turns the crosshair onto the switch and asks for
// E (the player presses it), and goes on to where it was going once the way
// is open. A locked door waits the same way while the player picks it.
struct Unblock {
    int         phase = 0;           // 0 none, 1 walking to the switch, 2 at it: E awaited,
                                     // 3 E pressed: waiting for the way to open
    bool        lock = false;        // a lock to pick (the "switch" is the door itself)
    const void* block_refr = nullptr;
    uint32_t    block_form = 0;
    std::string block_name;          // as said: its name, or "a closed passage"
    game::Vec3  block_pos{};
    bool        block_door = false;
    const void* open_refr = nullptr;
    uint32_t    open_form = 0;
    std::string open_name;
    game::Vec3  open_pos{};
    // The walk to go back to.
    game::Vec3  t_pos{};
    std::string t_name;
    const void* t_refr = nullptr;
    uint32_t    t_form = 0;
    bool        t_quest = false;
    DWORD       since = 0;           // when this phase began
    game::Vec3  stood{};             // where the player stood when it began
    bool        aim_said = false;
    bool        use_was_down = false;
};
Unblock g_ub;
bool g_ub_starting = false;          // StartTo is called by the unblocking itself
std::vector<uint32_t> g_ub_done;     // blockers dealt with on this walk
constexpr float kSwitchReach = 250.0f;   // stopped this near the switch: at it

constexpr float kArriveDist = 90.0f;   // ~1.4 m — close enough to activate
// If we stall this close to the target, treat it as arrival rather than an
// obstacle: the exact origin is often unreachable (inside furniture, behind a
// counter, off-navmesh), so "stuck right next to it" means we're effectively there.
constexpr float kNearArrive = 175.0f;  // ~2.7 m

// Floor-independent arrival backstop. The strict test also demands the same
// floor, and a target whose Z is wrong — quest markers especially — keeps that
// false for good, so a walk could circle its destination forever without ever
// announcing that it got there. Standing this close for this long IS arriving,
// whatever the height difference claims.
constexpr float kCloseArriveSecs = 2.5f;

// Different-floor guard: with no navmesh path we can't climb stairs, so if the
// target is well above/below us, stop and tell the player to use the beacon.
constexpr float kFloorDelta = 160.0f;

// No-reference cross-space test: with no target reference to compare cells with,
// a target this far away that the navmesh cannot path to is treated as being in
// another location rather than walked at blindly.
constexpr float kNoPathFarDist = 4000.0f;

// How near the end of a navmesh path has to land for that path to count as
// "this target is reachable on foot from here", whatever the cell records say.
// Generous on purpose: the last waypoint sits on walkable ground, and a target
// standing on a staircase, a platform or inside furniture is legitimately some
// way off the mesh — the overseer's office is 775 units above the floor the
// path ends on.
constexpr float kPathEndsNearTarget = 1000.0f;

// --- Turning via mouse-look ------------------------------------------------
// Relative bearing (deg, + = goal is to the right) -> horizontal mouse motion.
// CRUCIAL for third person: mouse-look there spins the CAMERA, not the body.
// The body only turns when it MOVES (and FO3 moves you in the camera direction
// in BOTH views, with rotZ snapping to the movement heading). So we must keep
// walking forward WHILE turning — then rotZ tracks the camera and this feedback
// loop converges. Gating forward on "already facing" deadlocked: body never
// moved, rotZ never updated, camera just spun around it forever.
//
// Turn rate. A low cap looked smoother but turned too slowly to track sharp
// corrections (the walker wandered / missed targets), so keep it fast enough to
// steer reliably — the "whip" is only visual and the player can't see it.
// Proportional, so it still eases as it lines up. Gain is INI-tunable
// (Voice/AutoWalkTurnGain).
constexpr long  kTurnMax  = 220;     // max mouse counts per tick
constexpr float kTurnDead = 4.0f;    // deg — don't turn inside this

// --- The key-injection gate ------------------------------------------------
//
// Under native walking NOTHING here presses a key or moves the mouse. Every
// "it said Zatrzymano and kept walking" bug this mod has had came from the same
// shape: an injected key outliving the walk that sent it — a key-up swallowed
// while a menu had focus, a recovery branch that pressed W without telling the
// mover, a stop that cleared one drive but not the other. A walk a blind player
// cannot stop is worse than a walk that steers badly: you walk into the enemy,
// into the radiation, off the walkway, with no way to break off.
//
// So the fix is not a better stop, it is having nothing to stop. The engine
// mover is driven by RESTATING a goal every tick, so not restating it is
// already a full stop — no state is left anywhere that could keep the player
// moving. That is how the FNV mod gets a reliable stop, and it is what the
// player asked for here: no keys at all, unless [Voice] NativeWalk is 0.
//
// Releases are never gated: if a run with NativeWalk = 0 left a key down, we
// still want to let go of it.
bool KeysAllowed() { return !config::Get().native_walk; }

// Native walking asked for, but the movement hook is not in place (a different
// game build). Refuse to walk rather than quietly fall back to keys — that
// silent fallback is precisely the thing being removed.
DWORD g_no_mover_said = 0;
void WarnNoMover()
{
    DWORD now = GetTickCount();
    if (g_no_mover_said && now - g_no_mover_said < 5000) return;
    g_no_mover_said = now;
    F3A_INFO("autowalk: NativeWalk on but the mover hook is not installed — "
             "refusing to walk (set [Voice] NativeWalk = 0 for the old key walk).");
    tolk::Speak(strings::T("Auto-chodzenie niedostępne na tej wersji gry. "
                           "Ustaw NativeWalk na 0 w pliku INI, żeby chodzić klawiszami.",
                           "Auto-walk is not available on this game version. "
                           "Set NativeWalk to 0 in the INI file to walk with keys."),
                tolk::Priority::System, true);
}

void TurnMouse(float relDeg)
{
    if (!KeysAllowed()) return;      // native walking turns the body itself
    if (std::fabs(relDeg) <= kTurnDead) return;
    long gain = config::Get().autowalk_turn_gain;
    if (gain < 1) gain = 1;
    long dx = (long)(relDeg * (float)gain);
    if (dx >  kTurnMax) dx =  kTurnMax;
    if (dx < -kTurnMax) dx = -kTurnMax;
    INPUT in{};
    in.type       = INPUT_MOUSE;
    in.mi.dx      = dx;             // relative, + = turn right
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof(in));
}

// --- Movement keys (scancodes: W=0x11, A=0x1E, S=0x1F, D=0x20) --------------
constexpr WORD kScanW = 0x11;
constexpr WORD kScanA = 0x1E;
constexpr WORD kScanS = 0x1F;
constexpr WORD kScanD = 0x20;
bool g_forward_down = false;
int  g_strafe_down = 0;   // 0 = none, -1 = left (A), +1 = right (D)

void SendScan(WORD scan, bool down)
{
    // Belt and braces for the gate above: whatever path reaches here, a PRESS
    // is impossible under native walking, so no caller added later can quietly
    // reintroduce a key that outlives its walk. Releases always go through.
    if (down && !KeysAllowed()) return;
    hotkeys::SuppressKey(scan);   // ours, not the player's — see SuppressKey
    INPUT in{};
    in.type       = INPUT_KEYBOARD;
    in.ki.wScan   = scan;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof(in));
}

// Hold any combination of the four move keys (edges only). This lets us drive
// the player by STRAFE — sliding toward the goal in 8 directions WITHOUT turning
// the camera (mouse-free) — instead of mouse-look. g_forward_down/g_strafe_down
// mirror the W and A/D state for the stuck probe and clean release.
bool g_kw = false, g_ka = false, g_ks = false, g_kd = false;

void Move(bool w, bool a, bool s, bool d)
{
    // Gate here as well as in SendScan, so the bookkeeping stays honest:
    // g_kw..g_kd must keep matching the game, or the next edge sends a key-up
    // for a key that was never pressed.
    if (!KeysAllowed()) { w = a = s = d = false; }
    if (w != g_kw) { SendScan(kScanW, w); g_kw = w; }
    if (a != g_ka) { SendScan(kScanA, a); g_ka = a; }
    if (s != g_ks) { SendScan(kScanS, s); g_ks = s; }
    if (d != g_kd) { SendScan(kScanD, d); g_kd = d; }
    g_forward_down = (w || a || s || d);   // "trying to move" for the stuck probe
    g_strafe_down  = a ? -1 : (d ? 1 : 0);
}

void Forward(bool down) { Move(down, false, false, false); }

// Jump (Space, scancode 0x39) — a classic unstick move: hop off a ledge/lip or
// over low rubble when strafing alone can't free us (e.g. wedged high on a rock
// at the start of a valid path). Held briefly then released = one hop.
constexpr WORD kScanJump = 0x39;
bool  g_kjump      = false;
float g_jump_timer = 0.0f;
void SetJump(bool down) { if (down != g_kjump) { SendScan(kScanJump, down); g_kjump = down; } }

// Let go of every movement key, whether or not we think it is down. Move() only
// sends EDGES, so the moment our bookkeeping and the game disagree — a key-up
// swallowed while a menu had focus, a walk cut short between the press and the
// release — the game is left holding W and the player walks on with nothing
// driving them. On the way out of a walk, two redundant messages are cheap
// insurance against that.
void ReleaseKeysHard()
{
    SendScan(kScanW, false);
    SendScan(kScanA, false);
    SendScan(kScanS, false);
    SendScan(kScanD, false);
    SendScan(kScanJump, false);
    g_kw = g_ka = g_ks = g_kd = false;
    g_kjump        = false;
    g_forward_down = false;
    g_strafe_down  = 0;
}
void TriggerJump()
{
    if (!KeysAllowed()) return;   // Space is an injected key like any other
    if (!g_kjump) { SetJump(true); g_jump_timer = 0.30f; }
}

// --- Stuck recovery: when forward progress stalls, strafe sideways to slip
// around whatever is there. It "feels" the obstacle by trial, since there is no
// path to follow when the navmesh gives none.
//
// It used to flip sides on EVERY stall, and that is why a walk toward something
// just past a crate turned into pacing: a step left, a step right, back to the
// same spot, forever — a log of it shows the distance going 253, 258, 354 while
// the mod kept announcing the same container. Going round an obstacle means
// COMMITTING to one side long enough to clear it. So the side is kept, and each
// further stall on that side strafes for longer; only after several failures is
// the other side tried, with the clock reset.
float g_recover_timer = 0.0f;   // seconds of strafing left; 0 = normal steering
int   g_recover_dir   = 1;      // side being tried
int   g_recover_tries = 0;      // consecutive attempts on THIS side
int   g_stuck_count   = 0;      // consecutive stalls without progress
constexpr float kRecoverSecs = 1.2f;
constexpr int   kSideTries   = 3;   // attempts before trying the other side
// Orbit detection: the closest we have ever been this walk, and how many
// probes in a row have failed to beat it.
float g_best_dist = 1e9f;
int   g_noimprove = 0;
constexpr float kOrbitRadius = 400.0f;  // only call it an orbit when already near
constexpr int   kOrbitProbes = 4;       // probes without improvement before stopping
constexpr int   kOrbitProbesWalk = 3;   // the same on an ordinary walk (6 s)
// Where a route walked to its end may stop short of a target it cannot reach
// itself - a terminal on a desk, an item on a counter: well within the reach
// of the activate key (End works at any distance).
constexpr float kTerminusArrive = 300.0f;
constexpr int   kMaxStuck    = 6;   // give up after this many failed sidesteps
                                    // (open terrain w/o navmesh needs more tries)

float DistanceToTarget()
{
    auto pp = game::GetPlayerPosition();
    float dx = g_target_pos.x - pp.x;
    float dy = g_target_pos.y - pp.y;
    return std::sqrt(dx * dx + dy * dy);
}

// The height from the player's feet to the target, + = up: to its origin, or
// for a thing that reaches up or down from it to the nearest part of it, and
// 0 when the feet are level with some part of it. The Megaton bomb lies
// tilted in its pool with its origin 167 units above the water the player
// wades in: measured to the origin it was "a floor up", and the walk stopped
// at the edge of the navmesh, 280 units away (2026-10-31).
float TargetDz()
{
    const float pz = game::GetPlayerPosition().z;
    float dz = g_target_pos.z - pz;
    float lo = 0.0f, hi = 0.0f;
    if (g_target_refr && g_target_form && game::IsLiveRef(g_target_refr, g_target_form) &&
        game::RefVerticalSpan(g_target_refr, &lo, &hi)) {
        if (pz >= lo && pz <= hi) return 0.0f;
        const float d = pz < lo ? lo - pz : hi - pz;
        if (std::fabs(d) < std::fabs(dz)) dz = d;
    }
    return dz;
}

game::Vec3 LegGoal() { return OnLegs() ? g_legs[g_leg] : g_target_pos; }

// What progress is measured against: the leg being walked on a long walk
// (a road can lead away from the target for a while), the target otherwise.
float ProgressDistance()
{
    if (!OnLegs()) return DistanceToTarget();
    auto pp = game::GetPlayerPosition();
    game::Vec3 g = g_legs[g_leg];
    float dx = g.x - pp.x, dy = g.y - pp.y;
    return std::sqrt(dx * dx + dy * dy);
}

// What is left of our own route from where the player stands: the way to
// the waypoint being walked to, then the route on from there. Following the
// route shortens it even where the route leads AWAY from the target - round
// a fence, out of a yard through its gate - which the straight distance to
// the target does not. In Tranquility Lane every such detour was taken for
// being stuck: waypoints were skipped and the walk cut straight into fences.
float RouteLeft()
{
    const auto& w = g_waypoints;
    size_t i = g_wp_index;
    if (i >= w.size()) return 0.0f;
    auto pp = game::GetPlayerPosition();
    float dx = w[i].x - pp.x, dy = w[i].y - pp.y;
    float left = std::sqrt(dx * dx + dy * dy);
    for (size_t j = i + 1; j < w.size(); ++j) {
        float sx = w[j].x - w[j - 1].x, sy = w[j].y - w[j - 1].y;
        left += std::sqrt(sx * sx + sy * sy);
    }
    return left;
}
// RouteLeft at the last probe, and the route it was measured on (a new route
// is judged from the window after it).
float      g_probe_route_left = -1.0f;
size_t     g_probe_route_size = 0;
game::Vec3 g_probe_route_end{};

// The point we currently steer toward: the active waypoint if we have a path,
// otherwise the leg's point (or the final target).
game::Vec3 CurrentGoal()
{
    if (g_have_path && g_wp_index < g_waypoints.size())
        return g_waypoints[g_wp_index];
    return LegGoal();
}

// Ask the game's own pathfinder for a route (it routes NPCs: doors, stairs,
// the links between navmeshes). To a reference when there is one, else to
// the bare point. False when it can't be asked — a reference whose place is
// not loaded (nothing for the engine to route to), switched off, or given up
// on for this walk.
bool RequestEngineRouteTo(const void* refr, uint32_t form, const game::Vec3& goal,
                          float radius)
{
    if (g_engine_given_up || !config::Get().engine_path) return false;
    if (refr || form) {
        if (!refr || !form || game::RefSpaceId(refr) == 0) return false;
        g_route_goal = goal;
        mover::RequestEnginePath(refr, form, radius);
        return true;
    }
    g_route_goal = goal;
    mover::RequestEnginePathToPoint(goal.x, goal.y, goal.z, radius);
    return true;
}

// The route for what the walk is doing now: the door it is heading for in
// cross mode, the leg's point on a long walk, the target otherwise.
bool RequestEngineRoute()
{
    if (g_cross)
        return g_cross_door_refr &&
               RequestEngineRouteTo(g_cross_door_refr, g_cross_door_form,
                                    g_cross_door_pos, kCrossDoorReach * 0.5f);
    if (OnLegs()) {
        // A leg's point on a straight line has a guessed height; the engine
        // needs it on the ground. The leg is in the loaded cells by now.
        float z;
        game::Vec3& g = g_legs[g_leg];
        if (navmesh::GroundZ(g.x, g.y, g.z, &z)) g.z = z;
        return RequestEngineRouteTo(nullptr, 0, g, kLegArrive * 0.5f);
    }
    // A model off its origin: the engine is asked for the way to the model,
    // not to the reference (it would route to the origin).
    if (g_target_refr && TargetOffModel())
        return RequestEngineRouteTo(nullptr, 0, g_target_pos, kArriveDist);
    return RequestEngineRouteTo(g_target_refr, g_target_form, g_target_pos, kArriveDist);
}

// The place the target is in: from its cell when that is loaded, else from
// the world-door table (a quest target in a place nobody has loaded).
uint32_t g_target_space_hint = 0;   // the place given with the target (StartTo)

uint32_t TargetSpace()
{
    uint32_t s = g_target_refr ? game::RefSpaceId(g_target_refr) : 0;
    if (!s && g_target_form) s = worlddoors::RefSpace(g_target_form);
    if (!s) s = g_target_space_hint;
    return s;
}

// Is the target in the player's coordinate frame?
// Two points of one worldspace can still be apart: a roof or a ledge reached
// only through the building under it is a part of the walk graph of its own.
bool DifferentAreas(const game::Vec3& a, const game::Vec3& b)
{
    uint32_t ps = game::PlayerSpaceId();
    if (!ps || game::PlayerIsInInterior()) return false;
    int x = roadnet::Area(ps, a), y = roadnet::Area(ps, b);
    return x >= 0 && y >= 0 && x != y;
}

// Another part of this place counts only when a sensible chain of doors leads
// there (worlddoors caps it); a patch the graph cut off by mistake has none,
// and the target is then simply walked to. Asked once per target and part.
bool DoorChainHere()
{
    static uint32_t s_space = 0, s_form = 0;
    static int s_from = -2, s_to = -2;
    static float s_tx = 0, s_ty = 0;
    static bool s_answer = false;
    uint32_t ps = game::PlayerSpaceId();
    auto pp = game::GetPlayerPosition();
    int from = roadnet::Area(ps, pp), to = roadnet::Area(ps, g_target_pos);
    if (ps == s_space && g_target_form == s_form && from == s_from && to == s_to &&
        g_target_pos.x == s_tx && g_target_pos.y == s_ty)
        return s_answer;
    s_space = ps; s_form = g_target_form; s_from = from; s_to = to;
    s_tx = g_target_pos.x; s_ty = g_target_pos.y;
    worlddoors::Hop hop;
    worlddoors::AreaFn areaFn = [](uint32_t space, const game::Vec3& p) { return roadnet::Area(space, p); };
    s_answer = worlddoors::Loaded() &&
               worlddoors::NextDoor(ps, pp, ps, g_target_pos, &hop, &g_table_missing, &areaFn);
    if (!s_answer)
        F3A_INFO("autowalk: '%s' is on another part of this place, but no sensible chain of "
                 "doors leads there - walking to it", g_target_name.c_str());
    return s_answer;
}

bool TargetHere()
{
    bool here = false;
    if (g_target_refr && game::TargetSharesPlayerSpace(g_target_refr)) {
        here = true;
    } else {
        uint32_t ps = game::PlayerSpaceId();
        uint32_t ts = TargetSpace();
        here = ps != 0 && ts != 0 && ps == ts;
    }
    if (here && DifferentAreas(game::GetPlayerPosition(), g_target_pos) && DoorChainHere()) {
        static uint32_t s_logged_for = 0;
        if (s_logged_for != g_target_form) {
            s_logged_for = g_target_form;
            F3A_INFO("autowalk: '%s' is in this place but on a part of it reached only "
                     "through doors", g_target_name.c_str());
        }
        return false;
    }
    return here;
}

// The target is in this place, but on a part of it reached only through
// doors. The game's own route must not be asked then: it runs through the
// invisible walls that cut the part off (the Galaxy News Radio plaza's rubble
// ramp, box 0007711C) and says it reaches the target - the walk went to the
// wall and stuck there (2026-12-06).
bool SplitFromTarget()
{
    uint32_t ps = game::PlayerSpaceId();
    if (!ps || game::PlayerIsInInterior()) return false;
    bool here = g_target_refr ? game::TargetSharesPlayerSpace(g_target_refr)
                              : ps == TargetSpace();
    return here && DifferentAreas(game::GetPlayerPosition(), g_target_pos) && DoorChainHere();
}

// The target is a load door and the walk came in from its far side, through
// another entrance of the place it leads to (the Dupont Circle metro gate,
// with the walk come into the station through the car tunnel): the walk is
// done - going out through it only to stand in front of it would lead back in.
bool ThroughTargetDoor()
{
    if (g_far_door || g_precise || !g_target_form) return false;
    const uint32_t to = worlddoors::DoorLeadsTo(g_target_form);
    return to != 0 && to == game::PlayerSpaceId();
}

worlddoors::AreaFn MakeAreaFn()
{
    return [](uint32_t space, const game::Vec3& p) { return roadnet::Area(space, p); };
}

// Cut a walk to a far goal in this worldspace into legs: along the walk graph
// (the whole navmesh offline, roads preferred; roadnet::Route), else
// straight there in pieces the engine can route. Nothing for a near goal,
// and nothing indoors.
void PlanLegs(const game::Vec3& goal)
{
    g_legs.clear();
    g_leg = 0;
    g_legs_road = false;
    g_leg_skips = 0;
    if (game::PlayerIsInInterior()) return;
    auto pp = game::GetPlayerPosition();
    float dx = goal.x - pp.x, dy = goal.y - pp.y;
    float d = std::sqrt(dx * dx + dy * dy);
    if (!(d > kLongWalk)) return;
    std::vector<game::Vec3> road;
    float share = 0.0f;
    bool graph = roadnet::Route(game::PlayerSpaceId(), pp, goal, &road, nullptr, &share);
    if (graph) {
        g_legs = std::move(road);
        g_legs_road = share >= 0.5f;          // "drogami" only when it mostly is
    } else {
        int n = (int)std::ceil(d / kLegMax);
        for (int i = 1; i < n; ++i) {
            float t = (float)i / (float)n;
            g_legs.push_back({ pp.x + dx * t, pp.y + dy * t, pp.z + (goal.z - pp.z) * t });
        }
    }
    g_legs_graph = graph;
    // A first road point the player is already standing at is no leg.
    while (OnLegs()) {
        float lx = g_legs[g_leg].x - pp.x, ly = g_legs[g_leg].y - pp.y;
        if (lx * lx + ly * ly > kLegArrive * kLegArrive || !LegLevelOk(g_legs[g_leg], pp)) break;
        ++g_leg;
    }
    F3A_INFO("autowalk: long walk of %.0f units in %u leg(s), %s", d,
             (unsigned)(g_legs.size() - g_leg + 1),
             !graph ? "straight" : g_legs_road ? "mostly along roads" : "across open ground");
}

float DistanceToRouteGoal()
{
    auto pp = game::GetPlayerPosition();
    float dx = g_route_goal.x - pp.x, dy = g_route_goal.y - pp.y;
    return std::sqrt(dx * dx + dy * dy);
}

// A route that runs through somewhere this walk has learned to avoid (a locked
// door) is no route.
//
// A reroute starts AT the locked door, so its first points always lie near it.
// When the player already stands in a door's zone, only points clearly nearer
// the door than the player count — a route going through it, not one leaving.
bool RouteHitsAvoided(const std::vector<game::Vec3>& wp)
{
    const float kZone2 = 120.0f * 120.0f;
    auto pp = game::GetPlayerPosition();
    for (const auto& a : g_avoid) {
        float pdx = pp.x - a.x, pdy = pp.y - a.y;
        float pd2 = pdx * pdx + pdy * pdy;
        for (const auto& p : wp) {
            float dx = p.x - a.x, dy = p.y - a.y;
            float d2 = dx * dx + dy * dy;
            if (d2 < kZone2 && std::fabs(p.z - a.z) < 160.0f &&
                (pd2 >= kZone2 || d2 < pd2 * 0.5f))
                return true;
        }
    }
    return false;
}

// The locked door the walk last found on its way, for the stop sentence when
// there turns out to be no way round it.
std::string g_lockdoor_name;
uint32_t    g_avoid_space = 0;            // the place g_avoid's points belong to
int         g_lockdoor_level = -1;
game::Vec3  g_lockdoor_pos{};
std::vector<uint32_t> g_lockdoor_said;    // doors already announced this walk

// Said once per door per walk, and only when there IS a way round it: with
// none, the walk goes on as before and the door is dealt with when reached.
void NoteLockedDoor(const game::WorldEntity& d)
{
    g_lockdoor_name  = d.name;
    g_lockdoor_level = d.lock_level;
    g_lockdoor_pos   = d.position;
    for (uint32_t id : g_lockdoor_said) if (id == d.form_id) return;
    g_lockdoor_said.push_back(d.form_id);
    tolk::Speak(strings::T("Omijam zamknięte drzwi: ", "Going round the locked door: ") +
                d.name + ".", tolk::Priority::Ui, false);
}

// Our own route to `to`, round every locked door it would pass (a few at
// most). A door is avoided from then on only if a route round it was found:
// one that merely stands beside the corridor would otherwise close the
// corridor off (the avoid zone is 120 units) and leave no route at all.
// False when there is no route.
bool BuildOwnPath(const game::Vec3& to, std::vector<game::Vec3>& wp)
{
    std::vector<game::Vec3> plain;           // the best route found so far
    std::vector<game::WorldEntity> passed;   // locked doors routed round
    const size_t avoidBefore = g_avoid.size();
    for (int round = 0; round < 4; ++round) {
        wp.clear();
        if (!navmesh::BuildPath(game::GetPlayerPosition(), to, wp, &g_avoid, !g_no_drops) ||
            wp.empty())
            break;
        // The avoid list steers the search, but a route that still runs
        // through a locked door is no route round it.
        if (!g_avoid.empty() && RouteHitsAvoided(wp)) break;
        plain = wp;
        game::WorldEntity d;
        if (!LockedDoorOnRoute(wp, &d)) {
            for (const auto& p : passed) {
                F3A_INFO("autowalk: our route goes round the locked door '%s' (%08X, lock %d)",
                         p.name.c_str(), (unsigned)p.form_id, p.lock_level);
                NoteLockedDoor(p);
            }
            return true;
        }
        g_avoid.push_back(d.position);
        passed.push_back(d);
    }
    // No way round the doors found on the way: forget them (the walk deals
    // with a door when it gets there) and use the best route there was.
    if (g_avoid.size() > avoidBefore) {
        F3A_INFO("autowalk: no way round %u locked door(s) on our route - keeping it",
                 (unsigned)(g_avoid.size() - avoidBefore));
        g_avoid.resize(avoidBefore);
    }
    wp = plain;
    return !wp.empty();
}

// Start a freshly adopted route at the leg the player is on now, not at its
// first point: the answer takes a moment, and turning back to where the
// player stood when asking is a step backwards. Only the route's first stretch
// is searched, so a route that doubles back past the player is not cut short.
void SnapToRoute()
{
    g_wp_index = 0;
    if (g_waypoints.size() < 2) return;
    auto pp = game::GetPlayerPosition();
    float best = 1e30f, walked = 0.0f;
    size_t bestI = 1;
    for (size_t i = 1; i < g_waypoints.size() && walked <= 800.0f; ++i) {
        const auto& a = g_waypoints[i - 1];
        const auto& b = g_waypoints[i];
        float sx = b.x - a.x, sy = b.y - a.y;
        float len2 = sx * sx + sy * sy;
        float t = len2 > 1.0f ? ((pp.x - a.x) * sx + (pp.y - a.y) * sy) / len2 : 1.0f;
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        float lx = a.x + t * sx - pp.x, ly = a.y + t * sy - pp.y;
        float d2 = lx * lx + ly * ly;
        if (d2 < best) { best = d2; bestI = i; }
        walked += std::sqrt(len2);
    }
    g_wp_index = bestI;
}

void StopWalking(const char* reason_utf8);   // defined below

// --- Drops off a ledge --------------------------------------------------
// Our own route may step off a ledge onto ground below (navmesh::IsDropLeg:
// the point on the ledge, then the landing). Before it is walked the game is
// asked whether a wall stands there - the mesh cannot tell a ledge from a
// floor's edge at a wall with lower ground outside - and a walled one is
// banned and the route worked out again. Reaching the ledge says so.
float g_drops_checked = 0.0f;   // the drop legs of the route last asked about (a sum of their points)
float g_drops_asked   = 0.0f;   // ...of the route asked about now, 0 = no question out
std::vector<std::pair<game::Vec3, game::Vec3>> g_drops_asked_legs;
size_t g_drop_said = (size_t)-1;   // the landing waypoint the ledge was noted for
// A drop being watched: said once the player is really on the way down,
// banned if they are not (DropNotTaken).
game::Vec3 g_drop_watch_ledge{};
float  g_drop_watch_top = 0.0f, g_drop_watch_h = 0.0f;
DWORD  g_drop_watch_until = 0;     // 0 = none
bool   DropNotTaken(const char* why);   // below TickDrops

bool OwnRoute() { return g_have_path && !g_route_engine; }
// Stalled on the game's route: its answers are not taken for a while, while
// ours (from where the player stands) is walked. Its route out of the fenced
// enclosure by Springvale led into the fence every time, and each new answer
// replaced ours again (2026-11-06).
DWORD g_engine_distrust_until = 0;

std::vector<std::pair<game::Vec3, game::Vec3>> DropLegs(const std::vector<game::Vec3>& wp)
{
    std::vector<std::pair<game::Vec3, game::Vec3>> out;
    for (size_t i = 1; i < wp.size(); ++i)
        if (navmesh::IsDropLeg(wp[i - 1], wp[i])) out.push_back({ wp[i - 1], wp[i] });
    return out;
}

float DropsSignature(const std::vector<std::pair<game::Vec3, game::Vec3>>& legs)
{
    float s = 0.0f;
    for (const auto& l : legs) s += l.first.x * 0.37f + l.first.y * 0.61f + l.first.z + 1.0f;
    return s;
}

float RouteLength2D(const std::vector<game::Vec3>& wp)
{
    float len = 0.0f;
    for (size_t i = 1; i < wp.size(); ++i) {
        float dx = wp[i].x - wp[i - 1].x, dy = wp[i].y - wp[i - 1].y;
        len += std::sqrt(dx * dx + dy * dy);
    }
    return len;
}

// Take the game's route once it is ready.
// Does the route pass an armed mine this walk knows of - within 140 units of
// one, on its level? A frag mine goes off 3 s after anyone comes within 100
// (Fallout3.esm). The mine the walk goes to does not count.
bool RoutePassesMine(const std::vector<game::Vec3>& wp)
{
    if (g_mine_avoid.empty() || wp.empty() || g_mine_space != game::PlayerSpaceId()) return false;
    game::Vec3 prev = game::GetPlayerPosition();
    for (const auto& p : wp) {
        for (const auto& m : g_mine_avoid) {
            if (g_target_mine && std::fabs(m.x - g_target_pos.x) < 16.0f &&
                std::fabs(m.y - g_target_pos.y) < 16.0f)
                continue;
            if (std::fabs(m.z - p.z) < 250.0f && SegDist2D(m, prev, p) < 140.0f) return true;
        }
        prev = p;
    }
    return false;
}

void AdoptEngineRoute()
{
    int st = mover::EnginePathState();
    if (st != 2 && st != 3) return;
    std::vector<game::Vec3> wp;
    mover::TakeEnginePath(&wp);
    g_engine_wait = 0.0f;                // answered, one way or the other
    if (st == 3 || wp.empty()) {
        g_engine_said_none = true;
        F3A_INFO("autowalk: no engine route - %s (%u waypoint(s))",
                 g_have_path ? "walking our own" : "none of ours either",
                 (unsigned)g_waypoints.size());
        return;
    }
    if (RouteHitsAvoided(wp)) {
        F3A_INFO("autowalk: engine route goes through an avoided door or mine - ignored");
        return;
    }
    {
        // Where it leads, for the log: a route into a fence reads as one.
        char pts[256] = {};
        size_t used = 0;
        for (size_t i = 0; i < wp.size() && i < 6 && used + 32 < sizeof(pts); ++i)
            used += std::snprintf(pts + used, sizeof(pts) - used, "%s(%.0f,%.0f,%.0f)",
                                  i ? " " : "", wp[i].x, wp[i].y, wp[i].z);
        F3A_INFO("autowalk: engine route points: %s%s", pts, wp.size() > 6 ? " ..." : "");
    }
    if (g_engine_distrust_until && (LONG)(GetTickCount() - g_engine_distrust_until) < 0 && OwnRoute()) {
        F3A_INFO("autowalk: engine route ignored - the walk stalled on its last one; walking ours");
        return;
    }
    // Mines are NOT routed round: the game's route was thrown out for one
    // and ours, round the mine's triangles (out on the wasteland they are
    // hundreds of units across), took a friend into a pocket of a ruin off
    // the walkable mesh, from where neither found a way (2026-11-03). The
    // walk stops in front of a mine instead (MineCheck) - End disarms it.
    if (RoutePassesMine(wp))
        F3A_INFO("autowalk: the engine's route passes an armed mine - the walk will stop there");
    // The engine never steps off a ledge. Where our own route does, and is
    // MUCH the shorter for it, ours is walked. "Much": a ledge is only probed
    // for a wall, and in Megaton's walkways a 268-unit drop that passed the
    // probe could not be taken - the walk left the game's whole route (5712
    // units) for one 18% shorter and wedged the player at the edge
    // (2026-11-01). Half as long again, and 800 units, at least.
    if (OwnRoute() && !DropLegs(g_waypoints).empty() &&
        RouteLength2D(g_waypoints) * 1.5f < RouteLength2D(wp) &&
        RouteLength2D(g_waypoints) + 800.0f < RouteLength2D(wp)) {
        F3A_INFO("autowalk: engine route ignored - ours drops off a ledge and is %.0f units "
                 "shorter (%.0f against %.0f)", RouteLength2D(wp) - RouteLength2D(g_waypoints),
                 RouteLength2D(g_waypoints), RouteLength2D(wp));
        return;
    }
    if (!g_cross) {
        // The engine routes the player through locked doors as if they
        // opened. Look before walking: if our own mesh has a way round the
        // door, that is walked instead and the door stays avoided (the
        // engine's later answers through it are then ignored above). With no
        // way round, the engine's route is walked as before, and the door is
        // dealt with when the walk gets there (TryOpenBlockingDoor).
        game::WorldEntity door;
        if (LockedDoorOnRoute(wp, &door)) {
            g_avoid.push_back(door.position);
            std::vector<game::Vec3> own;
            if (BuildOwnPath(LegGoal(), own)) {
                F3A_INFO("autowalk: the engine's route runs through the locked door '%s' "
                         "(%08X, lock %d) - walking our own route round it",
                         door.name.c_str(), (unsigned)door.form_id, door.lock_level);
                NoteLockedDoor(door);
                g_waypoints = std::move(own);
                g_wp_index = 0;
                g_have_path = true;
                g_route_engine = false;
                g_route_partial = false;
                SnapToRoute();
                g_last_probe_dist = ProgressDistance();
                return;
            }
            g_avoid.pop_back();
            F3A_INFO("autowalk: the engine's route runs through the locked door '%s' "
                     "(%08X, lock %d) and there is no way round - walking it anyway",
                     door.name.c_str(), (unsigned)door.form_id, door.lock_level);
        }
    }
    // Partial: it ends well short of where it was asked to go. The engine
    // routes only as far as the navmesh it has loaded; the next leg is asked
    // for when this one is walked (see Tick).
    const auto& end = wp.back();
    float rx = end.x - g_route_goal.x, ry = end.y - g_route_goal.y;
    float residual = std::sqrt(rx * rx + ry * ry);
    // Ending under (or over) its goal, a floor away, is not reaching it.
    bool partial = residual > kPartialResidual || std::fabs(end.z - g_route_goal.z) > kFloorDelta;
    // Short of the goal, while our own mesh reaches it: ours is walked, now.
    // The game paths the player as if every closed door inside were a wall
    // (an interior's sliding doors have no door portals), so from a closed
    // room in the vault its route led into the room's corner nearest the
    // target - and the walk stalled there, against a chair, until the stall
    // count gave up ("I can't get there on foot", Escape!, 2026-10-29/30).
    // Our route goes through the door, which the walk opens.
    if (partial) {
        std::vector<game::Vec3> own;
        if (BuildOwnPath(g_route_goal, own) && own.size() >= 2) {
            const auto& oe = own.back();
            const float ox = oe.x - g_route_goal.x, oy = oe.y - g_route_goal.y;
            if (std::sqrt(ox * ox + oy * oy) <= kPartialResidual &&
                std::fabs(oe.z - g_route_goal.z) <= kFloorDelta) {
                F3A_INFO("autowalk: the engine's route ends %.0f units short (%u waypoint(s)); "
                         "our mesh reaches the goal - walking ours, %u waypoint(s)",
                         residual, (unsigned)wp.size(), (unsigned)own.size());
                g_waypoints = std::move(own);
                g_wp_index = 0;
                g_have_path = true;
                g_route_engine = false;
                g_route_partial = false;
                SnapToRoute();
                g_last_probe_dist = ProgressDistance();
                return;
            }
        }
    }
    F3A_INFO("autowalk: engine route adopted, %u waypoint(s)%s (ours had %u)",
             (unsigned)wp.size(), partial ? ", PARTIAL" : "", (unsigned)g_waypoints.size());
    if (partial) F3A_INFO("autowalk: it ends %.0f units short of its goal", residual);
    // The engine's route is pulled taut: its corners lie on the navmesh's
    // edge, against the wall it turns round, and its legs run along walls.
    // Where our own route goes the same way, that is walked (it keeps off
    // the walls the whole way); else the engine's corners come off a little.
    std::vector<game::Vec3> traced;
    if (navmesh::RetraceWithMargin(wp, traced, kCornerClearance) && !RouteHitsAvoided(traced)) {
        F3A_INFO("autowalk: the engine's route retraced off the walls (%u -> %u waypoint(s))",
                 (unsigned)wp.size(), (unsigned)traced.size());
        wp = std::move(traced);
    } else if (int moved = navmesh::InsetCorners(wp, kCornerClearance)) {
        F3A_INFO("autowalk: %d corner(s) moved off the walls", moved);
    }
    g_waypoints     = std::move(wp);
    g_have_path     = true;
    g_route_engine  = true;
    g_route_partial = partial;
    g_leg_start_dist = DistanceToRouteGoal();
    SnapToRoute();
    g_last_probe_dist = ProgressDistance();
}

// Before walking a route of the engine's, the player waits for it: drop what
// was being followed and ask. Used for the door in cross mode, where our own
// navmesh route (to the target) means nothing.
void RouteToDoor()
{
    g_waypoints.clear();
    g_wp_index      = 0;
    g_have_path     = false;
    g_route_engine  = false;
    g_route_partial = false;
    if (RequestEngineRoute()) g_engine_wait = kEngineWaitSecs;
}

// Work the route out again from where the player stands now, steering round
// everything in g_avoid. Says `why` (if any) so the player knows the walk has
// not simply wandered off. Returns whether a route was found.
bool RebuildPath(const char* why)
{
    g_rebuild_cooldown = kRebuildEvery;
    std::vector<game::Vec3> wp;
    bool ok = BuildOwnPath(LegGoal(), wp);
    F3A_INFO("autowalk: rebuild (%s) -> %s, %u waypoint(s), %u avoided",
             why ? why : "silent", ok ? "OK" : "no path",
             (unsigned)wp.size(), (unsigned)g_avoid.size());
    if (ok) {
        g_waypoints = std::move(wp);
        g_wp_index  = 0;
        g_have_path = true;
        g_route_engine  = false;      // ours, until the engine's answer replaces it
        g_route_partial = false;
        // Its first point is where the player stood: steering at it turned
        // the player round for a moment.
        SnapToRoute();
    }
    RequestEngineRoute();
    // Said, but not over and over: a walk wedged in rubble rebuilds its route
    // every few seconds, and hearing it each time is noise, not news.
    static DWORD s_said_at = 0;
    DWORD now = GetTickCount();
    if (why && *why && (s_said_at == 0 || now - s_said_at >= 30000)) {
        s_said_at = now;
        tolk::Speak(why, tolk::Priority::Ui, false);
    }
    return ok;
}

// The drops on our own route: asked about once (a wall there?), said when the
// ledge is reached.
void TickDrops()
{
    if (!OwnRoute()) return;
    // An answer about the route walked now.
    std::vector<char> open;
    if (g_drops_asked != 0.0f && poll::LedgeCheckAnswer(&open)) {
        const float asked = g_drops_asked;
        g_drops_asked = 0.0f;
        g_drops_checked = asked;
        int walled = 0;
        for (size_t k = 0; k < open.size() && k < g_drops_asked_legs.size(); ++k) {
            if (open[k]) continue;
            const auto& l = g_drops_asked_legs[k];
            navmesh::BanDrop(l.first);
            ++walled;
            F3A_INFO("autowalk: a wall stands at the ledge (%.0f,%.0f,%.0f) - no drop there",
                     l.first.x, l.first.y, l.first.z);
        }
        if (walled) {
            RebuildPath(strings::T("Przeliczam trasę.", "Recalculating the route."));
            return;
        }
    }
    const auto legs = DropLegs(g_waypoints);
    if (legs.empty()) return;
    const float sig = DropsSignature(legs);
    if (sig != g_drops_checked && g_drops_asked == 0.0f) {
        g_drops_asked = sig;
        g_drops_asked_legs = legs;
        poll::RequestLedgeCheck(legs);
        for (const auto& l : legs)
            F3A_INFO("autowalk: the route drops %.0f units off a ledge at (%.0f,%.0f,%.0f) - "
                     "asking the game for a wall there", l.first.z - l.second.z,
                     l.first.x, l.first.y, l.first.z);
    }
    // At the ledge: the next point is the landing below. Said when the player
    // really goes down, not when the ledge is reached: "Zeskakuję" came at
    // the edge and nothing followed - the walk turned another way, or the
    // "ledge" was a 50-unit step walked down without a jump (a player's report,
    // 2026-10-31). A step under kDropSay is not said at all.
    constexpr float kDropSay = 72.0f;              // about a metre
    if (g_wp_index > 0 && g_wp_index < g_waypoints.size() && g_wp_index != g_drop_said &&
        navmesh::IsDropLeg(g_waypoints[g_wp_index - 1], g_waypoints[g_wp_index])) {
        g_drop_said = g_wp_index;
        const float h = g_waypoints[g_wp_index - 1].z - g_waypoints[g_wp_index].z;
        F3A_INFO("autowalk: at the ledge, %.0f units down", h);
        g_drop_watch_ledge = g_waypoints[g_wp_index - 1];
        g_drop_watch_top   = g_drop_watch_ledge.z;
        g_drop_watch_h     = h;
        g_drop_watch_until = GetTickCount() + 6000;
    }
    if (g_drop_watch_until) {
        const float z = game::GetPlayerPosition().z;
        if (z <= g_drop_watch_top - 0.6f * g_drop_watch_h) {
            F3A_INFO("autowalk: down the ledge (%.0f of %.0f units)", g_drop_watch_top - z,
                     g_drop_watch_h);
            g_drop_watch_until = 0;
            if (g_drop_watch_h >= kDropSay)
                tolk::Speak(strings::T("Zeskok w dół.", "Dropping down."), tolk::Priority::Ui, false);
        } else if ((int)(GetTickCount() - g_drop_watch_until) > 0) {
            DropNotTaken("not taken in 6 s");
        }
    }
}

// The drop being watched was not taken - a rail, a rim or a wall the probe
// missed holds the player at the edge. Banned, and the way worked out again
// without it: walking on, the route had already "passed" the landing (it is
// a few dozen units out, inside the arrival radius) while the player still
// stood on top, and every new route from there went the same way.
bool DropNotTaken(const char* why)
{
    if (!g_drop_watch_until) return false;
    g_drop_watch_until = 0;
    navmesh::BanDrop(g_drop_watch_ledge);
    g_no_drops = true;
    F3A_INFO("autowalk: the ledge (%.0f,%.0f,%.0f) was %s - banned, and no more drops on "
             "this walk; a new route",
             g_drop_watch_ledge.x, g_drop_watch_ledge.y, g_drop_watch_ledge.z, why);
    if (OwnRoute()) RebuildPath(strings::T("Przeliczam trasę.", "Recalculating the route."));
    return true;
}

// On to the next leg of a long walk: the engine is asked for the way to its
// point, and our own route stands in until it answers, so the walk does not
// stop at every road point.
void BeginCurrentLeg();

void NextLeg()
{
    if (OnLegs()) ++g_leg;
    BeginCurrentLeg();
}

// Set the walk up for the leg g_leg points at (or the goal itself).
void BeginCurrentLeg()
{
    g_waypoints.clear();
    g_wp_index = 0;
    g_route_engine = false;
    g_route_partial = false;
    g_engine_said_none = false;
    // Each leg asks the engine afresh: giving up on one leg's point (inside a
    // rock) must not leave the rest of a long walk on straight lines.
    g_engine_given_up = false;
    g_route_legs = 1;
    g_stuck_count = 0;
    g_recover_timer = 0.0f;
    g_have_path = BuildOwnPath(LegGoal(), g_waypoints);
    if (g_have_path) SnapToRoute();
    RequestEngineRoute();
    g_last_probe_dist = ProgressDistance();
    g_probe_timer = 0.0f;
    g_probe_pos = game::GetPlayerPosition();
    g_probe_route_left = -1.0f;   // a new walk / leg: the route base starts afresh
    g_best_dist = 1e9f;
    g_noimprove = 0;
    F3A_INFO("autowalk: leg %u of %u%s", (unsigned)g_leg + 1, (unsigned)g_legs.size() + 1,
             OnLegs() ? "" : " - the last one, to the goal itself");
}

// The engine found no way (or only part of one), and neither did our mesh of
// the loaded cells: ask the walk graph, at any distance. The way up to
// Arefu's deck is the case in point - a ramp at the town's south edge that
// the engine does not find from the ground below the deck (the FNV mod keeps
// a hand-made "bridge" table for it); the graph knows every navmesh link.
bool g_walkgraph_tried = false;

bool TryWalkGraph()
{
    if (g_walkgraph_tried || OnLegs() || g_cross || g_precise || game::PlayerIsInInterior())
        return false;
    g_walkgraph_tried = true;
    std::vector<game::Vec3> legs;
    float share = 0.0f, length = 0.0f;
    auto pp = game::GetPlayerPosition();
    if (!roadnet::Route(game::PlayerSpaceId(), pp, g_target_pos, &legs, &length, &share, 0.0f) ||
        legs.empty())
        return false;
    g_legs = std::move(legs);
    g_leg = 0;
    g_legs_road = share >= 0.5f;
    g_legs_graph = true;
    g_leg_skips = 0;
    while (OnLegs()) {
        float lx = g_legs[g_leg].x - pp.x, ly = g_legs[g_leg].y - pp.y;
        if (lx * lx + ly * ly > kLegArrive * kLegArrive || !LegLevelOk(g_legs[g_leg], pp)) break;
        ++g_leg;
    }
    if (!OnLegs()) return false;
    F3A_INFO("autowalk: no direct way - the walk graph goes round, %.0f units in %u leg(s)",
             length, (unsigned)(g_legs.size() - g_leg + 1));
    tolk::Speak(strings::T("Nie ma prostej drogi. Idę naokoło, ", "No direct way. Going round, ") +
                strings::FormatDistance(length) + ".",
                tolk::Priority::Ui, false);
    BeginCurrentLeg();
    return true;
}

// Advance past waypoints we've already reached — or already passed: the
// player projected onto the leg being walked (previous waypoint -> this one)
// is at its end, and not far off to the side of it. The look-ahead steering
// below rounds a bend without touching its corner, so "within reach of the
// waypoint" alone would leave the route pointing back at a corner already
// behind the player (the FNV mod advances the same way).
void AdvanceWaypoints()
{
    if (!g_have_path) return;
    auto pp = game::GetPlayerPosition();
    for (int guard = 0; guard < 16 && g_wp_index < g_waypoints.size(); ++guard) {
        const auto& w = g_waypoints[g_wp_index];
        float dx = w.x - pp.x, dy = w.y - pp.y;
        const float radius = WaypointRadius();
        // At its height, too: fallen off a walkway, the player passes under
        // the route's points, and taking them as walked ended the walk
        // ("as close as I can get") instead of finding the way back up.
        if (std::fabs(w.z - pp.z) > kFloorDelta) break;
        bool reached = std::sqrt(dx * dx + dy * dy) <= radius;
        bool passed  = false;
        if (!reached && g_wp_index > 0) {
            const auto& a = g_waypoints[g_wp_index - 1];
            float sx = w.x - a.x, sy = w.y - a.y;
            float len2 = sx * sx + sy * sy;
            if (len2 > 1.0f) {
                float t = ((pp.x - a.x) * sx + (pp.y - a.y) * sy) / len2;
                float lx = a.x + t * sx - pp.x, ly = a.y + t * sy - pp.y;
                passed = t >= 0.92f && lx * lx + ly * ly <= 4.0f * radius * radius;
            }
        }
        if (!reached && !passed) break;
        ++g_wp_index;
    }
}

// The point to steer at, the FNV mod's "corridor-hugging" way: the player is
// projected onto the leg being walked and the aim is taken a little further
// along the route, so a bend is rounded smoothly instead of walking corner to
// corner — but never round a corner sharper than 60°, which would cut its
// inside into a wall. `corner` gets the real next waypoint, for braking.
// (The mover follows the same rules frame by frame - mover::SetRoute; this is
// the walk's own view of where it is heading.)
float LookAhead()                          // 1.5x the turning radius, 48 to 96
{
    const float l = 1.5f * TurnRadius();
    return l < 48.0f ? 48.0f : l > 96.0f ? 96.0f : l;
}
constexpr float kSharpCornerCos = 0.5f;    // cos 60°
// Where the route climbs or drops (ramps, stairs, Megaton's walkways with no
// rails) the corners are not cut: the player walked off a walkway there,
// fell 180 units and spent the next minute under it.
constexpr float kLookAheadTight = 12.0f;
constexpr float kRouteClimb     = 24.0f;   // height change between waypoints that counts

// Does the route rise or fall around the waypoint being walked to?
bool RouteClimbsHere()
{
    if (!g_have_path || g_wp_index >= g_waypoints.size()) return false;
    size_t lo = g_wp_index > 0 ? g_wp_index - 1 : 0;
    size_t hi = g_wp_index + 2 < g_waypoints.size() ? g_wp_index + 2 : g_waypoints.size() - 1;
    for (size_t i = lo; i < hi; ++i)
        if (std::fabs(g_waypoints[i + 1].z - g_waypoints[i].z) > kRouteClimb) return true;
    return false;
}

game::Vec3 LookAheadGoal(game::Vec3* corner)
{
    game::Vec3 goal = CurrentGoal();
    if (corner) *corner = goal;
    if (!g_have_path || g_wp_index == 0 || g_wp_index >= g_waypoints.size()) return goal;
    auto pp = game::GetPlayerPosition();
    const auto& a = g_waypoints[g_wp_index - 1];
    const auto& b = g_waypoints[g_wp_index];
    float abx = b.x - a.x, aby = b.y - a.y;
    float len2 = abx * abx + aby * aby;
    float t = len2 > 1.0f ? ((pp.x - a.x) * abx + (pp.y - a.y) * aby) / len2 : 1.0f;
    if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
    float curX = a.x + abx * t, curY = a.y + aby * t;
    size_t next = g_wp_index;
    float nx = b.x, ny = b.y;
    float remaining = RouteClimbsHere() ? kLookAheadTight : LookAhead();
    for (int guard = 0; guard < 64; ++guard) {
        float dx = nx - curX, dy = ny - curY;
        float seg = std::sqrt(dx * dx + dy * dy);
        bool last = next + 1 >= g_waypoints.size();
        if (remaining <= seg || last) {
            float f = seg > 1.0f ? remaining / seg : 1.0f;
            if (f > 1.0f) f = 1.0f;
            return { curX + dx * f, curY + dy * f, g_waypoints[next].z };
        }
        const auto& on = g_waypoints[next + 1];
        float ox = on.x - nx, oy = on.y - ny;
        float olen = std::sqrt(ox * ox + oy * oy);
        if (seg > 1.0f && olen > 1.0f && (dx * ox + dy * oy) / (seg * olen) < kSharpCornerCos)
            return g_waypoints[next];               // stop at a sharp corner
        remaining -= seg;
        curX = nx; curY = ny;
        ++next;
        nx = on.x; ny = on.y;
    }
    return goal;
}

// Steer toward the goal. FIRST person: mouse-free STRAFE — slide toward the goal
// with an 8-way W/A/S/D combo, never turning the camera (movement is camera-
// relative and rotZ = camera in first person, so the combo stays correct as we
// slide). THIRD person: the camera orbits independently of movement, so fall
// back to mouse-turn + forward. Returns |relative bearing|.
float Steer(const game::Vec3& goal, const game::Vec3* corner = nullptr);

// Sidestep an obstacle WITHOUT dropping back to key injection.
//
// The recovery used to strafe by holding A or D, and that is why the walk went
// quiet mid-step: forward motion is driven by the engine's own movement update,
// which brings the walk animation and with it the game's real footstep sounds,
// while a key-held strafe moves the player with none of that. You heard the
// footsteps stop while the distance kept changing — two different mechanisms
// taking turns. Steering to a point out to the side keeps one mechanism in
// charge of everything.
void SidestepNative(int dir, const game::Vec3& goal, bool backOut)
{
    auto pp = game::GetPlayerPosition();
    float dx = goal.x - pp.x, dy = goal.y - pp.y;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1.0f) { dx = 0.0f; dy = 1.0f; len = 1.0f; }
    dx /= len; dy /= len;
    // Perpendicular to the line to the target, plus a lead along it: forward
    // normally, BACKWARD when we are wedged and need to get out first.
    const float kSide = 220.0f;
    const float lead  = backOut ? -140.0f : 90.0f;
    game::Vec3 aside{ pp.x + (-dy * dir) * kSide + dx * lead,
                      pp.y + ( dx * dir) * kSide + dy * lead,
                      pp.z };
    Steer(aside);
}

float Steer(const game::Vec3& goal, const game::Vec3* corner)
{
    auto  pp  = game::GetPlayerPosition();
    float rel = game::ComputeBearing(pp, game::GetPlayerYaw(), goal).relative_yaw;

    // Preferred: drive the engine's movement update directly (see player_mover).
    // No keys, exact speed, and the turn slows the walk instead of skidding
    // through it. Falls through to the key-holding path when the hook isn't in
    // place or [Voice] NativeWalk is off, so walking always works somehow.
    if (config::Get().native_walk) {
        if (mover::Available()) {
            Move(false, false, false, false);      // make sure no key is stuck down
            if (corner)
                mover::SetGoalWithCorner(goal.x, goal.y, /*run*/true, corner->x, corner->y);
            else
                mover::SetGoal(goal.x, goal.y, /*run*/true);
            return std::fabs(rel);
        }
        WarnNoMover();      // say so, and steer nowhere rather than press keys
        return std::fabs(rel);
    }
    mover::Clear();

    if (game::IsThirdPerson()) {
        TurnMouse(rel);
        Forward(true);
        return std::fabs(rel);
    }

    // Decompose the bearing into an 8-way key combo (no turning).
    float a = std::fabs(rel);
    bool w = a < 67.5f;                    // goal ahead-ish
    bool s = a > 112.5f;                   // goal behind-ish
    bool right = rel >  22.5f && rel <  157.5f;
    bool left  = rel < -22.5f && rel > -157.5f;
    Move(w, left, s, right);
    return a;
}

// Starting a walk drops any aim lock: both steer the player's heading, and an
// aim that keeps yanking the view back at a target is not something you can
// walk away from.
void DropAimLock() { poll::StopAimTrack(); }

// On arrival, turn the view onto the target, as the FNV mod does: the middle
// of its body, measured from the camera, held for a moment so the engine's
// own view update does not undo it. The crosshair is then on it for E.
constexpr int kLookAtFrames = 30;

void LookAtTarget()
{
    if (!g_target_refr || !g_target_form) return;
    game::Vec3 at{};
    if (!game::GetRefPosition(g_target_refr, g_target_form, &at)) return;   // gone
    game::Vec3 body{};
    if (game::GetAimPointFor(g_target_refr, &body, nullptr)) at = body;
    poll::RequestAimTrack(g_target_refr, g_target_form, at, 0.0f, kLookAtFrames);
}

void StopWalking(const char* reason_utf8);   // defined below

// DLC travel points (worlddoors::Hop::travel): what one is, as in "Prowadzę
// do ...", and what to do there.
const char* TravelWhat(int kind)
{
    switch (kind) {
    case 1:  return strings::T("drezyny", "the handcart");
    case 2:  return strings::T("koi na łodzi", "the bunk on the boat");
    case 3:  return strings::T("konsoli metra", "the metro console");
    default: return strings::T("przejazdu", "the transport");
    }
}

std::string TravelHowTo(int kind, const std::string& to)
{
    switch (kind) {
    case 1:
        return strings::T("Jesteś przy drezynie. Aktywuj ją, żeby pojechać w stronę: ",
                          "You're at the handcart. Activate it to ride towards: ") + to +
               strings::T(". Za pierwszym razem jedzie się z Wernherem.",
                          ". The first ride is with Wernher.");
    case 2:
        return strings::T("Jesteś przy koi na łodzi Księżna. Aktywuj ją, żeby popłynąć w stronę: ",
                          "You're at the bunk on the Duchess Gambit. Activate it to sail towards: ") + to +
               strings::T(". Na pierwszy rejs potrzebny jest bilet od Tobara.",
                          ". The first trip needs a ticket from Tobar.");
    case 3:
        return strings::T("Jesteś przy konsoli metra. Aktywuj ją, żeby pojechać w stronę: ",
                          "You're at the metro console. Activate it to ride towards: ") + to + ".";
    default:
        return strings::T("Jesteś przy przejeździe w stronę: ", "You're at the transport towards: ") +
               to + strings::T(". Aktywuj go.", ". Activate it.");
    }
}

// Walk to a door the world-door table named but that is not loaded yet: the
// door becomes the walk's goal for now (with legs along the roads), and the
// real target waits in g_final_*.
void BeginFarDoorWalk(const worlddoors::Hop& hop)
{
    g_final_pos  = g_target_pos;
    g_final_name = g_target_name;
    g_final_refr = g_target_refr;
    g_final_form = g_target_form;
    g_final_space = g_target_space_hint;
    g_target_space_hint = 0;            // the door is found by its own id
    g_far_door      = true;
    g_far_door_form = hop.door;
    g_far_door_name = hop.to_name;
    g_far_travel    = hop.travel;
    g_far_door_pos  = hop.pos;
    g_walkgraph_tried = false;
    g_hop_limit = (std::max)(g_hop_limit, g_hop_count + hop.doors + 6);
    g_cross = false;
    g_cross_engine = false;
    g_cross_door_refr = nullptr;
    g_target_pos  = hop.pos;
    g_target_refr = nullptr;
    g_target_form = 0;
    g_waypoints.clear();
    g_wp_index = 0;
    g_route_engine = false;
    g_route_partial = false;
    g_engine_given_up = false;
    g_engine_said_none = false;
    g_route_legs = 1;
    g_stuck_count = 0;
    g_recover_timer = 0.0f;
    g_close_timer = 0.0f;
    g_best_dist = 1e9f;
    g_noimprove = 0;
    PlanLegs(hop.pos);
    g_have_path = BuildOwnPath(LegGoal(), g_waypoints);
    if (g_have_path) SnapToRoute();
    g_last_probe_dist = ProgressDistance();
    g_probe_timer = 0.0f;
    g_probe_pos = game::GetPlayerPosition();
    g_probe_route_left = -1.0f;   // a new walk / leg: the route base starts afresh
    if (RequestEngineRoute()) g_engine_wait = kEngineWaitSecs;
    float d = DistanceToTarget();
    F3A_INFO("autowalk: the way to '%s' leads through door %08X to '%s', %.0f units "
             "away (%d door(s) in all)", g_final_name.c_str(), (unsigned)hop.door,
             hop.to_name.c_str(), d, hop.doors);
    std::string say = hop.travel
        ? strings::T("Prowadzę do ", "Leading you to ") + std::string(TravelWhat(hop.travel)) +
              strings::T(" w stronę: ", " towards: ") + hop.to_name
        : strings::T("Prowadzę do wejścia: ", "Leading you to the entrance: ") +
              (hop.to_name.empty() ? std::string(strings::T("przejście", "a doorway")) : hop.to_name);
    say += ", " + strings::FormatDistance(d) +
           (g_legs_road ? strings::T(", drogami.", ", by road.") : ".");
    tolk::Speak(say, tolk::Priority::Background, false);
}

bool CrossByTable();   // defined below

// At the far door (its place is loaded now): find it, put the real target
// back, and cross the ordinary way.
void ReachedFarDoor()
{
    if (g_far_travel) {
        // A DLC travel point: the game moves the player when it is activated
        // (and asks first), so the walk ends here, facing it. The real target
        // is put back (StopWalking): the next walk goes on from the far side.
        F3A_INFO("autowalk: at travel point %08X (kind %d) to '%s'", (unsigned)g_far_door_form,
                 g_far_travel, g_far_door_name.c_str());
        std::string say = TravelHowTo(g_far_travel, g_far_door_name);
        game::Vec3 at = g_far_door_pos;
        g_far_travel = 0;
        StopWalking(say.c_str());
        poll::RequestAimTrack(nullptr, 0, at, 0.0f, kLookAtFrames);
        return;
    }
    auto ents = game::ScanNearby(1500, 400, /*actors_only*/false, false);
    const game::WorldEntity* door = nullptr;
    for (const auto& e : ents)
        if (e.kind == game::WorldEntity::Kind::Door && e.form_id == g_far_door_form && e.refr) {
            door = &e;
            break;
        }
    g_target_pos  = g_final_pos;
    g_target_name = g_final_name;
    g_target_refr = g_final_refr;
    g_target_form = g_final_form;
    g_target_space_hint = g_final_space;
    g_far_door = false;
    g_walkgraph_tried = false;
    g_legs.clear();
    g_leg = 0;
    g_engine_given_up = false;      // the door and what lies beyond: engine first again
    g_route_legs = 0;
    if (!door) {
        // Switched off by a quest, most likely: ask the table again without
        // it — the next way in may be a short walk away (Megaton's gate,
        // 1700 units past its quest hatch).
        F3A_INFO("autowalk: at the far door's place, but door %08X is not here - "
                 "asking the door table for another", (unsigned)g_far_door_form);
        if (g_table_missing.size() < 16) g_table_missing.push_back(g_far_door_form);
        g_cross = true;
        g_cross_from_cell = game::GetPlayerCell();
        g_cross_door_refr = nullptr;
        if (g_table_missing.size() <= 4 && CrossByTable()) {
            tolk::Speak(strings::T("Tego wejścia tu nie ma. Szukam innego.",
                                   "That entrance isn't here. Looking for another."),
                        tolk::Priority::Ui, false);
            return;
        }
        g_cross = false;
        std::string say = strings::T("Nie znajduję wejścia: ", "Can't find the entrance: ") +
                          g_far_door_name + ".";
        StopWalking(say.c_str());
        return;
    }
    g_cross = true;
    g_cross_from_cell = game::GetPlayerCell();
    g_cross_door_refr = door->refr;
    g_cross_door_form = door->form_id;
    g_cross_door_pos  = door->position;
    g_cross_door_name = door->name;
    if (g_cross_used_doors.size() < 32) g_cross_used_doors.push_back(door->form_id);
    g_cross_stuck = 0;
    g_probe_timer = 0.0f;
    g_best_dist = 1e9f;
    g_noimprove = 0;
    auto pp = game::GetPlayerPosition();
    float dx = door->position.x - pp.x, dy = door->position.y - pp.y;
    g_last_probe_dist = std::sqrt(dx * dx + dy * dy);
    F3A_INFO("autowalk: at the far door '%s' - crossing", door->name.c_str());
    RouteToDoor();
}

// The walk is over at the target: say so and face it. On the way to a far
// door, "arriving" is reaching that door: it is crossed, the walk goes on.
void UnblockAtSwitch();   // defined below
float Dist2D(const game::Vec3& a, const game::Vec3& b);   // defined below

void Arrive(const char* say)
{
    if (g_ub.phase == 1) {                                 // the walk to the switch is over
        if (Dist2D(game::GetPlayerPosition(), g_ub.open_pos) <= kSwitchReach) {
            UnblockAtSwitch();
            return;
        }
        // Ended out of E's reach (a floor below it, say): not "press E" there.
        F3A_INFO("autowalk: the walk to the switch '%s' ended %.0f units from it - letting it go",
                 g_ub.open_name.c_str(), Dist2D(game::GetPlayerPosition(), g_ub.open_pos));
        g_ub = {};
    }
    if (g_far_door) { ReachedFarDoor(); return; }
    StopWalking(say);
    LookAtTarget();
}

// Standing on a trigger-box spot: say so, and turn to whoever the game wants
// faced (the photographer). Held like the arrival look, so the engine's own
// view update does not turn the player away again.
void ArriveOnSpot()
{
    uint32_t face = g_face_form;
    std::string say = g_precise_say;
    StopWalking(say.c_str());
    if (!face) return;
    auto ents = game::ScanNearby(2000, 64, /*actors_only*/true, false);
    for (const auto& e : ents) {
        if (e.form_id != face || !e.refr) continue;
        game::Vec3 at = e.position;
        game::Vec3 body{};
        if (game::GetAimPointFor(e.refr, &body, nullptr)) at = body;
        poll::RequestAimTrack(e.refr, e.form_id, at, 0.0f, kLookAtFrames);
        return;
    }
    F3A_INFO("autowalk: on the spot, but %08X is nowhere near to face", (unsigned)face);
}

// The last stretch onto a spot: straight at it, stopping ON it (the mover
// eases in frame by frame; this module only looks every 80 ms).
void SteerOntoSpot()
{
    if (config::Get().native_walk && mover::Available()) {
        Move(false, false, false, false);
        mover::SetGoalPrecise(g_target_pos.x, g_target_pos.y, kSpotRadius);
        return;
    }
    Steer(g_target_pos);
}

// Steer along the route: at the look-ahead point, braking for the real corner.
// With the mover, the stretch of route ahead is handed to it and it works the
// point out itself every frame: this module looks only every 80 ms, and at a
// run a point a few steps ahead was passed in between.
float SteerRoute()
{
    game::Vec3 corner{};
    game::Vec3 goal = LookAheadGoal(&corner);
    if (config::Get().native_walk && mover::Available() && g_have_path &&
        g_wp_index > 0 && g_wp_index < g_waypoints.size()) {
        Move(false, false, false, false);          // make sure no key is stuck down
        const size_t from = g_wp_index - 1;
        const size_t left = g_waypoints.size() - from;
        const size_t n = left < mover::kRouteMax ? left : mover::kRouteMax;
        mover::SetRoute(&g_waypoints[from], n);
        auto pp = game::GetPlayerPosition();
        return std::fabs(game::ComputeBearing(pp, game::GetPlayerYaw(), goal).relative_yaw);
    }
    return Steer(goal, &corner);
}

// The player's own movement keys stop a walk, as in the New Vegas mod: someone
// who suddenly has to stop presses forward or back, not the walk key - and
// before, those did nothing at all, the hook having taken the movement. Only a
// press that began after the walk did counts (a key still down from walking
// there oneself must not end it at once), and only while the walk presses no
// keys of its own ([Voice] NativeWalk = 1): ours and the player's read alike.
bool g_move_key_released[4] = {};

bool PlayerMoveKeyPressed()
{
    if (!config::Get().native_walk) return false;
    // The keys are read from Windows (GetAsyncKeyState), which sees them
    // whatever window has the keyboard: a W typed into a chat beside the game
    // stopped the walk. Only while the game's window is in front.
    DWORD pid = 0;
    if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &pid);
    const bool ours = pid == GetCurrentProcessId();
    bool pressed = false;
    for (uint32_t c = 0; c < 4; ++c) {           // forward, back, left, right
        if (!ours || !game::IsControlKeyHeld(c)) g_move_key_released[c] = true;
        else if (g_move_key_released[c]) {
            pressed = true;
            // Which one, for the log: a walk that "stops by itself" is either
            // a key or a fault, and only this line tells them apart.
            F3A_INFO("autowalk: movement control %u pressed - the walk stops", c);
        }
    }
    return pressed;
}

void StopWalking(const char* reason_utf8)
{
    for (bool& r : g_move_key_released) r = false;   // the next walk re-arms
    if (g_state == State::Idle) return;
    {
        // Logged because "it walked past the target and kept going" cannot be
        // diagnosed from the outside: we need to see whether arrival was
        // detected at all, and from how far out.
        float d  = DistanceToTarget();
        float dz = g_target_pos.z - game::GetPlayerPosition().z;
        F3A_INFO("autowalk stop: %s | dist=%.0f dz=%.0f path=%d wp=%u/%u",
                 reason_utf8 ? reason_utf8 : "(cicho)", d, dz,
                 g_have_path ? 1 : 0, (unsigned)g_wp_index,
                 (unsigned)g_waypoints.size());
    }
    // Measured, not assumed, and measured BEFORE we stop anything: the first
    // version of this line read mover::Active() after mover::Clear() had
    // already cleared it, so it reported 0 every single time and told us
    // nothing about the state we were trying to diagnose.
    F3A_INFO("autowalk stop state (before stopping): keys_allowed=%d W_down=%d "
             "mover_active=%d",
             (int)KeysAllowed(),
             (GetAsyncKeyState('W') & 0x8000) ? 1 : 0,
             (int)mover::Active());
    mover::Clear();       // stop driving the engine's mover
    mover::CancelEnginePath();
    ReleaseKeysHard();    // and let go of every movement key, edge or no edge
    g_jump_timer    = 0.0f;
    g_close_timer   = 0.0f;
    g_recover_timer = 0.0f;
    g_recover_tries = 0;
    g_stuck_count   = 0;
    g_door_hold     = 0.0f;
    g_best_dist = 1e9f;
    g_noimprove = 0;
    g_cross         = false;
    g_cross_wait    = 0.0f;
    g_cross_door_refr = nullptr;
    g_cross_used_doors.clear();   // a new walk gets a clean map of the building
    g_table_missing.clear();
    g_engine_wait    = 0.0f;
    g_route_engine   = false;
    g_route_partial  = false;
    g_cross_engine   = false;
    g_legs.clear();
    g_leg = 0;
    if (g_far_door) {
        // Stopped on the way to a far door: what was being walked to is the
        // real target (Alt+Home and the next walk ask for it).
        g_far_door    = false;
        g_target_pos  = g_final_pos;
        g_target_name = g_final_name;
        g_target_refr = g_final_refr;
        g_target_form = g_final_form;
        g_target_space_hint = g_final_space;
    }
    g_state = State::Idle;
    if (reason_utf8 && *reason_utf8)
        tolk::Speak(reason_utf8, tolk::Priority::System, true);
}


// --- The unblocking ------------------------------------------------------------
float Dist2D(const game::Vec3& a, const game::Vec3& b)
{
    const float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

bool UseKeyDown()
{
    const uint8_t sc = game::GetUseKeyScancode();
    UINT vk = sc ? MapVirtualKeyA(sc, MAPVK_VSC_TO_VK) : 0;
    if (!vk) vk = 'E';
    // Held now, or pressed and let go since the last look (a quick tap falls
    // between two 80 ms looks). The first look when the wait starts takes an
    // old press away (see use_was_down).
    return (GetAsyncKeyState((int)vk) & 0x8001) != 0;
}

bool UbDone(uint32_t form)
{
    for (uint32_t f : g_ub_done) if (f == form) return true;
    return false;
}

// A switched reference that may be what is in the way: a shut door the hand
// does not open (only its switch does, it has no name to be used by, or the
// hand already tried it), or a fixture at the player's height (the desk).
// Not one dealt with on this walk, nor the one being dealt with.
bool CouldBlock(const game::SwitchedRef& s, bool doorsOnly)
{
    if (UbDone(s.form_id) || (g_ub.phase != 0 && s.form_id == g_ub.block_form)) return false;
    if (s.is_door) {
        if (s.open_state == 1 || game::IsLoadDoor(s.refr)) return false;
        return s.parent_only || s.name.empty() || s.form_id == g_last_door;
    }
    if (doorsOnly) return false;
    // The desk's origin is ~150 units above the office floor.
    return std::fabs(s.position.z - game::GetPlayerPosition().z) <= 200.0f;
}

// Where the walk is stuck: a switched reference by the player, on the side
// the walk is heading for.
bool SwitchedBlockerHere(game::SwitchedRef* out)
{
    const auto pp = game::GetPlayerPosition();
    const game::Vec3 goal = g_cross && g_cross_door_refr ? g_cross_door_pos : CurrentGoal();
    for (auto& s : game::FindSwitchedRefs(pp, 260.0f, 16)) {
        if (!CouldBlock(s, false)) continue;
        if (Dist2D(s.position, pp) > 120.0f) {
            // Further off, it has to be ahead, not behind.
            const float hx = goal.x - pp.x, hy = goal.y - pp.y;
            const float sx = s.position.x - pp.x, sy = s.position.y - pp.y;
            if (hx * sx + hy * sy < 0.0f) continue;
        }
        *out = std::move(s);
        return true;
    }
    return false;
}

// A shut switched door on the route ahead (its first 3000 units), seen before
// the walk runs into it. Doors only: a fixture beside a route is not in its way.
bool SwitchedDoorOnRoute(const std::vector<game::Vec3>& wp, size_t from, game::SwitchedRef* out)
{
    if (from >= wp.size()) return false;
    const auto pp = game::GetPlayerPosition();
    std::vector<game::Vec3> pts{ pp };
    float len = 0.0f, reach = 0.0f;
    for (size_t i = from; i < wp.size() && len < 3000.0f; ++i) {
        len += Dist2D(pts.back(), wp[i]);
        pts.push_back(wp[i]);
        reach = (std::max)(reach, Dist2D(wp[i], pp));
    }
    const auto refs = game::FindSwitchedRefs(pp, reach + 150.0f, 32);
    const game::SwitchedRef* best = nullptr;
    size_t bestLeg = (size_t)-1;
    for (const auto& s : refs) {
        if (!CouldBlock(s, true)) continue;
        for (size_t i = 1; i < pts.size() && i < bestLeg; ++i) {
            const bool level = std::fabs(s.position.z - pts[i - 1].z) < 160.0f ||
                               std::fabs(s.position.z - pts[i].z) < 160.0f;
            if (level && SegDist2D(s.position, pts[i - 1], pts[i]) <= kDoorOnRoute) {
                best = &s; bestLeg = i;
                break;
            }
        }
    }
    if (!best) return false;
    *out = *best;
    return true;
}

// No way to the target at all: a shut switched door near the straight line
// to it is the likely reason.
bool SwitchedDoorBetween(const game::Vec3& to, game::SwitchedRef* out)
{
    const auto pp = game::GetPlayerPosition();
    for (auto& s : game::FindSwitchedRefs(pp, 2500.0f, 32)) {
        if (!CouldBlock(s, true) || SegDist2D(s.position, pp, to) > 400.0f) continue;
        *out = std::move(s);
        return true;
    }
    return false;
}

// Can the player get to `to` without passing `block`? Our own mesh with the
// blocker's doorway closed off: 1 yes, 0 only through it, -1 can't tell. From
// the doorway itself the test starts a step back from it, on the player's side.
int ReachableAround(const game::Vec3& to, const game::Vec3& block)
{
    const auto pp = game::GetPlayerPosition();
    game::Vec3 from = pp;
    const float d = Dist2D(pp, block);
    if (d > 1.0f && d < 200.0f) {
        const float k = (200.0f - d) / d;
        from.x += (pp.x - block.x) * k;
        from.y += (pp.y - block.y) * k;
    }
    std::vector<game::Vec3> wp;
    const std::vector<game::Vec3> avoid{ block };
    if (navmesh::BuildPath(from, to, wp, &avoid) && !wp.empty()) return 1;
    wp.clear();
    if (navmesh::BuildPath(pp, to, wp) && !wp.empty()) return 0;
    return -1;
}

// The walk the unblocking goes back to: the one going on now, or - already
// on the way to one switch - the one before that.
void KeepWalkTarget(Unblock* u)
{
    if (g_ub.phase != 0) {
        u->t_pos = g_ub.t_pos; u->t_name = g_ub.t_name; u->t_refr = g_ub.t_refr;
        u->t_form = g_ub.t_form; u->t_quest = g_ub.t_quest;
        return;
    }
    u->t_pos   = TargetPos();
    u->t_name  = g_far_door ? g_final_name : g_target_name;
    u->t_refr  = TargetRefr();
    u->t_form  = TargetFormId();
    u->t_quest = g_follow_quest;
}

void AimAtOpener()
{
    game::Vec3 at = g_ub.open_pos;
    game::Vec3 body{};
    if (game::GetAimPointFor(g_ub.open_refr, &body, nullptr)) at = body;
    // The crosshair onto it, checked against what E would use, held until E.
    poll::RequestFaceTrack(g_ub.open_refr, g_ub.open_form, at, 0.0f, -1, /*sayMiss*/false);
}

// At the switch (or in reach of it): stop, put the crosshair on it, and wait
// for E. What to press is said once the crosshair is seen on it (TickUnblock).
void UnblockAtSwitch()
{
    StopWalking(nullptr);
    g_ub.phase        = 2;
    g_ub.since        = GetTickCount();
    g_ub.stood        = game::GetPlayerPosition();
    g_ub.aim_said     = false;
    g_ub.use_was_down = UseKeyDown();
    AimAtOpener();
    F3A_INFO("autowalk: at the switch '%s' (%08X), %.0f units off - aiming, waiting for E",
             g_ub.open_name.c_str(), (unsigned)g_ub.open_form, Dist2D(g_ub.stood, g_ub.open_pos));
}

// Off to the switch that opens `s`. False when there is none to go to.
bool StartUnblock(const game::SwitchedRef& s)
{
    const auto pp = game::GetPlayerPosition();
    // The nearest switch the player reaches without passing what it opens;
    // with none such for sure, the nearest one.
    const game::Opener* pick = nullptr;
    int pickSide = -1;
    float bestd = 1e30f;
    for (const auto& o : s.openers) {
        const int side = ReachableAround(o.position, s.position);
        F3A_INFO("autowalk: '%s' opens with '%s' (%08X) at (%.0f,%.0f,%.0f), %.0f units - "
                 "reached round it: %s", s.name.c_str(), o.name.c_str(), (unsigned)o.form_id,
                 o.position.x, o.position.y, o.position.z, Dist2D(pp, o.position),
                 side == 1 ? "yes" : side == 0 ? "only through it" : "can't tell");
        const float d = Dist2D(pp, o.position);
        const bool better = side == 1 ? (pickSide != 1 || d < bestd)
                                      : (pickSide != 1 && d < bestd);
        if (better) { pick = &o; pickSide = side; bestd = d; }
    }
    if (!pick) return false;

    Unblock u;
    KeepWalkTarget(&u);
    u.block_refr = s.refr;
    u.block_form = s.form_id;
    u.block_name = s.name.empty() ? std::string(strings::T("zamknięte przejście", "a closed passage"))
                                  : s.name;
    u.block_pos  = s.position;
    u.block_door = s.is_door;
    u.open_refr  = pick->refr;
    u.open_form  = pick->form_id;
    u.open_name  = pick->name;
    u.open_pos   = pick->position;
    F3A_INFO("autowalk: the way to '%s' is shut by '%s' (%08X, %s%s) - going to its switch '%s'",
             u.t_name.c_str(), u.block_name.c_str(), (unsigned)s.form_id,
             s.is_door ? "door" : "fixture", s.parent_only ? ", switch only" : "", pick->name.c_str());

    std::string say = s.name.empty()
        ? strings::T("Przejście jest zamknięte. Otwiera je: ", "The passage is closed. It opens with: ") + pick->name + "."
        : strings::T("Drogę zamyka: ", "The way is shut by: ") + s.name +
          strings::T(". Otwiera to: ", ". It opens with: ") + pick->name + ".";
    g_ub = u;
    if (bestd <= 120.0f) {
        // In reach already: no walk, the crosshair onto it.
        g_ub.phase = 1;
        UnblockAtSwitch();
        tolk::Speak(say, tolk::Priority::System, true);
        return true;
    }
    g_ub_starting = true;
    StartTo(pick->position, pick->name, pick->refr, pick->form_id);
    g_ub_starting = false;
    if (g_state == State::Idle) { g_ub = {}; return false; }   // the walk was refused
    g_ub.phase = 1;
    if (pickSide == 1) {
        // Round it, never through it.
        g_avoid.push_back(s.position);
        RebuildPath(nullptr);
    }
    tolk::Speak(say + strings::T(" Prowadzę tam.", " Leading you there."),
                tolk::Priority::System, true);
    return true;
}

// A locked door the walk stopped at: the crosshair onto it, and the walk goes
// on by itself once the player has picked it (or opened it otherwise).
void WaitForLock(const game::WorldEntity& d)
{
    Unblock u;
    KeepWalkTarget(&u);
    u.lock       = true;
    u.block_refr = d.refr;
    u.block_form = d.form_id;
    u.block_name = d.name;
    u.block_pos  = d.position;
    u.block_door = true;
    u.open_refr  = d.refr;
    u.open_form  = d.form_id;
    u.open_name  = d.name;
    u.open_pos   = d.position;
    g_ub = u;
    g_ub.phase        = 2;
    g_ub.since        = GetTickCount();
    g_ub.stood        = game::GetPlayerPosition();
    g_ub.use_was_down = UseKeyDown();
    AimAtOpener();
}

// A door in the way that the walk cannot open itself (it did not open, or
// its state cannot be read, or it was tried already and still blocks): the
// walk stops, the crosshair goes onto the door and the player is asked to
// open it with E; once it is open, the walk goes on (TickUnblock). In the
// Super-Duper Mart the walk out of the storeroom stood wedged at such a door
// and never said a word about it (user, 2026-10-30).
void AskToOpenDoor(const game::WorldEntity& d, const char* why)
{
    F3A_INFO("autowalk: door '%s' (%08X) in the way, %s - asking the player to open it",
             d.name.c_str(), (unsigned)d.form_id, why);
    WaitForLock(d);
    g_ub.lock = false;                 // nothing to pick: E opens it
    // Its state cannot be read: it cannot say it opened either, so the walk
    // goes on a moment after E, as at a fixture.
    if (game::DoorOpenState(d.refr, d.form_id) < 0) g_ub.block_door = false;
    StopWalking((strings::T("Drzwi na drodze: ", "A door in the way: ") + d.name +
                 strings::T(". Otwórz je klawiszem E, a pójdę dalej.",
                            ". Open it with E and I'll go on.")).c_str());
}

// Is the way open now? A door says so; a fixture cannot be read, so it
// counts as open a moment after E (TickUnblock).
bool BlockOpen()
{
    if (!g_ub.block_door) return false;
    if (game::DoorOpenState(g_ub.block_refr, g_ub.block_form) == 1) return true;
    return g_ub.lock && game::LockState(g_ub.block_refr, g_ub.block_form) == 0;   // picked
}

void ResumeAfterUnblock()
{
    poll::StopAimTrack();
    const Unblock u = g_ub;
    g_ub = {};
    if (g_ub_done.size() < 32) g_ub_done.push_back(u.block_form);
    F3A_INFO("autowalk: '%s' is open - on to '%s'", u.block_name.c_str(), u.t_name.c_str());
    if (u.t_name.empty() && !u.t_quest) {
        tolk::Speak(strings::T("Otwarte.", "Open."), tolk::Priority::System, true);
        return;
    }
    const void* refr = u.t_refr && game::IsLiveRef(u.t_refr, u.t_form) ? u.t_refr : nullptr;
    g_ub_starting = true;
    const bool quest = u.t_quest && StartToQuest();
    if (!quest) StartTo(u.t_pos, u.t_name, refr, refr ? u.t_form : 0);
    g_ub_starting = false;
    if (g_state != State::Idle)
        tolk::Speak(strings::T("Otwarte. Idę dalej do: ", "Open. Walking on to: ") + u.t_name + ".",
                    tolk::Priority::System, true);
}

// Every tick, walking or not: the walk to the switch, the crosshair on it,
// E, and the way opening.
void TickUnblock()
{
    if (g_ub.phase == 0) return;
    // Under a menu (the lockpick screen, a terminal) nothing goes on: a walk
    // set off there would be ended by the menu at once.
    if (!poll::IsGameplayActive()) return;
    {
        const auto m = menu::ActiveMenu();
        if (m != menu::Id::None && m != menu::Id::HUDMain) return;
    }
    const DWORD now = GetTickCount();
    const auto  pp  = game::GetPlayerPosition();
    // Open, whatever opened it (E, End on the switch, a script): on to where
    // the walk was going.
    if (BlockOpen()) {
        if (g_ub.phase == 1) StopWalking(nullptr);
        ResumeAfterUnblock();
        return;
    }
    if (g_ub.phase == 1) {
        if (g_state != State::Idle) return;           // still on the way to the switch
        // The walk there stopped short ("as close as I can get", stuck): near
        // it is near enough - E reaches it, or it is used for the player.
        if (Dist2D(pp, g_ub.open_pos) <= kSwitchReach) { UnblockAtSwitch(); return; }
        F3A_INFO("autowalk: the walk to the switch '%s' ended %.0f units from it - letting it go",
                 g_ub.open_name.c_str(), Dist2D(pp, g_ub.open_pos));
        g_ub = {};
        return;
    }
    if (g_ub.phase == 2) {
        // Walked off, or left it for long: the player has other plans.
        if (Dist2D(pp, g_ub.stood) > 300.0f || now - g_ub.since > 180000) {
            F3A_INFO("autowalk: no E at '%s' - the player went on (%.0f units off)",
                     g_ub.open_name.c_str(), Dist2D(pp, g_ub.stood));
            poll::StopAimTrack();
            g_ub = {};
            return;
        }
        if (!g_ub.aim_said && now - g_ub.since >= 600) {
            const bool on = game::GetCrosshairRefID() == g_ub.open_form;
            if (on || now - g_ub.since >= 2500) {
                g_ub.aim_said = true;
                F3A_INFO("autowalk: the crosshair is %s '%s'", on ? "on" : "NOT on",
                         g_ub.open_name.c_str());
                std::string say;
                if (g_ub.lock)
                    say = on ? strings::T("Celownik na drzwiach.", "Crosshair on the door.")
                             : strings::T("Drzwi przed tobą.", "The door is in front of you.");
                else
                    say = on ? strings::T("Celownik na: ", "Crosshair on: ") + g_ub.open_name +
                                   strings::T(". Naciśnij E.", ". Press E.")
                             : g_ub.open_name + strings::T(" przed tobą. Naciśnij E.",
                                                           " is in front of you. Press E.");
                // After the lock's own sentence, not over it.
                tolk::Speak(say, tolk::Priority::Ui, false);
            }
        }
        const bool down = UseKeyDown();
        const bool pressed = down && !g_ub.use_was_down;
        g_ub.use_was_down = down;
        if (pressed) {
            poll::StopAimTrack();
            // Nothing under the crosshair: the game's E goes nowhere, so the
            // switch is used directly, as End uses the scanner's target.
            if (game::GetCrosshairRefID() == 0) {
                F3A_INFO("autowalk: E with nothing under the crosshair - using '%s' directly",
                         g_ub.open_name.c_str());
                game::QueueActivate(g_ub.open_refr, g_ub.open_form);
            }
            F3A_INFO("autowalk: E at '%s' - waiting for '%s' to open", g_ub.open_name.c_str(),
                     g_ub.block_name.c_str());
            g_ub.phase = 3;
            g_ub.since = now;
        }
        return;
    }
    // 3: E pressed - the door swings, the desk slides, the lock is picked.
    if (!g_ub.block_door) {
        if (now - g_ub.since >= 3000) ResumeAfterUnblock();
        return;
    }
    const DWORD wait = g_ub.lock ? 180000 : 6000;
    if (Dist2D(pp, g_ub.stood) > 600.0f || now - g_ub.since > wait) {
        F3A_INFO("autowalk: '%s' did not open", g_ub.block_name.c_str());
        if (!g_ub.lock)
            tolk::Speak(strings::T("Nie otworzyło się: ", "It didn't open: ") + g_ub.block_name + ".",
                        tolk::Priority::Ui, false);
        g_ub = {};
    }
}

// A switched door on the route just worked out: the switch first.
float g_switch_route_sig = 0.0f;

bool CheckRouteForSwitched()
{
    if (!g_have_path || g_waypoints.empty() || g_wp_index >= g_waypoints.size()) return false;
    const auto& e = g_waypoints.back();
    const float sig = e.x * 0.37f + e.y * 0.61f + (float)g_waypoints.size() +
                      (g_route_engine ? 0.5f : 0.0f);
    if (sig == g_switch_route_sig) return false;
    g_switch_route_sig = sig;
    game::SwitchedRef s;
    if (!SwitchedDoorOnRoute(g_waypoints, g_wp_index, &s)) return false;
    F3A_INFO("autowalk: the route runs through '%s' (%08X), which a switch opens",
             s.name.c_str(), (unsigned)s.form_id);
    return StartUnblock(s);
}

// Stalls this walk, by place: the same spot again and again is a dead end,
// whatever the sidesteps and new routes say.
std::vector<game::Vec3> g_stall_spots;
constexpr int kStallsHere = 3;

// When blocked, a closed door is the usual culprit. Open it ourselves — the
// same native Activate the End key uses, on the game's thread — hold still
// while it swings, check it really opened, and walk on.
//
// Handing the door to the player instead (the previous behaviour) stranded a
// blind player in the vault: the walk stopped "facing" a door it had not
// actually turned to, the interaction key hit nothing, and there was no way
// forward. What made opening it ourselves go wrong before is now ruled out
// before we touch anything:
//   * a LOCKED door is never activated (that would open the lockpick screen
//     mid-walk) — the walk stops and says which lock it is;
//   * a LOAD door is never activated (that would carry the player off to
//     another place) — the walk goes round it like any obstacle;
//   * a door that is already OPEN, or whose state can't be read, is not
//     toggled — activating it would shut it;
//   * the walk stands still while the door swings instead of shoving into it,
//     and stops with a clear sentence if the door did not open.
// Each door is tried once per walk. Returns true if it took the matter in hand.
bool TryOpenBlockingDoor()
{
    auto  pp  = game::GetPlayerPosition();
    float yaw = game::GetPlayerYaw();
    auto ents = game::ScanNearby((int)kDoorReach, 24, /*actors_only*/false, false);   // 24: a cluttered room must not crowd the door out
    const game::WorldEntity* best = nullptr;
    float bestd = kDoorStopReach * kDoorStopReach;
    for (const auto& e : ents) {
        if (e.kind != game::WorldEntity::Kind::Door || !e.refr || !e.form_id)
            continue;
        if (e.load_door != 0) continue;     // a way somewhere else, not a door to open
        if (e.open_state == 1) continue;    // already open: not what blocks us
        // It has to be IN FRONT of us, not merely nearby.
        auto br = game::ComputeBearing(pp, yaw, e.position);
        if (std::fabs(br.relative_yaw) > kDoorStopCone) continue;
        float dx = e.position.x - pp.x, dy = e.position.y - pp.y;
        float d2 = dx * dx + dy * dy;
        if (d2 < bestd) { bestd = d2; best = &e; }
    }
    // Not ahead: a closed door beside the route just ahead (the walk may be
    // turned away from it while it squeezes round), or one the player stands
    // right against.
    if (!best && g_have_path && g_wp_index < g_waypoints.size()) {
        float bestr = 1e9f;
        for (const auto& e : ents) {
            if (e.kind != game::WorldEntity::Kind::Door || !e.refr || !e.form_id) continue;
            if (e.load_door != 0 || e.open_state == 1) continue;
            float dx = e.position.x - pp.x, dy = e.position.y - pp.y;
            if (dx * dx + dy * dy > kDoorReach * kDoorReach) continue;
            float r = 1e9f;
            const size_t from = g_wp_index > 0 ? g_wp_index - 1 : 0;
            for (size_t i = from; i + 1 < g_waypoints.size() && i < from + 3; ++i)
                r = (std::min)(r, SegDist2D(e.position, g_waypoints[i], g_waypoints[i + 1]));
            if (r <= 90.0f && r < bestr) { bestr = r; best = &e; bestd = dx * dx + dy * dy; }
        }
    }
    if (!best) {
        for (const auto& e : ents) {
            if (e.kind != game::WorldEntity::Kind::Door || !e.refr || !e.form_id) continue;
            if (e.load_door != 0 || e.open_state == 1) continue;
            float dx = e.position.x - pp.x, dy = e.position.y - pp.y;
            float d2 = dx * dx + dy * dy;
            if (d2 <= 140.0f * 140.0f && d2 < bestd) { bestd = d2; best = &e; }
        }
    }
    if (!best) return false;
    // Tried already and still in the way: the player opens it.
    if (best->form_id == g_last_door) {
        AskToOpenDoor(*best, "tried already");
        return true;
    }
    g_last_door = best->form_id;
    float dist = std::sqrt(bestd);

    // Locked, but its key is in the pocket: the game opens it with the key.
    bool withKey = false;
    if (best->locked)
        if (uint32_t key = game::LockKeyForm(best->refr, best->form_id))
            withKey = game::GetPlayerItemCount(key) > 0;

    if (best->locked && !withKey) {
        // A locked door on the route is not the end of the route: the navmesh
        // runs through doorways whether or not they open, and often there is
        // another way round (the reactor level on the way to Jonas). Close the
        // doorway off and look for one before giving up.
        g_avoid.push_back(best->position);
        if (!g_cross && RebuildPath(nullptr)) {
            F3A_INFO("autowalk: locked door '%s' (%08X) — routing round it",
                     best->name.c_str(), (unsigned)best->form_id);
            tolk::Speak(strings::T("Drzwi zamknięte na zamek. Szukam innej drogi.",
                                   "The door is locked. Looking for another way."),
                        tolk::Priority::Ui, false);
            g_last_probe_dist = ProgressDistance();
            g_stuck_count = 0;
            return true;
        }
        F3A_INFO("autowalk: locked door '%s' (%08X) lock=%d, %.0f units — stopping",
                 best->name.c_str(), (unsigned)best->form_id, best->lock_level, dist);
        std::string what = strings::T("Zamknięte drzwi na drodze: ", "Locked door on the way: ") +
                           best->name + ", " +
                           LockWords(best->lock_level) + "." +
                           LockAdvice(best->refr, best->form_id, best->lock_level);
        // The crosshair onto the door, and the walk goes on by itself once
        // the player has picked it.
        WaitForLock(*best);
        StopWalking(what.c_str());
        return true;
    }
    if (best->open_state != 0) {
        // Can't tell whether it is open: don't risk shutting it - the player
        // opens it, with the crosshair on it.
        AskToOpenDoor(*best, "its state unknown");
        return true;
    }

    F3A_INFO("autowalk: opening the door '%s' (%08X), %.0f units%s",
             best->name.c_str(), (unsigned)best->form_id, dist, withKey ? ", with its key" : "");
    game::QueueActivate(best->refr, best->form_id);
    // Stop ONCE, here; the hold below only waits. (The mover's stop is a full
    // brake with an idle animation — not something to repeat every tick.)
    mover::Clear();
    Move(false, false, false, false);
    g_door_refr = best->refr;
    g_door_form = best->form_id;
    g_door_name = best->name;
    g_door_hold = kDoorHoldSecs;
    g_door_checks = 2;
    g_door_cooldown = 2.0f * kDoorHoldSecs + kDoorGraceSecs;
    tolk::Speak(withKey ? strings::T("Masz klucz. Otwieram drzwi.", "You have the key. Opening the door.")
                        : strings::T("Otwieram drzwi.", "Opening the door."),
                tolk::Priority::Background, false);
    return true;
}

// Called every tick while a door we opened is swinging: stand still, then
// check it opened. Returns true while the walk must not move.
bool DoorHoldTick(float dt)
{
    if (g_door_hold <= 0.0f) return false;
    g_door_hold -= dt;   // standing still: nothing steers until it is done
    if (g_door_hold > 0.0f) return true;

    int st = game::DoorOpenState(g_door_refr, g_door_form);
    F3A_INFO("autowalk: door '%s' after opening: state=%d (1=open 0=closed -1=?)",
             g_door_name.c_str(), st);
    if (st == 0 && --g_door_checks > 0) {
        g_door_hold = kDoorHoldSecs;          // a slow door: look once more
        return true;
    }
    if (st == 0) {
        // A switch opens it, not the hand: off to the switch.
        game::SwitchedRef sw;
        if (!UbDone(g_door_form) && game::GetSwitchedRef(g_door_refr, g_door_form, &sw) &&
            StartUnblock(sw)) {
            g_door_hold = 0.0f;
            return true;
        }
        // The player tries: the crosshair onto it, E, and on once it opens.
        game::WorldEntity d{};
        d.kind = game::WorldEntity::Kind::Door;
        d.refr = g_door_refr; d.form_id = g_door_form; d.name = g_door_name;
        if (!game::GetRefPosition(d.refr, d.form_id, &d.position)) {
            StopWalking((strings::T("Drzwi się nie otworzyły: ", "The door didn't open: ") +
                         g_door_name + ".").c_str());
            return true;
        }
        g_door_hold = 0.0f;
        AskToOpenDoor(d, "it did not open");
        return true;
    }
    g_last_probe_dist = ProgressDistance();   // fresh progress base past the door
    return false;
}

// When forward progress stalls, identify WHAT is most likely blocking us and say
// it — so the player isn't just told "obstacle" but "a raider is in the way" or
// "this is terrain". No raycasts, so we scan a forward CONE and name the nearest
// solid reference in it. Static world geometry (walls, rocks, cliffs) isn't a
// scannable reference, so "nothing solid in the cone" == a terrain obstacle.
// Items/notes/quest markers don't physically block, so they're skipped.
// Where a stall happened: the player, and the waypoint walked to.
std::string StallWhere()
{
    auto pp = game::GetPlayerPosition();
    char buf[200];
    if (g_have_path && g_wp_index < g_waypoints.size()) {
        const auto& w = g_waypoints[g_wp_index];
        std::snprintf(buf, sizeof(buf), "at (%.0f,%.0f,%.0f), waypoint %u/%u (%.0f,%.0f,%.0f)%s",
                      pp.x, pp.y, pp.z, (unsigned)g_wp_index, (unsigned)g_waypoints.size(),
                      w.x, w.y, w.z, g_route_engine ? " engine route" : "");
    } else {
        std::snprintf(buf, sizeof(buf), "at (%.0f,%.0f,%.0f), no route", pp.x, pp.y, pp.z);
    }
    return buf;
}

std::string DescribeObstacle(bool* actor = nullptr)
{
    if (actor) *actor = false;
    auto  pp   = game::GetPlayerPosition();
    float yaw  = game::GetPlayerYaw();
    auto  ents = game::ScanNearby(320, 12, /*actors_only*/false, false);
    const game::WorldEntity* best = nullptr;
    float bestd = 1e9f;
    for (const auto& e : ents) {
        if (!e.refr) continue;
        if (e.kind == game::WorldEntity::Kind::Item ||
            e.kind == game::WorldEntity::Kind::Note ||
            e.kind == game::WorldEntity::Kind::Quest)
            continue;                                   // these don't block a walk
        auto br = game::ComputeBearing(pp, yaw, e.position);
        if (std::fabs(br.relative_yaw) > 55.0f) continue;   // not roughly ahead
        if (br.distance > 300.0f)              continue;    // too far to be it
        if (br.distance < bestd) { bestd = br.distance; best = &e; }
    }
    if (!best)
        return strings::T("Przeszkoda terenowa — ściana lub skała. Omijam.",
                          "Terrain in the way — a wall or rock. Going round.");
    switch (best->kind) {
        case game::WorldEntity::Kind::Actor:
            if (actor) *actor = true;
            return (best->hostile ? strings::T("Wróg na drodze: ", "Enemy in the way: ")
                                  : strings::T("Ktoś na drodze: ", "Someone in the way: "))
                   + best->name + strings::T(". Omijam.", ". Going round.");
        case game::WorldEntity::Kind::Door:
            // An open one does not block: what holds us is beside it (a
            // fence post by an open gate).
            if (best->open_state == 1)
                return strings::T("Przeszkoda przy otwartych drzwiach: ", "Something in the way by the open door: ") +
                       best->name + strings::T(". Omijam.", ". Going round.");
            // A door still in the cone here is one we already handed to the
            // player (we stop at each door only once per walk), so if we are
            // still stuck on it, it is locked or blocked rather than just shut.
            return strings::T("Drzwi zablokowane lub zamknięte: ", "Door blocked or locked: ") +
                   best->name + ".";
        case game::WorldEntity::Kind::Container:
            return strings::T("Blokuje pojemnik: ", "A container is in the way: ") + best->name +
                   strings::T(". Omijam.", ". Going round.");
        default:
            return strings::T("Przeszkoda: ", "Obstacle: ") + best->name +
                   strings::T(". Omijam.", ". Going round.");
    }
}

// Choose the next load door to head for while crossing worldspaces. Doors are
// ranked in two categories:
//   2 — leads straight into the target's space (the door we ultimately want)
//   1 — leads OUT to an exterior worldspace (progress toward the open world,
//       where a distant target building lives)
// A door that leads into some OTHER interior (a random building — Craterside,
// a house) is NEVER chosen: that was the "walks into the wrong shop" bug. We
// also skip the door back to where we came from, and doors that lead into the
// space we're already standing in (no progress). Higher category wins, then the
// nearest. Returns false when nothing qualifies — the caller then teleports,
// which is the reliable way to reach a target whose entrance isn't nearby (e.g.
// an item deep inside a building we haven't walked up to yet).
bool PickCrossDoor()
{
    auto pp   = game::GetPlayerPosition();
    // Many entries: in a furnished vault the 48 nearest things were all
    // chairs and lockers, and the one door that led on was not among them —
    // so the walk set off through a door back the way it came.
    auto ents = game::ScanNearby(kCrossScan, 400, /*actors_only*/false, false);
    const void* hereCell = game::GetPlayerCell();
    const bool  indoors  = game::PlayerIsInInterior();
    const game::WorldEntity* best = nullptr;
    int   bestCat = 0;
    float bestd   = 0.0f;
    for (const auto& e : ents) {
        if (e.kind != game::WorldEntity::Kind::Door || !e.refr || !e.form_id)
            continue;
        if (!game::IsLoadDoor(e.refr)) continue;
        // Don't go back the way we came, and don't loop into our current space.
        if (g_cross_from_cell &&
            game::DoorLeadsToCellSpace(e.refr, g_cross_from_cell)) continue;
        if (hereCell && game::DoorLeadsToCellSpace(e.refr, hereCell)) continue;

        // Ranking, best first. The old rule was "a door into another interior
        // is never a good pick", which is true in the wasteland and wrong
        // underground: Vault 101 is a chain of interiors, so in the prologue
        // EVERY usable door was rejected, the pick came back empty, and the
        // walk gave up a few rooms from the overseer's office.
        //
        // Doors already used this walk rank last rather than being banned, so a
        // dead end can be backed out of instead of ending the route.
        bool used = false;
        for (uint32_t id : g_cross_used_doors) if (id == e.form_id) { used = true; break; }

        int cat;
        if (game::DoorLeadsToTargetSpace(e.refr, g_target_refr))    cat = 4;
        else if (game::DoorLeadsToExterior(e.refr))
            cat = g_target_indoors ? 2 : 3;   // outside only helps if that is where we are going
        else if (indoors)                                           cat = 2;
        else continue;   // outdoors, a door further inside is not the way on
        if (used) cat = 1;
        // A locked door opens only with its key or a lockpick screen — the
        // last resort, after every door that simply opens.
        if (e.locked) cat = 0;

        float dx = e.position.x - pp.x, dy = e.position.y - pp.y;
        float d2 = dx * dx + dy * dy;
        bool better = !best || cat > bestCat || (cat == bestCat && d2 < bestd);
        if (better) { best = &e; bestCat = cat; bestd = d2; }
    }
    if (!best) {
        F3A_INFO("Autowalk: no usable door here (indoors=%d, target indoors=%d, "
                 "%d door(s) already used)", (int)indoors, (int)g_target_indoors,
                 (int)g_cross_used_doors.size());
        return false;
    }
    if (g_cross_used_doors.size() < 32) g_cross_used_doors.push_back(best->form_id);
    F3A_INFO("Autowalk: next door '%s' (rank %d)", best->name.c_str(), bestCat);
    // The orbit check measures the way to THIS door: the closest approach to
    // the previous one (often a few units) made every probe here look like no
    // improvement, and a walk of several doors stopped after ~8 s.
    g_best_dist = 1e9f;
    g_noimprove = 0;
    g_cross_door_refr = best->refr;
    g_cross_door_form = best->form_id;
    g_cross_door_pos  = best->position;
    g_cross_door_name = best->name;
    return true;
}

// Last resort when we can't route by doors (none reachable, wedged, or too many
// hops): teleport straight to the target reference (cell-aware native MoveTo, on
// the main thread). We stay in cross mode and wait out the load; the far-side
// check then either resumes normal walking (same space now) or, if teleport
// somehow didn't land us there, stops with a clear message.
// Out of options on foot. This used to teleport with the native MoveTo, but that
// call CRASHES the game (proven twice in play), and teleporting into a quest
// marker also skipped everything on the way there. So we stop honestly and say
// what to do instead: the world map's fast travel is the real way to cross the
// wasteland.
void CrossFallbackTeleport()
{
    mover::Clear();
    Move(false, false, false, false);
    // Indoors there IS no fast travel: an interior has no world map and no
    // marker to travel to, so sending the player to the map was advice they
    // could not act on — in the Vault 101 prologue, where the target is simply
    // a few doors away, it was the worst possible thing to say. Point at the
    // doors instead, which is what the route actually needs.
    if (game::PlayerIsInInterior()) {
        StopWalking(strings::T("Nie mogę dojść pieszo. Cel jest w innej części tej lokacji — "
                               "poszukaj drzwi klawiszem X i przejdź przez nie.",
                               "I can't get there on foot. The target is in another part of this "
                               "location — find a door with the X key and go through it."));
        return;
    }
    StopWalking(strings::T("Nie mogę dojść pieszo. Otwórz mapę świata i użyj szybkiej podróży.",
                           "I can't get there on foot. Open the world map and use fast travel."));
}

// The load door the game's route runs through: the one nearest the point
// where that route leaves this area (its last point here).
bool PickDoorNear(const game::Vec3& at)
{
    auto ents = game::ScanNearby(kCrossScan, 400, /*actors_only*/false, false);
    const game::WorldEntity* best = nullptr;
    float bestd = 300.0f * 300.0f;
    for (const auto& e : ents) {
        if (e.kind != game::WorldEntity::Kind::Door || !e.refr || !e.form_id) continue;
        if (!game::IsLoadDoor(e.refr)) continue;
        float dx = e.position.x - at.x, dy = e.position.y - at.y;
        float d2 = dx * dx + dy * dy;
        if (!(std::fabs(e.position.z - at.z) <= 250.0f)) continue;
        if (d2 < bestd) { bestd = d2; best = &e; }
    }
    if (!best) return false;
    if (g_cross_used_doors.size() < 32) g_cross_used_doors.push_back(best->form_id);
    F3A_INFO("Autowalk: the game's route leaves through '%s' (%.0f units from its end)",
             best->name.c_str(), std::sqrt(bestd));
    g_cross_door_refr = best->refr;
    g_cross_door_form = best->form_id;
    g_cross_door_pos  = best->position;
    g_cross_door_name = best->name;
    g_best_dist = 1e9f;
    g_noimprove = 0;
    return true;
}

// The door the world-door table says to take: the first of the shortest chain
// of doors to the target's place. Nearby and loaded -> the ordinary walk to a
// door; far away -> a walk there first (BeginFarDoorWalk). False when the
// table has no answer (not loaded, the target's place unknown, no chain).
bool CrossByTable()
{
    if (!worlddoors::Loaded()) return false;
    uint32_t ps = game::PlayerSpaceId();
    uint32_t ts = TargetSpace();
    if (!ps || !ts) {
        F3A_INFO("autowalk: door table not asked - player place %08X, target place %08X",
                 (unsigned)ps, (unsigned)ts);
        return false;
    }
    worlddoors::Hop hop;
    worlddoors::AreaFn areaFn = MakeAreaFn();
    if (!worlddoors::NextDoor(ps, game::GetPlayerPosition(), ts, g_target_pos, &hop,
                              &g_table_missing, &areaFn)) {
        F3A_INFO("autowalk: the door table knows no way from %08X to %08X",
                 (unsigned)ps, (unsigned)ts);
        return false;
    }
    auto ents = game::ScanNearby(kCrossScan, 400, /*actors_only*/false, false);
    for (const auto& e : ents) {
        if (e.kind != game::WorldEntity::Kind::Door || e.form_id != hop.door || !e.refr)
            continue;
        F3A_INFO("autowalk: door table: next door '%s' (%08X) to '%s', %d door(s) in all",
                 e.name.c_str(), (unsigned)e.form_id, hop.to_name.c_str(), hop.doors);
        g_hop_limit = (std::max)(g_hop_limit, g_hop_count + hop.doors + 6);
        if (g_cross_used_doors.size() < 32) g_cross_used_doors.push_back(e.form_id);
        g_best_dist = 1e9f;
        g_noimprove = 0;
        g_cross_door_refr = e.refr;
        g_cross_door_form = e.form_id;
        g_cross_door_pos  = e.position;
        g_cross_door_name = e.name;
        RouteToDoor();
        return true;
    }
    BeginFarDoorWalk(hop);
    return true;
}

// The next door from the world-door table, else our own door ranking
// (PickCrossDoor), and the game's route to that door. False when there is no
// door at all (the walk has then been stopped).
bool CrossPickDoorOurselves()
{
    if (CrossByTable()) return true;
    // No chain of doors, and the target is in this very place (a patch of it
    // the walk graph has cut off): our own door ranking would only find a
    // door into ANOTHER place. Walk there instead and let the engine and the
    // stuck handling decide.
    uint32_t ps = game::PlayerSpaceId();
    if (ps != 0 && ps == TargetSpace()) {
        F3A_INFO("autowalk: no door chain, and the target is in this place - walking there");
        g_cross = false;
        g_cross_door_refr = nullptr;
        PlanLegs(g_target_pos);
        BeginCurrentLeg();
        return true;
    }
    if (!PickCrossDoor()) { CrossFallbackTeleport(); return false; }
    RouteToDoor();
    return true;
}

// The next door to go through. The game's own pathfinder is asked first —
// for the TARGET itself: it routes across doors as it does for NPCs, and the
// door its route leads through is the one to take (TickCross picks it up
// when the answer comes). Our own ranking only when it has nothing.
bool CrossNextHop()
{
    g_cross_door_refr = nullptr;
    g_waypoints.clear(); g_wp_index = 0; g_have_path = false;
    g_route_engine = false; g_route_partial = false;
    if (SplitFromTarget()) {
        F3A_INFO("autowalk: the target is on a part of this place behind walls - "
                 "the door table chooses the way, not the game's route");
        return CrossPickDoorOurselves();
    }
    if (g_target_refr && g_target_form &&
        RequestEngineRouteTo(g_target_refr, g_target_form, g_target_pos, kArriveDist)) {
        g_cross_engine = true;
        g_engine_wait  = kEngineWaitSecs;
        return true;
    }
    return CrossPickDoorOurselves();
}

// Begin (or restart) cross-worldspace routing: remember the cell we're leaving,
// then pick the first door. Teleports immediately if nothing connects.
void BeginCross()
{
    g_cross            = true;
    g_cross_from_cell  = game::GetPlayerCell();
    g_target_indoors   = g_target_refr ? game::RefIsInInterior(g_target_refr)
                                       : game::PlayerIsInInterior();
    g_cross_door_refr  = nullptr;
    g_cross_stuck      = 0;
    g_cross_person     = 0;
    g_probe_timer      = 0.0f;
    if (!CrossNextHop()) return;
    if (!g_cross_door_refr) return;          // the game's answer names the door
    g_last_probe_dist = std::sqrt(
        (g_cross_door_pos.x - game::GetPlayerPosition().x) *
        (g_cross_door_pos.x - game::GetPlayerPosition().x) +
        (g_cross_door_pos.y - game::GetPlayerPosition().y) *
        (g_cross_door_pos.y - game::GetPlayerPosition().y));
    tolk::Speak(strings::T("Prowadzę do przejścia: ", "Leading you to the door: ") + g_cross_door_name,
                tolk::Priority::Background, false);
}

// Cross-worldspace tick: walk to the chosen door, activate it, wait for the
// load, then re-evaluate. Runs instead of the normal steering while g_cross.
// Going round something on the floor that the navmesh does not know of - a
// chair, a table, a crate standing on walkable triangles. In the Tenleytown
// station a chair stood in the middle of the route (the game's and ours: the
// same mesh) and the walk pushed into it, sidestepped and pushed into it
// again for two minutes (2026-11-06). On a stall: a point to one side and one
// past the obstacle, on each side, asked of the game's rays; the clear side's
// two points go in front of the route.
struct Detour {
    int        state = 0;            // 1 = asked, waiting for the answer
    game::Vec3 a[2], b[2];
    game::Vec3 at{};                 // where it was asked
    int        tries = 0;            // asked at this spot
    float      off = 90.0f;          // how far to the side
};
Detour g_detour;

std::string TeleportHint();   // defined below

void AskDetour()
{
    if (g_detour.state == 1 || !g_have_path || g_wp_index >= g_waypoints.size()) return;
    const auto P = game::GetPlayerPosition();
    if (Dist2D(P, g_detour.at) < 120.0f && std::fabs(P.z - g_detour.at.z) < 120.0f) {
        if (++g_detour.tries > 3) return;            // this spot has had its chances
        g_detour.off += 50.0f;
    } else {
        g_detour.tries = 1;
        g_detour.off = 90.0f;
    }
    g_detour.at = P;
    const auto& W = g_waypoints[g_wp_index];
    float dx = W.x - P.x, dy = W.y - P.y;
    const float l = std::sqrt(dx * dx + dy * dy);
    if (!(l >= 1.0f)) return;
    dx /= l; dy /= l;
    const float px = -dy, py = dx, off = g_detour.off;
    for (int k = 0; k < 2; ++k) {
        const float s = k == 0 ? (float)g_recover_dir : -(float)g_recover_dir;
        g_detour.a[k] = { P.x + px * s * off + dx * 20.0f, P.y + py * s * off + dy * 20.0f, P.z };
        g_detour.b[k] = { g_detour.a[k].x + dx * (off + 120.0f),
                          g_detour.a[k].y + dy * (off + 120.0f), P.z };
    }
    poll::RequestClearCheck({ { P, g_detour.a[0] }, { g_detour.a[0], g_detour.b[0] },
                              { P, g_detour.a[1] }, { g_detour.a[1], g_detour.b[1] } });
    g_detour.state = 1;
}

bool TakeDetour()
{
    if (g_detour.state != 1) return false;
    std::vector<char> open;
    if (!poll::ClearCheckAnswer(&open)) return false;
    g_detour.state = 0;
    if (open.size() != 4 || !g_have_path || g_wp_index > g_waypoints.size()) return false;
    const std::vector<bool> on = navmesh::OnMesh({ g_detour.a[0], g_detour.b[0],
                                                   g_detour.a[1], g_detour.b[1] }, 90.0f);
    for (int k = 0; k < 2; ++k) {
        if (!open[2 * k] || !open[2 * k + 1]) continue;
        if (on.size() == 4 && (!on[2 * k] || !on[2 * k + 1])) continue;
        g_waypoints.insert(g_waypoints.begin() + g_wp_index, { g_detour.a[k], g_detour.b[k] });
        F3A_INFO("autowalk: going round an obstacle, %.0f units to the %s, by (%.0f,%.0f) and (%.0f,%.0f)",
                 g_detour.off, (k == 0) == (g_recover_dir > 0) ? "right" : "left",
                 g_detour.a[k].x, g_detour.a[k].y, g_detour.b[k].x, g_detour.b[k].y);
        g_recover_timer = 0.0f;
        g_probe_pos = game::GetPlayerPosition();
        g_probe_timer = 0.0f;
        g_probe_route_left = -1.0f;
        return true;
    }
    F3A_INFO("autowalk: no clear way round the obstacle %.0f units to either side", g_detour.off);
    return false;
}

void TickCross(float dt)
{
    // A door activation / teleport is in progress: wait for the cell to change,
    // then settle, then evaluate the far side. (During the actual load screen
    // gameplay is inactive and this whole function is skipped, so these timers
    // only advance on real in-cell frames.)
    if (g_cross_wait > 0.0f) {
        Move(false, false, false, false);
        bool changed = game::GetPlayerCell() != g_cross_prev_cell;
        if (!changed) {
            // Cell hasn't changed yet. Either the load simply hasn't happened,
            // or the door did nothing (locked/blocked). Time out → fall back.
            g_cross_settle = 0.0f;
            g_cross_wait  -= dt;
            if (g_cross_wait <= 0.0f) {
                if (g_cross_teleported) {
                    StopWalking(strings::T("Nie udało się dotrzeć do celu. Spróbuj ręcznie.",
                                           "Couldn't reach the target. Try on your own."));
                    return;
                }
                CrossFallbackTeleport();
            }
            return;
        }
        // Cell changed — let it settle a beat so position/scan reads are valid.
        g_cross_settle += dt;
        if (g_cross_settle < kCrossSettle) return;
        g_cross_wait = 0.0f;

        if (ThroughTargetDoor()) {
            const uint32_t ps = game::PlayerSpaceId();
            std::string place = worlddoors::SpaceName(ps);
            F3A_INFO("autowalk: in %08X, where the target door %08X leads - the walk ends here",
                     (unsigned)ps, (unsigned)g_target_form);
            std::string say = strings::T("Cel to drzwi, a jesteś już po ich drugiej stronie",
                                         "The target is a door, and you're already on its far side");
            if (!place.empty()) say += ": " + place;
            say += ".";
            StopWalking(say.c_str());
            return;
        }

        // Far side: are we finally in the target's coordinate frame? With a
        // reference we compare spaces; without one (quest markers often have no
        // reference) a successful navmesh path is the evidence that the target is
        // reachable from here.
        bool arrived_in_space = g_target_refr
            ? TargetHere()
            : navmesh::BuildPath(game::GetPlayerPosition(), g_target_pos,
                                 g_waypoints) && !g_waypoints.empty();
        if (arrived_in_space) {
            g_cross = false;
            g_best_dist = 1e9f;
            g_noimprove = 0;
            g_waypoints.clear(); g_wp_index = 0;
            PlanLegs(g_target_pos);                  // a far target here: by road
            g_engine_given_up = false;               // a new place: ask the engine again
            g_route_legs = 1;
            g_have_path = BuildOwnPath(LegGoal(), g_waypoints);
            g_route_engine  = false;
            g_route_partial = false;
            if (RequestEngineRoute()) g_engine_wait = kEngineWaitSecs;   // engine first
            g_last_probe_dist = ProgressDistance();
            g_probe_timer = 0.0f;
            g_stuck_count = 0;
            tolk::Speak(strings::T("Jesteś w tej samej lokacji co cel. Idę dalej.",
                                   "You're in the same location as the target. Walking on."),
                        tolk::Priority::Background, false);
            return;
        }
        // Still elsewhere. If the teleport fallback already ran and even that
        // didn't land us in the target's space, give up cleanly.
        if (g_cross_teleported) {
            StopWalking(strings::T("Nie udało się dotrzeć do celu. Spróbuj ręcznie.",
                                           "Couldn't reach the target. Try on your own."));
            return;
        }
        // Otherwise chain to the next door (bounded). Mark the cell we JUST left
        // (prev_cell) as "back", so PickCrossDoor won't send us straight back
        // through the door we arrived by.
        g_cross_from_cell = g_cross_prev_cell;
        if (++g_hop_count > (std::max)(kMaxHops, g_hop_limit)) {
            CrossFallbackTeleport();
            return;
        }
        if (!CrossNextHop()) return;
        g_cross_stuck = 0;
        g_probe_timer = 0.0f;
        if (!g_cross_door_refr) return;      // the game's answer names the door
        g_last_probe_dist = std::sqrt(
            (g_cross_door_pos.x - game::GetPlayerPosition().x) *
            (g_cross_door_pos.x - game::GetPlayerPosition().x) +
            (g_cross_door_pos.y - game::GetPlayerPosition().y) *
            (g_cross_door_pos.y - game::GetPlayerPosition().y));
        tolk::Speak(strings::T("Kolejne przejście: ", "Next door: ") + g_cross_door_name,
                    tolk::Priority::Background, false);
        return;
    }

    if (!g_cross_door_refr && g_cross_engine) {
        // The game has answered (or not in time) about a route to the TARGET.
        g_cross_engine = false;
        const bool engineRoute = g_route_engine && g_have_path && !g_waypoints.empty();
        if (engineRoute && !mover::EnginePathLeadsElsewhere() && !g_route_partial) {
            // It reaches the target without leaving this area: the cell
            // records disagreed, the geometry does not. Just walk it.
            F3A_INFO("autowalk: the game's route reaches the target here - walking it");
            g_cross = false;
            return;
        }
        if (engineRoute && mover::EnginePathLeadsElsewhere() &&
            PickDoorNear(g_waypoints.back())) {
            // Walk the game's route; at its end is the door it goes through.
            g_cross_stuck = 0;
            g_probe_timer = 0.0f;
            auto pp0 = game::GetPlayerPosition();
            float ddx = g_cross_door_pos.x - pp0.x, ddy = g_cross_door_pos.y - pp0.y;
            g_last_probe_dist = std::sqrt(ddx * ddx + ddy * ddy);
            tolk::Speak(strings::T("Prowadzę do przejścia: ", "Leading you to the door: ") + g_cross_door_name,
                        tolk::Priority::Background, false);
        } else {
            F3A_INFO("autowalk: no route of the game's through a door - choosing one ourselves");
            if (!CrossPickDoorOurselves()) return;
            if (g_cross && g_cross_door_refr)      // not a walk to a far door
                tolk::Speak(strings::T("Prowadzę do przejścia: ", "Leading you to the door: ") + g_cross_door_name,
                            tolk::Priority::Background, false);
            return;
        }
    }
    if (!g_cross_door_refr) {                 // lost the door → repick or teleport
        if (!PickCrossDoor()) { CrossFallbackTeleport(); return; }
        RouteToDoor();
        return;
    }
    AdoptEngineRoute();
    g_engine_said_none = false;     // a door route's "none" means nothing for the target
    AdvanceWaypoints();
    if (CheckRouteForSwitched()) return;    // a door on the way only its switch opens

    auto  pp = game::GetPlayerPosition();
    float dx = g_cross_door_pos.x - pp.x, dy = g_cross_door_pos.y - pp.y;
    float dd = std::sqrt(dx * dx + dy * dy);

    if (dd <= kCrossDoorReach) {              // at the door → go through it
        // Locked, and no key in the pocket: said as it is. Moira's shop is
        // locked at night - the game put "you need a skill of 100" on the HUD,
        // the walk waited for a load that never came and ended with "I can't
        // get there on foot, use fast travel" (2026-11-06, 22:28 in the game).
        if (game::LockState(g_cross_door_refr, g_cross_door_form) == 1) {
            const uint32_t key = game::LockKeyForm(g_cross_door_refr, g_cross_door_form);
            if (!(key && game::GetPlayerItemCount(key) > 0)) {
                const int lvl = game::RefLockLevel(g_cross_door_refr, g_cross_door_form);
                F3A_INFO("autowalk: the door to '%s' (%08X) is locked (level %d), no key - stopping",
                         g_cross_door_name.c_str(), (unsigned)g_cross_door_form, lvl);
                const std::string say =
                    strings::T("Drzwi zamknięte: ", "The door is locked: ") + g_cross_door_name +
                    " (" + LockWords(lvl) + ")." +
                    LockAdvice(g_cross_door_refr, g_cross_door_form, lvl);
                StopWalking(say.c_str());
                return;
            }
        }
        game::QueueActivate(g_cross_door_refr, g_cross_door_form);
        mover::CancelEnginePath();
        g_waypoints.clear(); g_wp_index = 0; g_have_path = false;
        g_route_engine = false; g_route_partial = false;
        g_last_door       = g_cross_door_form;
        g_cross_door_refr = nullptr;
        g_cross_prev_cell = game::GetPlayerCell();
        g_cross_wait      = kCrossTimeout;    // wait for the cell to change
        g_cross_settle    = 0.0f;
        Move(false, false, false, false);
        tolk::Speak(strings::T("Przechodzę: ", "Going through: ") + g_cross_door_name,
                    tolk::Priority::Background, false);
        return;
    }

    // The game's route to the door was walked and ended short of it: it routes
    // only so far (on the way up to the Vault's atrium, 2886 units short after
    // three points). As on an ordinary walk: the next stretch from here while
    // each gains ground, else our own mesh's way to the door - not a straight
    // line at it, which walked into the wall below and gave up ("I can't get
    // there on foot", log 2026-10-29).
    if (g_route_engine && g_route_partial && g_have_path && g_wp_index >= g_waypoints.size() &&
        g_recover_timer <= 0.0f) {
        g_route_partial = false;
        const float gain = g_leg_start_dist - DistanceToRouteGoal();
        if (gain > kLegMinGain && g_route_legs < kMaxRouteLegs && RequestEngineRoute()) {
            ++g_route_legs;
            F3A_INFO("autowalk: the game's route to the door ended short (gained %.0f) - "
                     "asking for the next stretch", gain);
            mover::Clear();
            g_engine_wait = kEngineWaitSecs;
            return;
        }
        std::vector<game::Vec3> own;
        if (BuildOwnPath(g_cross_door_pos, own)) {
            F3A_INFO("autowalk: the game's route to the door ended short (gained %.0f) - "
                     "our own way to it, %u waypoint(s)", gain, (unsigned)own.size());
            g_waypoints     = std::move(own);
            g_wp_index      = 0;
            g_have_path     = true;
            g_route_engine  = false;
            g_route_partial = false;
            SnapToRoute();
            g_probe_pos   = game::GetPlayerPosition();
            g_probe_timer = 0.0f;
        } else {
            F3A_INFO("autowalk: the game's route to the door ended short and our mesh has "
                     "no way to it - heading straight for it");
        }
    }

    // Recovery strafe (same idea as the main loop) or steer at the door.
    if (g_recover_timer > 0.0f) {
        if (config::Get().native_walk)
            SidestepNative(g_recover_dir, g_cross_door_pos, /*backOut*/false);
        else
            Move(true, g_recover_dir < 0, false, g_recover_dir > 0);
        g_recover_timer -= dt;
        if (g_recover_timer <= 0.0f) {
            // Fresh bases and a whole window: the sidestep is no progress.
            g_last_probe_dist = dd;
            g_probe_pos       = game::GetPlayerPosition();
            g_probe_timer     = 0.0f;
        }
    } else if (g_have_path && g_wp_index < g_waypoints.size()) {
        SteerRoute();                         // the engine's (or our) way to the door
    } else {
        Steer(g_cross_door_pos);              // no route: straight at it
    }

    // A door we opened on the way is still swinging: not a stall.
    if (g_door_cooldown > 0.0f) {
        g_door_cooldown -= dt;
        if (g_door_cooldown <= 0.0f) g_last_probe_dist = dd;
        g_probe_timer = 0.0f;
        return;
    }

    // Progress probe toward the door: no progress → try a plain closed door in
    // the way, else count a stall; enough stalls → teleport fallback.
    g_probe_timer += dt;
    if (g_probe_timer >= kProbeEvery) {
        g_probe_timer = 0.0f;
        float progress = g_last_probe_dist - dd;
        g_last_probe_dist = dd;
        // On a route the way to the door can lead away from it first (up the
        // stairs at the far end of the room); there a stall means NOT MOVING,
        // as in the FNV mod.
        auto ppNow = game::GetPlayerPosition();
        float mvx = ppNow.x - g_probe_pos.x, mvy = ppNow.y - g_probe_pos.y;
        g_probe_pos = ppNow;
        if (g_have_path && g_wp_index < g_waypoints.size())
            progress = std::sqrt(mvx * mvx + mvy * mvy);
        // Circling: near the target but no longer getting nearer. The existing
        // backstop only covers 175 units for 2.5 s, so an orbit at any wider
        // radius went on forever. Alex's walker calls this "arrival at the
        // closest navmesh-reachable point", and that is the honest answer — the
        // walk has got as close as it is going to get, and saying so beats
        // pacing around a marker.
        // Only while the way left to the door is no detour: a door just
        // behind a wall, with the way round it a long one, stopped the walk.
        const bool shortWay = !g_have_path || g_wp_index >= g_waypoints.size() ||
                              RouteLeft() <= dd + 150.0f;
        if (dd < g_best_dist - kMinProgress) {
            g_best_dist = dd;
            g_noimprove = 0;
        } else if (shortWay && g_best_dist < kOrbitRadius) {
            if (++g_noimprove >= kOrbitProbes) {
                char buf[192];
                std::snprintf(buf, sizeof(buf), strings::T("Bliżej nie dojdę: %s.", "This is as close as I can get: %s."),
                              g_target_name.c_str());
                StopWalking(buf);
                return;
            }
        } else {
            g_noimprove = 0;
            g_best_dist = dd;
        }

        if (progress < kMinProgress && g_recover_timer <= 0.0f) {
            {
                game::SwitchedRef sw;     // the Overseer's desk over the tunnel
                if (SwitchedBlockerHere(&sw) && StartUnblock(sw)) return;
            }
            if (TryOpenBlockingDoor()) return;
            // Stuck on the game's route that ends short of the door: our own
            // way to it, at once - not after the dead end has been walked to
            // its last point, which the stalls on the way never let happen.
            if (g_route_engine && g_route_partial) {
                std::vector<game::Vec3> own;
                if (BuildOwnPath(g_cross_door_pos, own)) {
                    F3A_INFO("autowalk: stalled on the game's short route to the door - our "
                             "own way to it, %u waypoint(s)", (unsigned)own.size());
                    g_waypoints     = std::move(own);
                    g_wp_index      = 0;
                    g_have_path     = true;
                    g_route_engine  = false;
                    g_route_partial = false;
                    SnapToRoute();
                    g_probe_pos     = game::GetPlayerPosition();
                    g_probe_timer   = 0.0f;
                    g_cross_stuck   = 0;
                    return;
                }
            }
            // A person in the way walks off (Amata in the room, Officer
            // Gomez at the door): gone round, not counted - as on an
            // ordinary walk since 2026-10-29.
            bool personInWay = false;
            const std::string obstacle = DescribeObstacle(&personInWay);
            if (!personInWay) {
                AskDetour();
                // The same spot again and again: no way on from here (the
                // stall count alone never got there - a jiggle at the
                // obstacle reset it every other window).
                const auto here = game::GetPlayerPosition();
                int n = 1;
                for (const auto& s : g_stall_spots)
                    if (Dist2D(s, here) <= 200.0f && std::fabs(s.z - here.z) < 160.0f) ++n;
                if (g_stall_spots.size() < 64) g_stall_spots.push_back(here);
                if (n >= kStallsHere * 2) {
                    F3A_INFO("autowalk: dead end on the way to the door - stalled %d times within "
                             "200 units, %s: %s", n, StallWhere().c_str(), obstacle.c_str());
                    const std::string say =
                        std::string(strings::T("Utknąłem kilka razy w tym samym miejscu. "
                                               "Nie widzę drogi do: ",
                                               "Stuck in the same place several times. "
                                               "I can't see a way to: ")) +
                        g_cross_door_name + "." + TeleportHint();
                    StopWalking(say.c_str());
                    return;
                }
            }
            // Someone who never moves (stands in the doorway for good) still
            // ends it, three times later.
            const bool tooMany = personInWay ? ++g_cross_person >= kCrossMaxStuck * 3
                                             : ++g_cross_stuck >= kCrossMaxStuck;
            if (tooMany) {
                F3A_INFO("autowalk: stalled %d times on the way to the door (%d with a person "
                         "in the way), %s: %s", g_cross_stuck, g_cross_person,
                         StallWhere().c_str(), obstacle.c_str());
                CrossFallbackTeleport();
                return;
            }
            // Same side again, for longer, until this side has had its chances.
            if (++g_recover_tries > kSideTries) {
                g_recover_dir   = -g_recover_dir;
                g_recover_tries = 1;
            }
            g_recover_timer = kRecoverSecs * (float)g_recover_tries;
            TriggerJump();
            // Logged, not spoken. Naming every crate and doorframe it squeezes
            // past turned a walk into a running commentary, and the player
            // cannot act on any of it — the mod is already going round.
            F3A_INFO("autowalk: stalled %s: %s", StallWhere().c_str(), obstacle.c_str());
        } else if (progress >= 64.0f) {
            // Real ground covered, not a jiggle against the obstacle.
            g_cross_stuck   = 0;
            g_cross_person  = 0;
            g_recover_tries = 0;   // it is getting through; stop escalating
        }
    }
}

} // namespace

bool IsWalking() { return g_state != State::Idle; }

// The current destination's ref/form/name — for Alt+Home to teleport to WHERE
// YOU'RE WALKING (not the scanner selection, which drifts as DLC auto-tracks
// other quests). Null/empty when idle.
// On the way to a far door the real target waits in g_final_*, and a walk to
// a photo spot has no reference of its own: the marked person stands for it.
const void* TargetRefr()
{
    if (g_state == State::Idle) return nullptr;
    if (g_far_door) return g_final_refr;
    if (g_precise)  return g_marked_refr;
    return g_target_refr;
}
uint32_t TargetFormId()
{
    if (g_state == State::Idle) return 0;
    if (g_far_door) return g_final_form;
    if (g_precise)  return g_marked_form;
    return g_target_form;
}
const std::string& TargetName()   { return g_target_name; }
game::Vec3 TargetPos()
{
    if (g_far_door) return g_final_pos;
    if (g_precise)  return g_marked_pos;
    return g_target_pos;
}
bool IsFollowingQuest() { return g_state != State::Idle && g_follow_quest; }

bool HeadingFor(game::Vec3* pos, std::string* what)
{
    if (g_state == State::Idle || !pos || !what) return false;
    if (g_cross) {
        if (!g_cross_door_refr) return false;
        *pos  = g_cross_door_pos;
        *what = g_cross_door_name;
        return true;
    }
    if (g_far_door) {
        *pos  = g_far_door_pos;
        *what = strings::T("Wejście: ", "Entrance: ") +
                (g_far_door_name.empty() ? std::string(strings::T("przejście", "a doorway"))
                                         : g_far_door_name);
        return true;
    }
    *pos  = g_target_pos;
    *what = g_target_name;
    return true;
}

std::string DiagString()
{
    if (g_state == State::Idle) return std::string("autowalk: idle");
    auto pp = game::GetPlayerPosition();
    float dist = DistanceToTarget();
    float dz   = g_target_pos.z - pp.z;
    // Live re-attempt: does the navmesh find a path from here to the target NOW?
    std::vector<game::Vec3> wp;
    bool ok = navmesh::BuildPath(pp, g_target_pos, wp);
    char buf[512];
    std::snprintf(buf, sizeof(buf),
        "autowalk: '%s' player=(%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f) "
        "dist2D=%.0f dz=%.0f have_path=%d wp=%d/%d stuck=%d recover=%.1f "
        "| rebuild=%s wps=%d",
        g_target_name.c_str(), pp.x, pp.y, pp.z,
        g_target_pos.x, g_target_pos.y, g_target_pos.z,
        dist, dz, (int)g_have_path, (int)g_wp_index, (int)g_waypoints.size(),
        g_stuck_count, g_recover_timer,
        ok ? "OK" : "FAIL", (int)wp.size());

    // Cross-worldspace diagnostics: is the target in the player's frame, is the
    // routing engaged, and WHERE do player/target actually live? This is what
    // tells us if the "wrong door" loop is old-DLL behaviour or a real miss.
    char cross[640];
    std::snprintf(cross, sizeof(cross),
        "\n  cross=%d hop=%d cross_stuck=%d cross_wait=%.1f tp_fallback=%d "
        "door='%s'\n  target_refr=%p shares_space=%d\n  player_at: %s\n  target_at: %s",
        (int)g_cross, g_hop_count, g_cross_stuck, g_cross_wait,
        (int)g_cross_teleported, g_cross_door_name.c_str(),
        g_target_refr, (int)game::TargetSharesPlayerSpace(g_target_refr),
        game::GetCurrentLocationName().c_str(),
        game::GetRefSpaceLabel(g_target_refr).c_str());
    return std::string(buf) + cross;
}

namespace { bool TryTravelLeg(); }   // defined below, used by StartTo

void StartTo(const game::Vec3& pos_in, const std::string& name,
             const void* refr_in, uint32_t form_in, uint32_t space_in)
{
    // Native walking with no hook = nothing may drive the player. Refuse out
    // loud instead of falling back to held keys: that fallback is what produced
    // a walk which carried on after "Zatrzymano".
    if (config::Get().native_walk && !mover::Available()) { WarnNoMover(); return; }
    DropAimLock();
    if (!g_ub_starting) {
        // A walk of the player's own: whatever switch was waited for is past.
        g_ub = {};
        g_ub_done.clear();
    }
    // Left over from the walk before (set as it ended): not this walk's.
    (void)mover::UserTookOver();
    (void)mover::SpeedUnreadable();
    // Ledges found walled are coordinates only, and every interior shares the
    // same coordinates: forgotten in another place.
    {
        static const void* s_drop_cell = nullptr;
        const void* cell = game::GetPlayerCell();
        if (cell != s_drop_cell) { navmesh::ClearBannedDrops(); s_drop_cell = cell; }
    }
    g_stall_spots.clear();
    g_switch_route_sig = 0.0f;
    g_drop_said = (size_t)-1;            // a new route: its ledges are new
    g_drop_watch_until = 0;
    g_no_drops = false;
    game::Vec3  pos     = pos_in;
    const void* refr    = refr_in;
    uint32_t    form_id = form_in;
    g_marked_pos  = pos_in;
    g_marked_refr = refr_in;
    g_marked_form = form_in;
    g_precise     = false;
    g_face_form   = 0;
    g_precise_say.clear();
    {
        // A trigger-box spot: walk to the spot itself — a place, not the
        // person, so our own route (the game's routes need a reference).
        game::Vec3 spot{};
        if (const QuestSpot* q = SpotFor(form_in, pos_in, &spot)) {
            F3A_INFO("autowalk: '%s' is a spot to stand on - (%.0f,%.0f,%.0f), "
                     "facing %08X", name.c_str(), spot.x, spot.y, spot.z,
                     (unsigned)q->face);
            pos = spot;
            refr = nullptr;
            form_id = 0;
            g_precise     = true;
            g_face_form   = q->face;
            g_precise_say = strings::T(q->say, q->say_en);
        }
    }
    // A thing whose model sits well off its origin is walked to the model:
    // the Overseer's terminal is 290 units from its origin, across the desk,
    // and a friend's walk "arrived" at the origin with the desk between them
    // and the terminal - no crosshair on it, no E (2026-11-01). Not a big
    // thing (a house's centre is inside it), not a spot to stand on.
    g_target_off = {};
    if (refr && !g_precise) {
        game::Vec3 mc{};
        float half = 0.0f;
        if (game::RefModelCenter(refr, &mc, &half) && half <= 150.0f) {
            const float dx = mc.x - pos.x, dy = mc.y - pos.y;
            if (dx * dx + dy * dy >= 64.0f * 64.0f) {
                F3A_INFO("autowalk: the model of '%s' is %.0f units off its origin - walking "
                         "to the model (%.0f,%.0f)", name.c_str(), std::sqrt(dx * dx + dy * dy),
                         mc.x, mc.y);
                g_target_off = { dx, dy, 0.0f };
                pos.x = mc.x;
                pos.y = mc.y;
            }
        }
    }
    g_lockdoor_said.clear();
    g_lockdoor_name.clear();
    g_target_pos  = pos;
    g_target_name = name;
    g_target_refr = refr;
    g_target_form = form_id;
    g_target_space_hint = refr ? 0 : space_in;

    g_probe_timer    = 0.0f;
    g_recover_timer  = 0.0f;
    g_recover_tries  = 0;
    g_stuck_count    = 0;
    g_best_dist = 1e9f;
    g_noimprove = 0;
    g_recover_dir    = 1;
    g_last_door      = 0;
    g_door_cooldown  = 0.0f;
    g_lost_said      = false;
    g_door_hold      = 0.0f;
    g_door_refr      = nullptr;

    // Reset cross-worldspace routing state for the new trip.
    g_cross            = false;
    g_cross_door_refr  = nullptr;
    g_cross_wait       = 0.0f;
    g_cross_settle     = 0.0f;
    g_cross_prev_cell  = nullptr;
    g_hop_count        = 0;
    g_hop_limit        = kMaxHops;
    g_cross_stuck      = 0;
    g_cross_person     = 0;
    g_cross_teleported = false;
    g_cross_from_cell  = nullptr;

    g_route_engine     = false;
    g_route_partial    = false;
    g_route_legs       = 0;
    g_engine_wait      = 0.0f;
    g_engine_given_up  = false;
    g_engine_said_none = false;
    g_cross_engine     = false;
    g_probe_pos        = game::GetPlayerPosition();
    g_probe_route_left = -1.0f;   // a new walk / leg: the route base starts afresh
    g_far_door         = false;
    g_legs.clear();
    g_leg              = 0;
    g_legs_road        = false;
    g_leg_skips        = 0;
    g_walkgraph_tried  = false;
    g_last_probe_dist  = ProgressDistance();   // after the legs are gone: to the target

    g_path_retry_timer = 0.0f;
    g_floor_warned     = false;
    g_follow_quest     = false;   // a plain target; StartToQuest re-sets this
    g_state            = State::Walking;
    g_walk_since       = GetTickCount() | 1u;

    // Same place: the cells say so, or — for a target whose place is not
    // loaded, so it has no cell — the world-door table does.
    // A place given with the target (no reference: a note of a series far
    // off) answers it the same way.
    bool shares = (refr || g_target_space_hint) ? TargetHere() : false;
    F3A_INFO("autowalk StartTo '%s' refr=%p shares_space=%d cross=%d | player_at:%s (%08X) "
             "| target_at:%s (%08X)",
             name.c_str(), refr, (int)shares, (int)(refr && !shares),
             game::GetCurrentLocationName().c_str(), (unsigned)game::PlayerSpaceId(),
             game::GetRefSpaceLabel(refr).c_str(), (unsigned)TargetSpace());
    // Ask the engine, once per walk, whether it already has a path for us.
    mover::ProbePath();

    // A "travel leg" (hop to the nearest known marker, walk the rest) used to run
    // here. It relied on the native MoveTo, which CRASHES the game — so the hop
    // is disabled until fast travel can be driven through the map menu instead.
    // TryTravelLeg is kept for that rework; it is not called.

    // Try a real path first: whether the target is even reachable on foot is the
    // evidence we need below when there's no reference to test the space with.
    g_avoid.clear();
    g_avoid_space = game::PlayerSpaceId();
    g_target_mine = refr_in && game::IsMineRef(refr_in);
    g_engine_distrust_until = 0;
    g_detour = {};
    g_trail.clear();
    g_backtracked = g_backtracking = false;
    g_rebuild_cooldown = 0.0f;
    g_waypoints.clear();
    g_wp_index  = 0;
    // A plain path for the question "is it here at all?". Locked doors are
    // looked for only once that is answered (below): a target in another
    // place has coordinates that mean something else here, and checking a
    // route to them announced doors that had nothing to do with the walk.
    g_have_path = navmesh::BuildPath(game::GetPlayerPosition(), pos, g_waypoints) &&
                  !g_waypoints.empty();

    // Target in ANOTHER coordinate frame (another cell/worldspace)? We can't walk
    // straight at its coordinates — route through the load doors that connect us.
    // This is the "led me to Moriarty's saloon" case: the Galaxy News Radio
    // marker lives in the Wasteland while the player stands in Megaton, so its
    // coordinates mean something else entirely here and walking "toward" them
    // heads off across town.
    //
    // With a reference we can compare spaces exactly. QUEST MARKERS OFTEN HAVE
    // NONE, and the old check bailed out in that case and walked the raw
    // coordinates anyway — which is precisely how the Moriarty walk happened. So
    // when there's no reference, treat "no navmesh path AND far away" as the same
    // situation: the navmesh here cannot reach it, so it is not here.
    bool other_space = (refr || g_target_space_hint)
                           ? !shares
                           : (!g_have_path && DistanceToTarget() > kNoPathFarDist);

    // A REAL PATH OUTRANKS THE CELL COMPARISON.
    //
    // Comparing cells was only ever a proxy for the real question, "can I walk
    // there?", and in the vault it gives the wrong answer: the overseer's
    // office is recorded in "Krypta 101 - przedsionek" while the player stands
    // in "Krypta 101", so the two do not share a cell — and the walk refused,
    // told the player to go and find a door, and threw away the 125-waypoint
    // path the navmesh had JUST BUILT across both of them. Interior cells of
    // one building share a navmesh; the records disagree, the geometry does not.
    //
    // So when the mesh produces a path that ENDS NEAR THE TARGET, that path is
    // the evidence and the cell records are overruled. The end-of-path test is
    // what keeps the old Moriarty bug away: a target in another worldspace has
    // coordinates that mean something else here, so any path toward them ends
    // nowhere near, and we still route by doors.
    if (other_space && g_have_path && !g_waypoints.empty()) {
        const auto& end = g_waypoints.back();
        float ex = pos.x - end.x, ey = pos.y - end.y, ez = pos.z - end.z;
        float gap = std::sqrt(ex * ex + ey * ey + ez * ez);
        F3A_INFO("autowalk: cells disagree, but the mesh has a %u-waypoint "
                 "path ending %.0f units from the target.",
                 (unsigned)g_waypoints.size(), gap);
        if (gap <= kPathEndsNearTarget) {
            other_space = false;
            F3A_INFO("autowalk: walking it — a path this close is a path there.");
        }
    }

    if (other_space) {
        tolk::Speak(strings::T("Cel w innej lokacji: ", "Target in another location: ") + name +
                    strings::T(". Prowadzę przez przejścia.", ". Leading you through the doors."),
                    tolk::Priority::System, true);
        BeginCross();
        return;
    }

    // Here: our route, round any locked door on it.
    if (g_have_path) {
        g_waypoints.clear();
        g_have_path = BuildOwnPath(pos, g_waypoints);
    }

    // A far target here is walked in legs, along the roads when that is
    // worth it; the first leg's way is then what we and the engine work out.
    PlanLegs(pos);
    if (OnLegs()) {
        g_waypoints.clear();
        g_wp_index  = 0;
        g_have_path = BuildOwnPath(LegGoal(), g_waypoints);
        g_last_probe_dist = ProgressDistance();
    }

    // The engine's route first: stand for a moment (Tick) while it answers,
    // and walk ours only if it has none.
    if (RequestEngineRoute()) {
        g_engine_wait = kEngineWaitSecs;
        g_route_legs  = 1;
    } else {
        SteerRoute();
    }

    tolk::Speak(strings::T("Idę do: ", "Walking to: ") + name +
                (g_legs_road && OnLegs() ? strings::T(", drogami.", ", by road.") : ""),
                tolk::Priority::System, true);
}

namespace {
// A destination on the far side of the wasteland is not something a sighted
// player walks to — they fast-travel to the nearest map marker they already know
// and walk the last stretch. Do the same: if the target is far and a DISCOVERED
// marker sits much closer to it, travel there and let the normal walk take over
// (the cross-worldspace state machine below waits out the load and resumes).
// False when there's nothing worth travelling to — the caller then walks/routes
// as before. Needs the player to have opened the map at least once, since that's
// where the marker list comes from.
constexpr float kFarTravelDist    = 6000.0f;   // below this, just walk
constexpr float kTravelMinSaving  = 2000.0f;   // a leg must save at least this

bool TryTravelLeg()
{
    const auto& markers = game::CachedMapMarkers();
    if (markers.empty()) return false;

    auto pp = game::GetPlayerPosition();
    float pdx = g_target_pos.x - pp.x, pdy = g_target_pos.y - pp.y;
    float playerToTarget = std::sqrt(pdx * pdx + pdy * pdy);
    if (playerToTarget < kFarTravelDist) return false;

    const game::MapMarker* best = nullptr;
    float bestDist = playerToTarget - kTravelMinSaving;   // must beat this
    for (const auto& m : markers) {
        if (!m.discovered || !m.refr) continue;
        float dx = g_target_pos.x - m.pos.x, dy = g_target_pos.y - m.pos.y;
        float d  = std::sqrt(dx * dx + dy * dy);
        if (d < bestDist) { bestDist = d; best = &m; }
    }
    if (!best) return false;

    F3A_INFO("autowalk: travel leg to '%s' (%.0f from target, was %.0f)",
             best->name.c_str(), bestDist, playerToTarget);
    tolk::Speak(strings::T("Szybka podróż do: ", "Fast travel to: ") + best->name +
                strings::T(", dalej pieszo.", ", then on foot."),
                tolk::Priority::System, true);

    Move(false, false, false, false);
    poll::RequestTeleport(best->refr, best->form_id);
    // Reuse the cross-space machine to wait out the load and re-evaluate on the
    // far side: it either resumes the plain walk (same space as the target now)
    // or picks the load door that gets us in.
    g_cross            = true;
    g_cross_teleported = false;      // a planned leg, not the give-up teleport
    g_cross_from_cell  = game::GetPlayerCell();
    g_cross_prev_cell  = game::GetPlayerCell();
    g_cross_door_refr  = nullptr;
    g_cross_wait       = kCrossTimeout;
    g_cross_settle     = 0.0f;
    return true;
}
} // namespace

// The live quest marker as a walk target. False when the tracked objective has
// no map marker (nothing to walk to).
bool StartToQuest()
{
    auto qt = game::GetCurrentQuestTarget();
    if (!qt.valid) return false;
    if (qt.position.x == 0.0f && qt.position.y == 0.0f && qt.position.z == 0.0f)
        return false;
    std::string label = qt.name;
    std::string q = game::GetTrackedQuestName();
    if (!q.empty()) label = q + ": " + qt.name;
    StartTo(qt.position, label, qt.refr, qt.refid);
    g_follow_quest = true;          // StartTo cleared it
    return true;
}

void Stop()
{
    // The player pressing the stop key means STOP, even when our own state
    // machine already believes the walk is over — and especially then, because
    // "the mod says it stopped and I am still walking" is exactly the case
    // where the two disagree. StopWalking returns early when it thinks it is
    // idle, so the engine-side stop goes first and unconditionally.
    mover::Clear();
    ReleaseKeysHard();
    if (g_ub.phase >= 2) poll::StopAimTrack();
    g_ub = {};                        // no going on by itself after a stop
    StopWalking(strings::T("Zatrzymano.", "Stopped."));
}

namespace {
// Switch to the objective's current marker if it has moved meaningfully. Runs a
// full StartTo so the new target gets fresh cross-worldspace routing — the new
// marker may well be in another cell. Returns true if we retargeted (the caller
// should end the tick; the state was just rebuilt).
// A person walks off while we walk to them (a settler about their business,
// Dogmeat): the walk follows them, not the spot they stood on when it began.
// Their live position is read twice a second; once they are a few hundred
// units from it the route is worked out again, quietly. Not on the way to a
// far door, a leg of a long walk or a spot to stand on - those are places.
float g_follow_timer = 0.0f;

void FollowMovingTarget(float dt)
{
    if (!g_target_refr || !g_target_form || OnLegs() || g_far_door || g_cross || g_precise)
        return;
    if ((g_follow_timer -= dt) > 0.0f) return;
    g_follow_timer = 0.5f;
    game::Vec3 now{};
    if (!game::GetRefPosition(g_target_refr, g_target_form, &now)) return;
    now.x += g_target_off.x;              // where its model is, as when the walk began
    now.y += g_target_off.y;
    // Gone through a door (into a house): the position is now in that
    // place's coordinates, and a route here to it would go nowhere. The walk
    // follows them through the door.
    if (!game::TargetSharesPlayerSpace(g_target_refr)) {
        const uint32_t ts = game::RefSpaceId(g_target_refr), ps = game::PlayerSpaceId();
        if (ts && ps && ts != ps) {
            F3A_INFO("autowalk: '%s' went into another place - following through the door",
                     g_target_name.c_str());
            g_target_pos = now;
            g_best_dist  = 1e9f;
            g_noimprove  = 0;
            BeginCross();
        }
        return;
    }
    const float dx = now.x - g_target_pos.x, dy = now.y - g_target_pos.y,
                dz = now.z - g_target_pos.z;
    if (dx * dx + dy * dy + dz * dz < 250.0f * 250.0f) return;
    // A rebuild is not allowed yet: keep the old spot, so the move is still
    // seen next time and the route is worked out then. Taking the new spot
    // now left the route on the old one until they moved another 250 units.
    if (g_rebuild_cooldown > 0.0f) return;
    F3A_INFO("autowalk: '%s' moved %.0f units - following", g_target_name.c_str(),
             std::sqrt(dx * dx + dy * dy + dz * dz));
    g_target_pos = now;
    g_best_dist = 1e9f;        // the target moved: nearness counts afresh
    g_noimprove = 0;
    RebuildPath(nullptr);
}

bool FollowQuestRetarget()
{
    if (!g_follow_quest) return false;
    auto qt = game::GetCurrentQuestTarget();
    if (!qt.valid) return false;
    if (qt.position.x == 0.0f && qt.position.y == 0.0f && qt.position.z == 0.0f)
        return false;
    // Against where the MARKER was, not where we are walking: a walk to a
    // spot near the marked person goes somewhere else on purpose.
    float dx = qt.position.x - g_marked_pos.x;
    float dy = qt.position.y - g_marked_pos.y;
    float dz = qt.position.z - g_marked_pos.z;
    if (dx * dx + dy * dy + dz * dz <= 200.0f * 200.0f) return false;  // same marker
    // The same person, walking: not a new objective. FollowMovingTarget keeps
    // the walk on them; restarting here said "objective changed" every few
    // steps they took.
    if (qt.refr && qt.refr == TargetRefr() && qt.refid == TargetFormId()) {
        g_marked_pos = qt.position;
        return false;
    }

    std::string label = qt.name;
    std::string q = game::GetTrackedQuestName();
    if (!q.empty()) label = q + ": " + qt.name;
    tolk::Speak(strings::T("Cel zadania zmieniony.", "Quest objective changed."),
                tolk::Priority::System, true);
    StartTo(qt.position, label, qt.refr, qt.refid);
    g_follow_quest = true;
    return true;
}
} // namespace

namespace {
// The player ended the walk (a movement key, a menu): a walk to a switch ends
// with it - no crosshair on the switch, no "press E" afterwards.
void PlayerEndedWalk(const char* reason)
{
    if (g_ub.phase == 1) {
        F3A_INFO("autowalk: the walk to the switch '%s' was ended by the player - letting it go",
                 g_ub.open_name.c_str());
        g_ub = {};
    }
    StopWalking(reason);
}
} // namespace

namespace {
// A walk that gives up, stuck: the teleport is there for that, and the
// player was not told (a friend wedged in a ruin in the Minefield heard
// "stuck" three times, with Moira 85000 units away - 2026-11-03). Not for
// a mine, which the teleport refuses.
// Out of a pocket off the walkable mesh: the inside of a ruin, a gap among
// rubble. Neither route-finder works from there - the game's answers "no
// route" (the player is not on its mesh), ours starts from the nearest
// triangle, on the far side of a wall - and a friend in the Minefield ruins
// heard "stuck" three times over (2026-11-03: 105 units from the nearest
// triangle). The way in is the way out: back along this walk's own trail to
// the last point of it that is on the mesh, then a new route from there.
// Once per walk, and only from off the mesh.
bool BeginBacktrack()
{
    if (g_backtracked || g_trail.size() < 2) return false;
    const auto here = game::GetPlayerPosition();
    std::vector<game::Vec3> pts(g_trail);
    pts.push_back(here);
    const std::vector<bool> on = navmesh::OnMesh(pts, 90.0f);
    if (on.size() != pts.size() || on.back()) return false;    // no mesh, or on it
    for (size_t i = g_trail.size(); i-- > 0;) {
        if (!on[i] || Dist2D(g_trail[i], here) < 120.0f) continue;
        std::vector<game::Vec3> back(g_trail.rbegin(), g_trail.rbegin() + (g_trail.size() - i));
        F3A_INFO("autowalk: off the walkable mesh at (%.0f,%.0f,%.0f) - back along %u trail point(s) "
                 "to (%.0f,%.0f,%.0f)", here.x, here.y, here.z, (unsigned)back.size(),
                 g_trail[i].x, g_trail[i].y, g_trail[i].z);
        g_waypoints = std::move(back);
        g_wp_index = 0;
        g_have_path = true;
        g_route_engine = false;
        g_route_partial = false;
        g_backtracked = g_backtracking = true;
        g_stall_spots.clear();
        g_stuck_count = 0;
        g_probe_route_left = -1.0f;
        tolk::Speak(strings::T("Utknąłem poza przejściem. Wracam po swoich śladach.",
                               "Stuck off the way. Going back the way I came."),
                    tolk::Priority::Ui, false);
        return true;
    }
    F3A_INFO("autowalk: off the walkable mesh at (%.0f,%.0f,%.0f), no trail point on it to go back to",
             here.x, here.y, here.z);
    return false;
}

std::string TeleportHint()
{
    if (!g_target_refr || g_target_mine) return {};
    return " " + hotkeys::KeyText(config::Get().hotkeys.teleport) +
           strings::T(" przeniesie cię tam.", " takes you there.");
}

// Mines. A frag mine goes off 3 s after anyone comes within 100 units of it,
// 100 damage over 192 units (Fallout3.esm: MineFragProjectile and its
// explosion). A friend walking to the Minefield playground died twice
// (log 2026-11-02) - the walk led him on, and the scanner did not even list
// the mines. Every 0.3 s on a walk: the armed mines within 900 units are
// remembered (our own route keeps off them, the engine's is not taken past
// them), and the walk stops - saying where - when the player is within 180
// units of one, or the next 450 units of the route pass within 140 of one.
// End disarms a mine without going nearer.
DWORD g_mine_check_at = 0;

bool RouteAheadPasses(const game::Vec3& m, float ahead, float within)
{
    if (!g_have_path || g_wp_index >= g_waypoints.size()) return false;
    game::Vec3 prev = game::GetPlayerPosition();
    float run = 0.0f;
    for (size_t i = g_wp_index; i < g_waypoints.size() && run < ahead; ++i) {
        const game::Vec3& p = g_waypoints[i];
        if (std::fabs(m.z - p.z) < 250.0f && SegDist2D(m, prev, p) < within) return true;
        run += std::hypot(p.x - prev.x, p.y - prev.y);
        prev = p;
    }
    return false;
}

bool MineCheck()
{
    const DWORD now = GetTickCount();
    if ((LONG)(now - g_mine_check_at) < 300) return false;
    g_mine_check_at = now;
    const uint32_t sp = game::PlayerSpaceId();
    if (sp != g_mine_space) { g_mine_avoid.clear(); g_mine_space = sp; }
    std::vector<game::WorldEntity> mines;
    game::FindArmedMines(900.0f, &mines);
    {
        // A mine disarmed since it was seen: no longer one the route passes.
        const auto p0 = game::GetPlayerPosition();
        g_mine_avoid.erase(std::remove_if(g_mine_avoid.begin(), g_mine_avoid.end(),
            [&](const game::Vec3& a) {
                const float dx = a.x - p0.x, dy = a.y - p0.y, dz = a.z - p0.z;
                if (!(dx * dx + dy * dy + dz * dz < 850.0f * 850.0f)) return false;
                for (const auto& m : mines)
                    if (std::fabs(a.x - m.position.x) < 16.0f && std::fabs(a.y - m.position.y) < 16.0f)
                        return false;
                return true;
            }), g_mine_avoid.end());
    }
    if (mines.empty()) return false;
    for (const auto& m : mines) {
        bool known = false;
        for (const auto& a : g_mine_avoid)
            if (std::fabs(a.x - m.position.x) < 16.0f && std::fabs(a.y - m.position.y) < 16.0f) known = true;
        if (known || g_mine_avoid.size() >= 256) continue;
        g_mine_avoid.push_back(m.position);       // seen: logged once
        F3A_INFO("autowalk: armed mine '%s' %08X at (%.0f,%.0f,%.0f)", m.name.c_str(),
                 (unsigned)m.form_id, m.position.x, m.position.y, m.position.z);
    }
    const auto pp = game::GetPlayerPosition();
    for (const auto& m : mines) {
        if (g_target_mine && m.form_id == g_target_form) continue;   // walking to disarm it
        if (std::fabs(m.position.z - pp.z) > 250.0f) continue;      // another level
        const float d = std::hypot(m.position.x - pp.x, m.position.y - pp.y);
        if (!(d < 180.0f) && !RouteAheadPasses(m.position, 450.0f, 140.0f)) continue;
        const auto b = game::ComputeBearing(pp, game::GetPlayerYaw(), m.position);
        const std::string say =
            strings::T("Uzbrojona mina na drodze: ", "An armed mine in the way: ") + m.name + ", " +
            strings::FormatDistance(b.distance) + ", " + strings::ClockDirection(b.relative_yaw) +
            strings::T(". Chodzenie zatrzymane. ", ". Walk stopped. ") +
            hotkeys::KeyText(config::Get().hotkeys.activate_target) +
            strings::T(" ją rozbroi.", " disarms it.");
        F3A_INFO("autowalk: armed mine %08X %.0f units off, the route passes it - stopping",
                 (unsigned)m.form_id, d);
        StopWalking(say.c_str());
        return true;
    }
    return false;
}
} // namespace

void Tick(float dt)
{
    TickUnblock();                    // a switch to press, a lock to pick: walking or not
    if (g_state == State::Idle) return;
    // The walk moves only at the game's own speed; when that cannot be read
    // there is nothing else to walk at.
    // A movement key: the game dropped its auto-move, the player took over.
    if (mover::UserTookOver()) {
        // Said with the reason: a walk that ends on its own sounded like a
        // fault (log 2026-11-02, "movement randomly dropped").
        PlayerEndedWalk(strings::T("Zatrzymano: klawisz ruchu.", "Stopped: a movement key."));
        return;
    }
    // Dead: the death is said (poll::PollPlayerLife); the walk only ends.
    if (poll::PlayerDead()) {
        StopWalking(nullptr);
        return;
    }
    // Hurt on the way - shot, bitten, a mine, fire: the walk does not lead on
    // into it. A friend's walk kept going while something killed him, twice
    // (log 2026-11-02); the player decides what next.
    if (const DWORD hurt = poll::PlayerHurtAt(); hurt && (LONG)(hurt - g_walk_since) > 0) {
        StopWalking(strings::T("Tracisz zdrowie. Chodzenie zatrzymane.",
                               "You are losing health. Walk stopped."));
        return;
    }
    if (mover::SpeedUnreadable()) {
        StopWalking(strings::T("Nie mogę odczytać prędkości chodu z gry. Chodzenie zatrzymane.",
                               "I can't read the game's walking speed. Walk stopped."));
        return;
    }
    // A teleport (a travel leg) is still settling: the walk waits, standing,
    // and goes on once the place round the player is there.
    if (game::WorldSettling()) { mover::Clear(); return; }

    // Any menu (other than the HUD) or leaving gameplay cancels the walk —
    // EXCEPT while crossing worldspaces, where a load screen (gameplay briefly
    // inactive, a LoadingMenu on top) is exactly what we triggered by walking
    // through a door. Wait it out instead of aborting the trip; the post-load
    // wait timer in TickCross only ticks down once gameplay resumes.
    // Note the mover::Clear() on the cross-worldspace paths. The TRIP stays
    // alive across a load screen, but the walking must not: the mover keeps
    // pushing toward whatever goal it was last given, and after a load that goal
    // is a stale position in the worldspace we just left — which is how the
    // player ended up strolling off on their own with no walk apparently
    // running. Steering re-states the goal as soon as the walk resumes.
    if (!poll::IsGameplayActive()) {
        if (g_cross) { mover::Clear(); return; }   // loading between cells
        PlayerEndedWalk(nullptr);
        return;
    }
    auto active = menu::ActiveMenu();
    if (active != menu::Id::None && active != menu::Id::HUDMain) {
        // Only the load a door of ours triggers keeps a crossing alive. Any
        // other menu (Pip-Boy, a lockpick screen at a locked door, pause)
        // ends it, as it ends an ordinary walk — before, the crossing waited
        // under it and walked off on its own the moment it closed.
        if (g_cross && (active == menu::Id::Loading || g_cross_wait > 0.0f)) {
            mover::Clear();
            return;
        }
        PlayerEndedWalk(nullptr);
        return;
    }

    if (PlayerMoveKeyPressed()) {
        PlayerEndedWalk(strings::T("Zatrzymano: klawisz ruchu.", "Stopped: a movement key."));
        return;
    }

    // Release a recovery-jump once its brief hold elapses (both modes use it).
    if (g_kjump) { g_jump_timer -= dt; if (g_jump_timer <= 0.0f) SetJump(false); }

    // A door we opened is still swinging: stand still until it is out of the way.
    if (DoorHoldTick(dt)) return;

    // Quest walks follow the LIVE objective: if it advanced (or another quest
    // took the tracked slot), switch targets mid-walk instead of marching to a
    // marker that no longer matters.
    if (FollowQuestRetarget()) return;
    FollowMovingTarget(dt);

    // Waiting for the engine's route (start of a walk, the next leg of a long
    // one, a door in cross mode): stand for a moment rather than set off along
    // a route that is about to be replaced. If it is slow, ours takes over —
    // and its answer is still adopted when it comes.
    if (g_engine_wait > 0.0f) {
        AdoptEngineRoute();                  // clears g_engine_wait on an answer
        if (g_state == State::Idle) return;  // a locked door with no way round
        if (g_engine_wait > 0.0f) {
            g_engine_wait -= dt;
            g_probe_timer = 0.0f;            // standing on purpose is no stall
            g_probe_pos   = game::GetPlayerPosition();
            g_probe_route_left = -1.0f;   // a new walk / leg: the route base starts afresh
            if (g_engine_wait > 0.0f) return;
            F3A_INFO("autowalk: the engine has not answered yet - %s",
                     g_have_path ? "walking our own route meanwhile" : "no route yet");
        }
    }

    // Locked doors to avoid are points in one place's coordinates: in the
    // next place they would wall off whatever happens to lie there.
    {
        uint32_t sp = game::PlayerSpaceId();
        if (sp != 0 && sp != g_avoid_space) {
            if (!g_avoid.empty())
                F3A_INFO("autowalk: a new place - forgetting %u avoided door(s)",
                         (unsigned)g_avoid.size());
            g_avoid.clear();
            g_lockdoor_said.clear();
            g_avoid_space = sp;
            g_walkgraph_tried = false;          // a new place: the graph may help again
        }
    }
    if (MineCheck()) return;                     // an armed mine ahead: stopped
    TakeDetour();                                // a way round an obstacle, when answered
    // The trail: where this walk has been (BeginBacktrack).
    if (!g_cross && !g_backtracking) {
        const auto pp = game::GetPlayerPosition();
        if (g_trail.empty() || Dist2D(g_trail.back(), pp) >= 40.0f ||
            std::fabs(g_trail.back().z - pp.z) >= 60.0f) {
            if (g_trail.size() >= 96) g_trail.erase(g_trail.begin(), g_trail.begin() + 32);
            g_trail.push_back(pp);
        }
    }

    // Cross-worldspace routing runs its own steering (walk to a door, pass
    // through, re-evaluate) instead of the straight-line/navmesh walk below.
    if (g_cross) { TickCross(dt); return; }

    float dist = DistanceToTarget();                       // horizontal only
    float dz   = TargetDz();
    bool  sameFloor = std::fabs(dz) <= kFloorDelta;

    // A spot to stand on: only the spot counts — none of the arm's-length or
    // "in the area" endings below, which are exactly what left the player
    // beside Dad instead of in the photo box.
    if (g_precise) {
        if (dist <= kSpotArrive && sameFloor) {
            ArriveOnSpot();
            return;
        }
    }

    // Arrival requires being on the SAME floor too — DistanceToTarget is 2D, so
    // without this we'd falsely "arrive" while standing directly under/over a
    // target on another floor.
    if (!g_precise && dist <= (g_target_mine ? kMineArrive : kArriveDist) && sameFloor) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), strings::T("Dotarłeś: %s", "Arrived: %s"),
                      g_target_name.c_str());
        Arrive(buf);
        return;
    }

    // A quest marker ends the walk at arm's length of the AREA, always.
    // Markers are placed for the map, not for walking into: this one sits on a
    // rifle range you are meant to shoot from, and the walk kept shuffling
    // around it long after the player was standing exactly where the game
    // wanted them. Unconditional on purpose — no floor test, no path test.
    if (!g_precise && !g_far_door && g_follow_quest && config::Get().quest_arrive_dist > 0 &&
        dist <= (float)config::Get().quest_arrive_dist) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), strings::T("Jesteś w rejonie celu: %s",
                                                   "You're in the target area: %s"),
                      g_target_name.c_str());
        Arrive(buf);
        return;
    }

    // ...and the backstop, which does not care about the floor.
    if (!g_precise && dist <= kNearArrive) {
        g_close_timer += dt;
        if (g_close_timer >= kCloseArriveSecs) {
            // Right under (or over) the target, a floor away: under Arefu's
            // deck this is not arriving. The walk graph knows the way up.
            if (!sameFloor && TryWalkGraph()) { g_close_timer = 0.0f; return; }
            // A roof or a ledge reached only through the building under it:
            // the way is through its doors, not "here".
            if (!sameFloor && DifferentAreas(game::GetPlayerPosition(), g_target_pos) &&
                worlddoors::Loaded() && !g_cross && DoorChainHere()) {
                F3A_INFO("autowalk: under the target, which is on a part of this place "
                         "reached through doors - crossing");
                g_close_timer = 0.0f;
                BeginCross();
                return;
            }
            char buf[192];
            std::snprintf(buf, sizeof(buf), strings::T("Jesteś przy celu: %s", "You're at the target: %s"),
                          g_target_name.c_str());
            Arrive(buf);
            return;
        }
    } else {
        g_close_timer = 0.0f;
    }

    // The route is walked to its end, the target is close and on this floor,
    // only not reachable itself: the end of the route is as close as walking
    // gets. Going on at the target from here walked into the desk the
    // Overseer's terminal stands on and circled it. At the end, not only past
    // its last point: that counts as passed a little before it, and on a long
    // last leg "a little" is a couple of hundred units short of a target the
    // route does reach.
    auto routeEndNear = [&]() {
        const auto& e = g_waypoints.back();
        const auto pp = game::GetPlayerPosition();
        const float ex = e.x - pp.x, ey = e.y - pp.y;
        return std::sqrt(ex * ex + ey * ey) <= 2.0f * WaypointRadius();
    };
    if (!g_precise && !OnLegs() && !g_far_door && g_engine_wait <= 0.0f && !g_route_partial &&
        g_have_path && !g_waypoints.empty() && g_wp_index >= g_waypoints.size() &&
        sameFloor && dist <= kTerminusArrive && routeEndNear()) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), strings::T("Jesteś przy celu: %s", "You're at the target: %s"),
                      g_target_name.c_str());
        F3A_INFO("autowalk: the route ends %.0f units from the target - as close as walking gets", dist);
        Arrive(buf);
        return;
    }

    // Different floor and no path yet: DON'T bail — go anyway. Keep walking and
    // retry BuildPath as we move; once we reach the stairs / a connected mesh
    // region the path is found and handles the height. Warn once so the player
    // knows why it's wandering. Stuck-detection below gives up gracefully if the
    // target is truly unreachable on foot.
    if (!g_have_path) {
        g_path_retry_timer += dt;
        if (g_path_retry_timer >= kPathRetryEvery) {
            g_path_retry_timer = 0.0f;
            g_waypoints.clear(); g_wp_index = 0;
            if (BuildOwnPath(LegGoal(), g_waypoints)) {
                g_have_path = true;
                g_route_engine  = false;
                g_route_partial = false;
                SnapToRoute();
                g_last_probe_dist = ProgressDistance();   // fresh base for the new route
                tolk::Speak(strings::T("Trasa wyznaczona.", "Route found."),
                        tolk::Priority::Background, false);
            }
            // And the engine again, unless it is already working on one or
            // has one ready (asking again would throw that away).
            const int st = mover::EnginePathState();
            if (st != 1 && st != 2) RequestEngineRoute();
        }
        if (!g_floor_warned && !sameFloor) {
            g_floor_warned = true;
            tolk::Speak(dz > 0 ? strings::T("Cel wyżej — szukam drogi po schodach.",
                                            "Target is above — looking for stairs.")
                               : strings::T("Cel niżej — szukam drogi po schodach.",
                                            "Target is below — looking for stairs."),
                        tolk::Priority::Background, false);
        }
    }

    AdoptEngineRoute();
    if (g_state == State::Idle) return;     // it found a locked door it cannot pass
    AdvanceWaypoints();
    if (g_backtracking && (g_wp_index >= g_waypoints.size() || g_route_engine)) {
        g_backtracking = false;
        g_stall_spots.clear();
        F3A_INFO("autowalk: back on the walkable mesh - a new route from here");
        if (!g_route_engine)
            RebuildPath(strings::T("Wróciłem na przejście. Przeliczam trasę.",
                                   "Back on the way. Recalculating the route."));
        return;
    }
    if (CheckRouteForSwitched()) return;    // a door on the way only its switch opens
    TickDrops();

    // On a long walk: at a leg's point (or at the end of the route to it,
    // near enough) — on to the next leg.
    if (OnLegs()) {
        bool routeDone = g_have_path && g_wp_index >= g_waypoints.size();
        float ld = ProgressDistance();
        bool level = LegLevelOk(g_legs[g_leg], game::GetPlayerPosition());
        if (level && (ld <= kLegArrive || (routeDone && ld <= 3.0f * kLegArrive))) {
            g_leg_skips = 0;
            NextLeg();
            return;
        }
    }

    // The engine's route ended short of the target — it routes only as far as
    // the navmesh it has loaded. Ask for the next leg from here, as the FNV mod
    // does, while each leg still gains real ground; otherwise walk ours.
    if (g_route_engine && g_route_partial && g_have_path &&
        g_wp_index >= g_waypoints.size()) {
        g_route_partial = false;
        float gain = g_leg_start_dist - DistanceToRouteGoal();
        if (OnLegs() && gain <= kLegMinGain) {
            // A road point the engine cannot quite reach (inside a ruin, on
            // the far side of a fence): as the FNV mod does, skip it — a few
            // in a row at most — rather than give up on the engine for the
            // rest of a long walk.
            if (++g_leg_skips <= 3) {
                F3A_INFO("autowalk: leg %u gained only %.0f - skipping its point",
                         (unsigned)g_leg, gain);
                NextLeg();
                return;
            }
        }
        if (gain > kLegMinGain && g_route_legs < kMaxRouteLegs && RequestEngineRoute()) {
            ++g_route_legs;
            F3A_INFO("autowalk: engine leg %d ended short (gained %.0f) - asking for the next",
                     g_route_legs, gain);
            mover::Clear();
            g_engine_wait = kEngineWaitSecs;
            return;
        }
        F3A_INFO("autowalk: engine leg ended short and gained %.0f - our own route from here",
                 gain);
        g_engine_given_up = true;
        g_route_engine    = false;
        if (!RebuildPath(nullptr)) {
            if (TryWalkGraph()) return;
            // On a long walk this is one leg's point, not the goal: skip it,
            // a few in a row at most.
            if (OnLegs() && g_leg_skips < 3) {
                ++g_leg_skips;
                F3A_INFO("autowalk: no way on to leg %u's point - skipping it", (unsigned)g_leg);
                NextLeg();
                return;
            }
            // Thousands of units out (a long walk, the way to a far door):
            // "as close as walking gets" would be a lie — and on the way to a
            // far door, "arriving" would go looking for the door right here.
            if (OnLegs() || g_far_door) {
                std::string say = strings::T("Nie mogę iść dalej w stronę: ",
                                             "I can't go any further towards: ") +
                                  g_target_name + ".";
                StopWalking(say.c_str());
                return;
            }
            // Neither the engine nor our mesh goes any further: this is as
            // close as walking gets — a rifle-range target behind its
            // counter, a marker on a roof. Stop here and face it (the FNV
            // mod's "closest reachable point"), instead of pushing on into
            // the counter. Not beside a spot: that is steered onto below.
            if (!g_precise) {
                char buf[192];
                std::snprintf(buf, sizeof(buf), strings::T("Bliżej nie dojdę: %s.", "This is as close as I can get: %s."), g_target_name.c_str());
                Arrive(buf);
                return;
            }
        }
    }

    // The route has been walked to its end and the target is a floor up or
    // down from here - a balcony, a ledge, the level below. Heading straight
    // for it now walks off the edge (the FNV mod's FINAL_LEG_MAX_DROP guard),
    // so stop at the route's end and face it.
    if (g_have_path && !g_waypoints.empty() && g_wp_index >= g_waypoints.size() &&
        !OnLegs() && !g_far_door && !g_precise && !g_cross && g_engine_wait <= 0.0f &&
        std::fabs(TargetDz()) > kFloorDelta) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), strings::T("Bliżej nie dojdę: %s.", "This is as close as I can get: %s."), g_target_name.c_str());
        F3A_INFO("autowalk: route walked to its end, target %.0f units up/down - stopping",
                 TargetDz());
        Arrive(buf);
        return;
    }

    // The engine says there is no route, our mesh has none either, and the
    // target is close: it is out of reach from here (behind a counter, up on
    // a ledge). Stop and face it rather than walk at it in a straight line.
    if (g_engine_said_none) {
        g_engine_said_none = false;
        // No way at all, and a shut door a switch opens lies between: that is
        // why. The switch first, instead of walking at the target blind.
        if (!g_have_path && !OnLegs() && !g_far_door) {
            game::SwitchedRef sw;
            if (SwitchedDoorBetween(g_target_pos, &sw) && StartUnblock(sw)) return;
        }
        if (!g_have_path && TryWalkGraph()) return;
        if (!g_have_path && !OnLegs() && !g_far_door && !g_precise &&
            DistanceToTarget() <= 600.0f) {
            char buf[192];
            std::snprintf(buf, sizeof(buf), strings::T("Bliżej nie dojdę: %s.", "This is as close as I can get: %s."), g_target_name.c_str());
            Arrive(buf);
            return;
        }
    }

    // Lost the route? Far from the waypoint we are meant to be heading for —
    // pushed aside, slid down a slope, went round something the long way —
    // then the old route starts from somewhere we no longer are. Work out a
    // new one from here, and say so.
    if (g_rebuild_cooldown > 0.0f) g_rebuild_cooldown -= dt;
    if (g_have_path && g_wp_index < g_waypoints.size() && g_rebuild_cooldown <= 0.0f &&
        g_recover_timer <= 0.0f) {
        // Off the LEG being walked (previous waypoint -> current one), not
        // merely far from the next point: the engine's routes have long legs,
        // and on one of those the next point is far away by design — which
        // set this off over and over on a walk that was going fine.
        auto pp = game::GetPlayerPosition();
        const auto& w = g_waypoints[g_wp_index];
        const auto& a = g_wp_index > 0 ? g_waypoints[g_wp_index - 1] : w;
        float sx = w.x - a.x, sy = w.y - a.y;
        float len2 = sx * sx + sy * sy;
        float t = len2 > 1.0f ? ((pp.x - a.x) * sx + (pp.y - a.y) * sy) / len2 : 1.0f;
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        float dx = a.x + t * sx - pp.x, dy = a.y + t * sy - pp.y;
        if (std::sqrt(dx * dx + dy * dy) > kLostDist) {
            // Said once per episode; a second rebuild in a row is silent.
            if (!RebuildPath(g_lost_said ? nullptr
                                         : strings::T("Zgubiłem trasę, przeliczam.",
                                                      "Lost the route, recalculating.")))
                g_rebuild_cooldown = kRebuildEvery;   // try again in a moment
            g_lost_said = true;
        } else {
            g_lost_said = false;
        }
    }

    if (g_recover_timer > 0.0f) {
        // Recovery: strafe sideways to slip past the obstacle. On the first few
        // stalls push FORWARD+strafe; once we've stalled repeatedly (wedged into
        // a corner/rock in open terrain), REVERSE+strafe to back out first, then
        // steer around next window.
        bool backOut = (g_stuck_count >= 2);
        if (config::Get().native_walk)
            SidestepNative(g_recover_dir, CurrentGoal(), backOut);
        else
            Move(!backOut, g_recover_dir < 0, backOut, g_recover_dir > 0);
        g_recover_timer -= dt;
        if (g_recover_timer <= 0.0f) {
            // A fresh base for every measure, and a whole window from here:
            // the sidestep itself is no progress. Counted as progress, it
            // reset the stall count after every sidestep, and a walk wedged
            // against something the navmesh does not know sidestepped back
            // and forth for ever instead of saying it is stuck.
            g_last_probe_dist = ProgressDistance();
            g_probe_pos       = game::GetPlayerPosition();
            if (g_have_path && !g_waypoints.empty()) {
                g_probe_route_left = RouteLeft();
                g_probe_route_size = g_waypoints.size();
                g_probe_route_end  = g_waypoints.back();
            }
            g_probe_timer = 0.0f;
        }
    } else if (g_precise && dist <= kSpotApproach) {
        SteerOntoSpot();          // the last stretch, stopping ON the spot
    } else {
        SteerRoute();             // along the route, rounding its bends
    }

    // While a just-opened door swings, don't count us as stuck — keep walking
    // through. Reset the progress base when the grace ends.
    if (g_door_cooldown > 0.0f) {
        g_door_cooldown -= dt;
        if (g_door_cooldown <= 0.0f) g_last_probe_dist = ProgressDistance();
    }

    // Stuck detection: measure PROGRESS TOWARD THE TARGET over the window. If we
    // didn't get meaningfully closer — blocked, or spinning in place near an
    // unreachable marker — treat as stuck: open a door, strafe around, give up.
    g_probe_timer += dt;
    if (g_probe_timer >= kProbeEvery) {
        g_probe_timer = 0.0f;
        // Circling: close to the target, no nearer for three probes, and the
        // route left is no detour (a detour may lead away for a while). The
        // walk has got as close as it will; pacing round it is no answer.
        {
            const float dd = DistanceToTarget();
            const bool shortWay = !g_have_path || g_wp_index >= g_waypoints.size() ||
                                  RouteLeft() <= dd + 150.0f;
            if (dd < g_best_dist - kMinProgress) {
                g_best_dist = dd;
                g_noimprove = 0;
            } else if (!g_precise && !OnLegs() && !g_far_door && sameFloor && shortWay &&
                       g_best_dist < kOrbitRadius && g_door_cooldown <= 0.0f) {
                if (++g_noimprove >= kOrbitProbesWalk) {
                    F3A_INFO("autowalk: no nearer than %.0f for %d probes - stopping there",
                             g_best_dist, g_noimprove);
                    char buf[192];
                    std::snprintf(buf, sizeof(buf), strings::T("Bliżej nie dojdę: %s.", "This is as close as I can get: %s."),
                                  g_target_name.c_str());
                    Arrive(buf);
                    return;
                }
            } else {
                // Not closing in (a detour, another floor): the nearest so
                // far counts from here. Kept, a pass by the target through a
                // wall made the whole approach after the detour look like no
                // progress, and the walk stopped short of it.
                g_noimprove = 0;
                g_best_dist = dd;
            }
        }
        // "Trying to move" covers BOTH drives: keys held, or the engine mover
        // being steered. Testing only the keys meant that under native walking
        // the probe never ran — so a walk that could not quite reach its target
        // was never recognised as arrived-or-stuck, and just pushed forever.
        bool driving = g_forward_down || mover::Active();
        auto ppNow = game::GetPlayerPosition();
        float mvx = ppNow.x - g_probe_pos.x, mvy = ppNow.y - g_probe_pos.y;
        g_probe_pos = ppNow;
        const bool onEngineRoute = g_route_engine && g_have_path &&
                                   g_wp_index < g_waypoints.size();
        const bool onOwnRoute = !g_route_engine && g_have_path &&
                                g_wp_index < g_waypoints.size();
        // Our own route: how much of it was walked since the last probe.
        // Measured every window, so the base is never stale.
        bool  routeMeasured = false;
        float routeGain = 0.0f;
        if (onOwnRoute) {
            const float left = RouteLeft();
            const auto& end = g_waypoints.back();
            routeMeasured = g_probe_route_left >= 0.0f &&
                            g_probe_route_size == g_waypoints.size() &&
                            end.x == g_probe_route_end.x && end.y == g_probe_route_end.y;
            routeGain = routeMeasured ? g_probe_route_left - left : 0.0f;
            g_probe_route_left = left;
            g_probe_route_size = g_waypoints.size();
            g_probe_route_end  = end;
        } else {
            g_probe_route_left = -1.0f;
        }
        if (g_recover_timer <= 0.0f && driving && g_door_cooldown <= 0.0f) {
            float pdist = ProgressDistance();            // the leg's point on a long walk
            float progress = g_last_probe_dist - pdist;  // + = got closer
            g_last_probe_dist = pdist;
            // The engine's route may lead away from the target first (round a
            // wall, down a corridor); there a stall means NOT MOVING, as in the
            // FNV mod — measured as distance covered, not distance gained.
            if (onEngineRoute) progress = std::sqrt(mvx * mvx + mvy * mvy);
            // Ours too may lead away for a while: walking along it is progress.
            // A route new this window is not judged yet - neither way: taking
            // it for progress cleared the stall count after every rebuild.
            const bool judged = !onOwnRoute || routeMeasured;
            if (onOwnRoute && routeMeasured) progress = std::max(progress, routeGain);
            if (!judged) {
                // no verdict this window
            } else if (progress < kMinProgress) {
                // Stalled right next to the target → we've effectively arrived
                // (the exact origin may be unreachable). Announce arrival, not
                // an obstacle — fixes "doszedł, ale się nie zatrzymał".
                if (!g_precise && dist <= kNearArrive && sameFloor) {
                    char buf[192];
                    std::snprintf(buf, sizeof(buf), strings::T("Jesteś przy celu: %s", "You're at the target: %s"),
                                  g_target_name.c_str());
                    Arrive(buf);
                    return;
                }
                // Stalled right beside a spot (someone stands on its edge):
                // that is as near as it gets, and sidestepping off it is worse.
                if (g_precise && dist <= kSpotStall && sameFloor) {
                    F3A_INFO("autowalk: stalled %.0f units from the spot - stopping there", dist);
                    ArriveOnSpot();
                    return;
                }
                // Something here that a switch opens (a secret door, the
                // Overseer's desk): off to the switch.
                {
                    game::SwitchedRef sw;
                    if (SwitchedBlockerHere(&sw) && StartUnblock(sw)) return;
                }
                // Held at the edge of a ledge the route drops from: that drop
                // is not there to take - banned, and a route without it.
                if (g_drop_watch_until &&
                    game::GetPlayerPosition().z > g_drop_watch_top - 0.6f * g_drop_watch_h &&
                    DropNotTaken("stalled at"))
                    return;
                // Blocked further out — a closed door is the usual culprit. Open
                // the nearest one and keep going before treating this as a real
                // obstacle. (No-op if it's the same door we already opened.)
                if (TryOpenBlockingDoor()) return;
                // On a long walk, a leg's point that cannot be reached (in a
                // rock, behind a fence) is skipped after the first try — a few
                // in a row at most — instead of ending the whole trip.
                if (OnLegs() && g_stuck_count >= 1 && g_leg_skips < 3) {
                    ++g_leg_skips;
                    F3A_INFO("autowalk: stuck on the way to leg %u's point - skipping it",
                             (unsigned)g_leg);
                    NextLeg();
                    return;
                }
                // On a navmesh path but wedged at this waypoint (e.g. off-mesh on
                // a rock, or an awkward corner) → SKIP to the next waypoint so one
                // bad hop doesn't stall the whole route. Changing the heading
                // often frees us; recovery/jump below still run as backup.
                // Not on the engine's route: its waypoints follow walls and
                // doorways, and skipping them cuts straight into one.
                if (!onEngineRoute && g_have_path && g_wp_index + 1 < g_waypoints.size()) {
                    // Escalate: the longer we've been wedged here, the further we
                    // skip ahead (capped) to find a heading PAST the obstacle
                    // cluster rather than re-hitting the same blocked waypoint.
                    // One point at a time: a route pulled taut has a point
                    // only at each bend, and skipping several cuts the bends
                    // straight through the walls they go round.
                    size_t skip = 1;
                    size_t ni = g_wp_index + skip;
                    g_wp_index = ni < g_waypoints.size() ? ni : g_waypoints.size() - 1;
                    g_last_probe_dist = ProgressDistance();
                    g_probe_route_left = RouteLeft();   // the skip itself is not progress
                }
                ++g_stuck_count;
                // Off the walkable mesh: back the way the walk came.
                if (BeginBacktrack()) return;
                bool personInWay = false;
                const std::string obstacle = DescribeObstacle(&personInWay);
                if (!personInWay) AskDetour();      // a chair on the route: round it
                // Back on the same spot a third time, after walking on from it
                // in between: no way on from here. Said and stopped, not
                // circled with new routes. Only the first stall of each go
                // counts - stalls in a row are the sidestepping's business
                // (kMaxStuck) - and never a person in the way, who walks off:
                // Jonas in the classroom door ended the walk to Mr Brotch
                // after eight seconds (log 2026-10-29).
                if (g_stuck_count == 1 && !personInWay) {
                    const auto here = game::GetPlayerPosition();
                    int n = 1;
                    for (const auto& s : g_stall_spots)
                        if (Dist2D(s, here) <= 200.0f && std::fabs(s.z - here.z) < 160.0f) ++n;
                    if (g_stall_spots.size() < 64) g_stall_spots.push_back(here);
                    if (n >= kStallsHere) {
                        F3A_INFO("autowalk: dead end - stalled %d times within 200 units, %s: %s",
                                 n, StallWhere().c_str(), obstacle.c_str());
                        std::string say = strings::T("Utknąłem kilka razy w tym samym miejscu. "
                                                     "Nie widzę drogi do: ",
                                                     "Stuck in the same place several times. "
                                                     "I can't see a way to: ") +
                                          g_target_name + "." + TeleportHint();
                        StopWalking(say.c_str());
                        return;
                    }
                }
                if (g_stuck_count >= kMaxStuck) {
                    const std::string say =
                        std::string(strings::T("Utknąłem. Spróbuj naprowadzania ręcznego.",
                                               "I'm stuck. Try walking with the guide beacon.")) +
                        TeleportHint();
                    StopWalking(say.c_str());
                    return;
                }
                // Wedged twice in a row: the route itself may be the problem
                // (a gap the navmesh claims is there). Work it out afresh from
                // here before more sidestepping.
                // On the engine's route at once (it repaths, as the FNV mod does).
                if (onEngineRoute) g_engine_distrust_until = GetTickCount() + 20000;
                if (g_stuck_count == (onEngineRoute ? 1 : 2) && g_rebuild_cooldown <= 0.0f)
                    RebuildPath(strings::T("Przeliczam trasę.", "Recalculating the route."));
                g_recover_dir   = -g_recover_dir;   // try the other side
                g_recover_timer = kRecoverSecs;
                TriggerJump();   // hop while strafing — frees ledges/lips/rubble
                F3A_INFO("autowalk: stalled %s: %s", StallWhere().c_str(), obstacle.c_str());
            } else {
                g_stuck_count = 0;                  // made progress — reset
            }
        }
        if (!driving) g_last_probe_dist = ProgressDistance();
    }
}

void Init()
{
    // Long walks: the road graphs and the world's load doors, both worked out
    // offline from the game's data (tools/generate_*). Without them walks still
    // work, only not to places far off.
    std::wstring dir = config::DataDir();
    if (!dir.empty()) {
        roadnet::LoadDir(dir);
        worlddoors::Load(dir + L"\\doors.dat");
        questobjs::Load(dir + L"\\questobjs.dat");     // for the scanner's quest objects
        noteseries::Load(dir + L"\\notes.dat");        // ...and the notes of a series still to find
        merchants::Load(dir + L"\\merchants.dat");     // for the scanner's merchants
        questgivers::Load(dir + L"\\givers.dat");      // ...and quest givers
        itemvalue::Load(dir + L"\\items.dat");         // which finds exploration names
    }
    F3A_INFO("AutoWalk module ready.");
}

void Shutdown()
{
    Move(false, false, false, false);   // never leave a movement key stuck down
    g_state = State::Idle;
}

} // namespace f3a::modules::autowalk
