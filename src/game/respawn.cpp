// respawn (on foot, single player): when Bond dies he comes back at a spot he stood on a few seconds earlier, with the
// health and armour he had there, instead of the mission failing. The level stays as it is: what was done stays done.
//
// The dead player's update 0xAC690 (the object in eax, from the player update 0xAD520 in its states 2 and 3) plays the
// death animation, then sets the mission's "Bond died" flag 0x1DF19A, which the mission's state machine 0x9C280 turns
// into the failed screen the next frame. Multiplayer (0x260018 set) takes the other branch: five seconds on it calls
// the respawn 0x9F0B0, which for a player (object type +0xDB 3, 0x12 dead) puts him alive at a spawn point. Here the
// flag is taken back as it is set and that respawn's player branch is done at the saved spot, without its spawn point
// pick and without its multiplayer loadout (0x9D5B0, whose 0xB6D30 empties the inventory): single player death
// (0xAC390) leaves the inventory alone, it only holsters the weapon (0xB9B90: obj [+0xB8]+0x54 keeps the one held).
// Death also raises the event 6 (0xCBCE0(6, 1): 0x29A180[6]), which the music director 0xCA620 turns into the death
// cue (the sound gone): taken back as it is raised (0xAC390 below). 0x1DF196 is put back at the respawn. The dead
// update hides every HUD element (0xB1A30): the HUD as it was at the death is put back.
//
// The actor (obj +0xBC): health +0x824 (set through 0xAC050, which updates the HUD), armour +0x840 (+0x844 beside it,
// cleared with it by 0x9F0B0), per ammo type a u16 from +0x114 (0x21 of them, 0xB6D30), per weapon from +0x15C a u16
// loaded and a byte owned (0x72 records of 0xC). The object: position +0x24 (copies at +0x30 and +0xA0), rotation +0x3C,
// state +0xD0 (0 placed, 1 alive, 2 dying, 3 dead), movement +0xD2 (0 standing, 4 crouched: 0xA9720), the death's
// frame +0xC8. Frames are counted at 0x1F65B4, [0x17C0F4] a second.
//
// A spot is saved each second Bond stands or crouches under his own control, has taken no damage for three seconds and
// is not in a menu. Bond comes back at the newest spot saved three seconds or more before he died (a fall or a grenade
// leaves the spots before it), else at the oldest kept. Ammo comes back to what he had there where he has less now;
// items picked up since are kept, so nothing the level needs is lost.
//
// Each spot also goes to position.dat beside the exe with the level's id: when the game is started again and the same
// level is the first one played, Bond is put back at that spot (moved, not revived) once he stands in it.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "app/app.h"
#include "common/nightfire.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

namespace {
using kernel::R32;
using kernel::W32;

constexpr uint32_t kMultiplayer = 0x260018, kFrame = 0x1F65B4, kFramesPerSecond = 0x17C0F4;
constexpr uint32_t kDiedFlag = 0x1DF19A, kDeadFlag = 0x1DF196, kScriptEvents = 0x29A180, kDeathEvent = 6;
constexpr uint32_t kCameras = 0x1F661C, kLevel = 0x1F658C;  // the level being played (code compares it with 0x070000xx ids)
// the object's
constexpr uint32_t kActor = 0xBC, kModel = 0xB8, kPos = 0x24, kPos2 = 0x30, kPos3 = 0xA0, kRot = 0x3C, kMatrix = 0x70,
                   kState = 0xD0, kMove = 0xD2, kType = 0xDB, kFlags = 0xCC, kDeathFrame = 0xC8, kLinks = 0xAC;
// the actor's
constexpr uint32_t kHealth = 0x824, kHealthShown = 0x848, kArmour = 0x840, kArmour2 = 0x844, kPitch = 0x838,
                   kHud = 0x770, kPlayerIndex = 0x8DE, kFrozen = 0x8DB;
constexpr uint32_t kAmmo = 0x114, kAmmoTypes = 0x21, kWeapons = 0x15C, kWeaponCount = 0x72, kWeaponSize = 0xC;
constexpr uint8_t kPlayer = 3, kNoWeapon = 0x47;
// the game's functions (cdecl)
constexpr uint32_t kSetHud = 0xB1A60, kSetPosture = 0xABEF0, kSetHealth = 0xAC050, kSetCamera = 0x240C0,
                   kSetState = 0xA9700, kSetMove = 0xA9720, kUpdateMatrix = 0x2CF10, kPlace = 0xAC7E0,
                   kRelink = 0x18690, kRelinkList = 0x294D0;

uint32_t F(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
float GetF(uint32_t va) {
    float f;
    std::memcpy(&f, &kernel::G<uint32_t>(va), 4);
    return f;
}

struct Spot {
    uint32_t frame;
    uint32_t pos[3], rot[3];
    float health, armour, armour2;
    uint16_t ammo[kAmmoTypes], loaded[kWeaponCount];
};
constexpr size_t kSpots = 8;
std::array<Spot, kSpots> g_spots;
size_t g_count = 0, g_next = 0;  // a ring: the newest at g_next - 1
uint32_t g_last_frame = 0, g_hurt_frame = 0, g_saved_frame = 0;
// position.dat beside the exe: the level and its newest spot, so a restart of the game can put Bond back there
struct Kept {
    uint32_t magic, level;
    Spot spot;
};
constexpr uint32_t kKeptMagic = 0x31534F50;  // "POS1"
// the HUD (actor +0x770): 0x16 elements of 0x20, each shown at +0x24 with its value at +0x22 (0xB1A60 sets both, the
// health and armour meter on the left among them); the single player dead update hides them all (0xB1A30)
constexpr uint32_t kHudElements = 0x16, kHudSize = 0x20;
uint8_t g_hud_shown[kHudElements];
uint16_t g_hud_value[kHudElements];
bool g_hud_kept = false;

bool g_restore = true;  // until the first level of this run is set up and Bond stands in it
float g_last_health = 0, g_last_armour = 0;

void Forget(uint32_t now) {
    g_count = g_next = 0;
    g_hurt_frame = g_saved_frame = g_last_frame = now;
}

void Save(uint32_t obj, uint32_t actor, uint32_t now) {
    Spot& s = g_spots[g_next];
    s.frame = now;
    for (int i = 0; i < 3; i++) s.pos[i] = R32(obj + kPos + 4 * i), s.rot[i] = R32(obj + kRot + 4 * i);
    s.health = GetF(actor + kHealth), s.armour = GetF(actor + kArmour), s.armour2 = GetF(actor + kArmour2);
    for (uint32_t i = 0; i < kAmmoTypes; i++) s.ammo[i] = kernel::G<uint16_t>(actor + kAmmo + 2 * i);
    for (uint32_t i = 0; i < kWeaponCount; i++) s.loaded[i] = kernel::G<uint16_t>(actor + kWeapons + kWeaponSize * i);
    g_next = (g_next + 1) % kSpots;
    if (g_count < kSpots) g_count++;
    Kept k{kKeptMagic, R32(kLevel), s};
    if (FILE* f = std::fopen((app::ExeDir() / "position.dat").string().c_str(), "wb")) {
        std::fwrite(&k, sizeof k, 1, f);
        std::fclose(f);
    }
}

bool LoadKept(Kept& k) {
    FILE* f = std::fopen((app::ExeDir() / "position.dat").string().c_str(), "rb");
    if (!f) return false;
    bool ok = std::fread(&k, sizeof k, 1, f) == 1 && k.magic == kKeptMagic;
    std::fclose(f);
    return ok;
}

// the newest spot saved `lag` frames or more before `when`, else the oldest
const Spot* Pick(uint32_t when, uint32_t lag) {
    if (!g_count) return nullptr;
    for (size_t k = 1; k <= g_count; k++) {
        const Spot& s = g_spots[(g_next + kSpots - k) % kSpots];
        if (when - s.frame >= lag) return &s;
    }
    return &g_spots[(g_next + kSpots - g_count) % kSpots];
}

bool SinglePlayer(uint32_t obj) {
    uint32_t actor = obj ? R32(obj + kActor) : 0;
    return actor && !R32(kMultiplayer) && kernel::G<int8_t>(actor + kPlayerIndex) == 0;
}

// 0x9F0B0's player branch at the spot, without its spawn point and loadout; revive false: a living Bond only moved
void Respawn(X86Context& ctx, uint32_t obj, const Spot& s, bool revive = true) {
    uint32_t actor = R32(obj + kActor), model = R32(obj + kModel);
    if (revive) {
        kernel::CallGuest(ctx, kSetHud, {R32(actor + kHud), 0xC, 0, 0});
        if (uint32_t hud = R32(actor + kHud); hud && g_hud_kept)  // the HUD as it was when he went down
            for (uint32_t i = 0; i < kHudElements; i++)
                kernel::CallGuest(ctx, kSetHud, {hud, i, g_hud_shown[i], g_hud_value[i]});
        g_hud_kept = false;
        kernel::CallGuest(ctx, kSetPosture, {actor, 0});
    }
    W32(actor + kArmour, F(s.armour));
    W32(actor + kArmour2, F(s.armour2));
    kernel::CallGuest(ctx, kSetHealth, {actor, F(s.health)});
    W32(actor + kHealthShown, R32(actor + kHealth));
    kernel::G<uint8_t>(actor + 0x110) = 0;
    kernel::G<uint16_t>(actor + 0x10C) = 0;
    W32(actor + kPitch, 0);
    for (uint32_t i = 0; i < kAmmoTypes; i++) {
        uint16_t& now = kernel::G<uint16_t>(actor + kAmmo + 2 * i);
        if (now < s.ammo[i]) now = s.ammo[i];
    }
    for (uint32_t i = 0; i < kWeaponCount; i++) {
        uint16_t& now = kernel::G<uint16_t>(actor + kWeapons + kWeaponSize * i);
        if (now < s.loaded[i]) now = s.loaded[i];
    }
    // the weapon held at death (0xB9B90 kept it at +0x54) drawn again, as 0x9D5B0 draws the loadout's
    if (revive && model) {
        uint8_t held = kernel::G<uint8_t>(model + 0x54);
        kernel::G<uint8_t>(model + 0x52) = kNoWeapon;
        kernel::G<uint8_t>(model + 0x54) = kNoWeapon;
        kernel::G<uint8_t>(model + 0x53) = held;
    }
    if (uint32_t weapon = R32(actor + 0x778)) kernel::G<uint16_t>(weapon + 0xD0) = 0;
    for (int i = 0; i < 3; i++) {
        W32(obj + kPos + 4 * i, s.pos[i]), W32(obj + kPos2 + 4 * i, s.pos[i]), W32(obj + kPos3 + 4 * i, s.pos[i]);
        W32(obj + kRot + 4 * i, s.rot[i]);
    }
    uint32_t camera = R32(kCameras + 4 * uint32_t(kernel::G<int8_t>(actor + kPlayerIndex)));
    kernel::CallGuest(ctx, kSetCamera, {camera, obj + kPos, obj + kRot});
    kernel::CallGuest(ctx, kSetState, {obj, 0});
    kernel::CallGuest(ctx, kSetMove, {obj, 0});
    kernel::G<uint8_t>(obj + kType) = kPlayer;
    W32(obj + kFlags, R32(obj + kFlags) & ~0x20u);
    kernel::CallGuest(ctx, kUpdateMatrix, {obj, obj + kMatrix});
    kernel::CallGuest(ctx, kPlace, {obj, obj + kPos, obj + kRot, 0});
    kernel::CallGuest(ctx, kRelink, {obj});
    kernel::CallGuest(ctx, kRelinkList, {obj + kLinks});
    if (!revive) return;
    W32(obj + kDeathFrame, R32(kFrame));
    kernel::G<uint8_t>(kDiedFlag) = 0;
    kernel::G<uint8_t>(kDeadFlag) = 0;
    W32(kScriptEvents + 4 * kDeathEvent, 0);
}
}  // namespace

// the player's update (cdecl: the object): a spot saved each second Bond is safe
X86_EXTERN_FUNC(__imp__sub_000AD520);
X86_FUNC(sub_000AD520) {
    uint32_t obj = kernel::R32(ctx.esp + 4);
    bool mine = nf::respawn && SinglePlayer(obj);
    __imp__sub_000AD520(ctx, base);
    if (!mine) return;
    uint32_t actor = R32(obj + kActor), now = R32(kFrame), second = R32(kFramesPerSecond);
    if (now < g_last_frame) Forget(now);  // the frame count started over
    g_last_frame = now;
    float health = GetF(actor + kHealth), armour = GetF(actor + kArmour);
    if (health < g_last_health || armour < g_last_armour) g_hurt_frame = now;
    g_last_health = health, g_last_armour = armour;
    uint16_t move = kernel::G<uint16_t>(obj + kMove);
    bool safe = kernel::G<uint16_t>(obj + kState) == 1 && (move == 0 || move == 4) && health > 0 &&
                !kernel::G<uint8_t>(actor + kFrozen) && nf::PlayerFree() && !nf::MenuUp() &&
                now - g_hurt_frame >= 3 * second;
    if (safe && g_restore) {
        g_restore = false;  // the first level of this run only: a later level or mission restart starts as the game does
        Kept k;
        if (LoadKept(k) && k.level && k.level == R32(kLevel)) {
            uint32_t eax = ctx.eax;
            Respawn(ctx, obj, k.spot, false);
            ctx.eax = eax;
            g_last_health = k.spot.health, g_last_armour = k.spot.armour;
            LOGR("nightfire: position: Bond is back where he was when the game closed (level %08X)", k.level);
            return;  // the next update saves from the new spot
        }
    }
    if (safe && (!g_count || now - g_saved_frame >= second)) {
        Save(obj, actor, now);
        g_saved_frame = now;
    }
}

// the player's set up for a level (it also clears the death flags 0x1DF196 / 0x1DF19A): a mission started or
// restarted keeps no spot from before
X86_EXTERN_FUNC(__imp__sub_000ACAB0);
X86_FUNC(sub_000ACAB0) {
    Forget(R32(kFrame));
    __imp__sub_000ACAB0(ctx, base);
}

// the death (cdecl: the object, its type): it raises the event 6, which the music director 0xCA620 turns into the
// death cue during the death animation, before 0xAC690 below. The HUD's elements are kept here, before any is hidden.
// When Bond will respawn (a spot is kept: Pick finds one) the event is taken back at once, so the script never sees it.
X86_EXTERN_FUNC(__imp__sub_000AC390);
X86_FUNC(sub_000AC390) {
    uint32_t obj = kernel::R32(ctx.esp + 4);
    bool raised = R32(kScriptEvents + 4 * kDeathEvent);
    uint32_t actor = obj ? R32(obj + kActor) : 0, hud = actor ? R32(actor + kHud) : 0;
    bool alive = obj && kernel::G<uint16_t>(obj + kState) < 2;
    if (alive && hud && nf::respawn && SinglePlayer(obj)) {
        for (uint32_t i = 0; i < kHudElements; i++)
            g_hud_shown[i] = kernel::G<uint8_t>(hud + kHudSize * i + 0x24),
            g_hud_value[i] = kernel::G<uint16_t>(hud + kHudSize * i + 0x22);
        g_hud_kept = true;
    }
    __imp__sub_000AC390(ctx, base);
    if (!raised && R32(kScriptEvents + 4 * kDeathEvent) && g_count && nf::respawn && SinglePlayer(obj))
        W32(kScriptEvents + 4 * kDeathEvent, 0);
}

// the dead player's update (the object in eax): where it would fail the mission, Bond respawns
X86_EXTERN_FUNC(__imp__sub_000AC690);
X86_FUNC(sub_000AC690) {
    uint32_t obj = ctx.eax;
    bool was = kernel::G<uint8_t>(kDiedFlag);
    __imp__sub_000AC690(ctx, base);
    if (was || !kernel::G<uint8_t>(kDiedFlag) || !nf::respawn || !SinglePlayer(obj)) return;
    const Spot* s = Pick(R32(obj + kDeathFrame), 3 * R32(kFramesPerSecond));
    if (!s) {
        LOGR("nightfire: respawn: no safe spot saved in this mission, the mission fails");
        return;
    }
    uint32_t eax = ctx.eax;
    Respawn(ctx, obj, *s);
    ctx.eax = eax;
    g_hurt_frame = R32(kFrame);  // the spots after this one are saved anew from here
    LOGR("nightfire: respawn: Bond is back at a spot from %.1f s before he died (health %.0f, armour %.0f)",
         float(R32(obj + kDeathFrame) - s->frame) / float(R32(kFramesPerSecond) ? R32(kFramesPerSecond) : 1),
         s->health, s->armour);
}
