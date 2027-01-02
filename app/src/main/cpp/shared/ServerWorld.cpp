#include "ControlToggles.h"
#include "EngineAssets.h"
#include "LuaMarkerApi.h"
#include "LuaBlipApi.h"
#include "CorePackets.h"
#include "EngineRenderer.h"
#include "LuaApiExtra.h"
#include "LuaWorldObjectApi.h"
#include "ServerWorld.h"
#include "ServerRpc.h"
#include "WorldObjectFeed.h"
#include "PedQueries.h"
#include "CombatSync.h"
#include "VoiceRuntime.h"
#include "ResourceFiles.h"
#include "ConnectionLoading.h"
#include "../gtasa/GameEngine.h"
#include "../gtasa/RemoteVehicle.h"
#include "../net/raknet/RakNetWrapper.h"
#include "entity/EntityAddTypes.h"
#include "entity/EntityVehicleModels.h"
#include "entity/PedSyncState.h"
#include "entity/PedWire.h"

#include <cmath>
#include <algorithm>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#include <dlfcn.h>
#define SW_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WorldRPGNeon", __VA_ARGS__)
#else
#include <cstdio>
#define SW_LOGI(...) do { std::printf(__VA_ARGS__); std::printf("\n"); } while (0)
#endif

namespace WorldRPG::ServerWorld {
namespace {
using namespace WorldRPG::Entity;

std::mutex g_lock;
bool g_currentWaterFlags = true;
bool g_preferExtendedEntityHeader = false;
std::atomic<uint32_t> g_local{0};
uint8_t g_localSyncContext = 0;  // guarded by g_lock, including before the local player has a Visual
uint64_t g_generation = 0, g_localGeneration = 0;
std::unordered_map<uint32_t, uint64_t> g_luaHandleGenerations;
// CClientGame::SetAllDimensions: the local player's dimension (PLAYER_SPAWN, PLAYER_LIST, SET_ELEMENT_DIMENSION).
std::atomic<uint16_t> g_localDimension{0};
std::atomic<uint8_t> g_localInterior{0};
std::atomic<uint32_t> g_maxPlayers{0};
// Lock-free mirror of desktop g_TickRateSettings (CTickRateSettings.h:14-48), read on net and game threads.
struct AtomicSyncIntervals {
    std::atomic<int32_t> pureSync{100};
    std::atomic<int32_t> lightSync{1500};
    std::atomic<int32_t> camSync{500};
    std::atomic<int32_t> pedSync{400};
    std::atomic<int32_t> unoccupiedVehicle{400};
    std::atomic<int32_t> objectSync{500};
    std::atomic<int32_t> keySyncRotation{100};
    std::atomic<int32_t> keySyncAnalogMove{100};
    std::atomic<int32_t> pedSyncerDistance{100};
    std::atomic<int32_t> unoccupiedVehicleSyncerDistance{130};
} g_syncIntervals;
std::atomic<uint32_t> g_resourceRoot{0};
std::unordered_map<uint32_t, Visual> g_visuals;
std::vector<uint32_t> g_teamOrder;
std::unordered_map<uint32_t, Attachment> g_attachments;
std::vector<uint32_t> g_attachmentOrder;
std::unordered_map<uint32_t, std::unordered_map<std::string, Datum>> g_data;
LifecycleHooks g_hooks;

ElementDataValue ToValue(const Datum& datum) {
    ElementDataValue value;
    value.number = datum.number;
    value.boolean = datum.boolean;
    value.value = datum.value;
    value.text = datum.text;
    value.element = datum.element;
    return value;
}

// Sets or removes g_data[id][key] (caller holds g_lock) and describes the change.
ElementDataChange ChangeData(uint32_t id, const std::string& key, const Datum* value) {
    ElementDataChange change;
    change.id = id;
    change.key = key;
    auto& data = g_data[id];
    if (const auto old = data.find(key); old != data.end()) {
        change.hadOld = true;
        change.oldValue = ToValue(old->second);
    }
    if (value) {
        change.hasNew = true;
        change.newValue = ToValue(*value);
        data[key] = *value;
    } else {
        data.erase(key);
    }
    return change;
}

void FireDataChanges(const std::vector<ElementDataChange>& changes) {
    if (!g_hooks.dataChange) return;
    for (const auto& change : changes) g_hooks.dataChange(change);
}
// Player nicks. PLAYER_LIST reads the nick and this keeps it. The local nick is
// noted at join. Not part of Visual, so noting the local nick does not invent a pose.
std::unordered_map<uint32_t, std::string> g_nicks;
// Remote player ping (ms) from PLAYER_PURESYNC / VEHICLE_PURESYNC / LIGHTSYNC.
std::unordered_map<uint32_t, uint16_t> g_playerPings;
// Server-authoritative model IDs (ENTITY_ADD and Rpc::SetElementModel), unaffected by client-only setElementModel.
std::unordered_map<uint32_t, int> g_serverModels;
// Radar blip handles of a session that ended (ResetSession). CRadar is only touched on the game thread, so Tick
// clears them. Guarded by g_lock.
std::vector<int> g_staleBlips;
std::atomic<bool> g_resetWorldMarkersAndBlips{false};

#ifdef __ANDROID__
using Vec3 = struct { float x, y, z; };
using SetBlipFn = int (*)(int, Vec3, unsigned, int, char*);
using ClearBlipFn = void (*)(int);
using SetBlipSpriteFn = void (*)(int, int);
using ChangeBlipColourFn = void (*)(int, unsigned);
using ChangeBlipScaleFn = void (*)(int, int);
using Place3dMarkerFn = void* (*)(uint64_t, uint16_t, Vec3&, float, uint8_t, uint8_t, uint8_t, uint8_t,
                                  uint16_t, float, int16_t, float, float, float, bool);
using PlaceCheckpointFn = void* (*)(uint32_t, uint16_t, Vec3&, Vec3&, float, uint8_t, uint8_t, uint8_t, uint8_t,
                                    uint16_t, float, int16_t);
using DeleteCheckpointFn = void (*)(uint32_t, uint16_t);
using RegisterCoronaFn = void (*)(uint64_t, void*, uint8_t, uint8_t, uint8_t, uint8_t, const Vec3&,
                                  float, float, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                  float, bool, float, bool, float, bool, bool);

SetBlipFn g_setBlip = nullptr;
ClearBlipFn g_clearBlip = nullptr;
SetBlipSpriteFn g_setBlipSprite = nullptr;
ChangeBlipColourFn g_changeBlipColour = nullptr;
ChangeBlipScaleFn g_changeBlipScale = nullptr;
uint8_t* g_radarTrace = nullptr;
Place3dMarkerFn g_place3dMarker = nullptr;
PlaceCheckpointFn g_placeCheckpoint = nullptr;
DeleteCheckpointFn g_deleteCheckpoint = nullptr;
RegisterCoronaFn g_registerCorona = nullptr;
bool g_blipTried = false;

void ResolveBlips() {
    if (g_blipTried) return;
    g_blipTried = true;
    void* handle = dlopen("libGTASA.so", RTLD_NOLOAD | RTLD_GLOBAL);
    if (!handle) return;
    g_setBlip = reinterpret_cast<SetBlipFn>(dlsym(handle, "_ZN6CRadar12SetCoordBlipE9eBlipType7CVectorj12eBlipDisplayPc"));
    g_clearBlip = reinterpret_cast<ClearBlipFn>(dlsym(handle, "_ZN6CRadar9ClearBlipEi"));
    g_setBlipSprite = reinterpret_cast<SetBlipSpriteFn>(dlsym(handle, "_ZN6CRadar13SetBlipSpriteEii"));
    g_changeBlipColour = reinterpret_cast<ChangeBlipColourFn>(dlsym(handle, "_ZN6CRadar16ChangeBlipColourEij"));
    g_changeBlipScale = reinterpret_cast<ChangeBlipScaleFn>(dlsym(handle, "_ZN6CRadar15ChangeBlipScaleEii"));
    g_radarTrace = static_cast<uint8_t*>(dlsym(handle, "_ZN6CRadar13ms_RadarTraceE"));
    g_place3dMarker = reinterpret_cast<Place3dMarkerFn>(dlsym(handle, "_ZN10C3dMarkers11PlaceMarkerEytR7CVectorfhhhhtfsfffb"));
    g_placeCheckpoint = reinterpret_cast<PlaceCheckpointFn>(dlsym(handle, "_ZN12CCheckpoints11PlaceMarkerEjtR7CVectorS1_fhhhhtfs"));
    g_deleteCheckpoint = reinterpret_cast<DeleteCheckpointFn>(dlsym(handle, "_ZN12CCheckpoints8DeleteCPEjt"));
    g_registerCorona = reinterpret_cast<RegisterCoronaFn>(dlsym(handle, "_ZN8CCoronas14RegisterCoronaEyP7CEntityhhhhRK7CVectorffhhhhhfbfbfbb"));
    SW_LOGI("World markers & radar symbols: blip=%p sprite=%p 3d=%p cp=%p corona=%p",
            reinterpret_cast<void*>(g_setBlip), reinterpret_cast<void*>(g_setBlipSprite),
            reinterpret_cast<void*>(g_place3dMarker), reinterpret_cast<void*>(g_placeCheckpoint),
            reinterpret_cast<void*>(g_registerCorona));
}
#endif

[[maybe_unused]] bool SkipName(Net::BitStreamReader& reader) {
    uint32_t length = 0;
    if (!ReadCompressed(reader, 2, length) || length > 256) {
        DIAG("skipname fail len=%u bit=%zu", static_cast<unsigned>(length), reader.GetReadOffsetBits());
        return false;
    }
    return SkipBytes(reader, length);
}

[[maybe_unused]] bool ReadAngle16(Net::BitStreamReader& reader, float& out) {
    uint8_t raw[2] = {};
    if (!reader.ReadBits(raw, 16)) return false;
    const unsigned value = raw[0] | (raw[1] << 8);
    constexpr float pi = 3.14159265f;
    out = -pi + (static_cast<float>(value) / 65535.f) * (2.f * pi);
    return true;
}

[[maybe_unused]] bool ReadDoorRatio(Net::BitStreamReader& reader) {
    bool wide = false;
    if (!ReadFlag(reader, wide)) return false;
    if (!wide) {
        bool open = false;
        return ReadFlag(reader, open);
    }
    uint8_t bits[2] = {};
    return reader.ReadBits(bits, 10);
}

[[maybe_unused]] bool VehicleHasDoors(int model) {
    model = Script::EffectiveVehicleModel(model);
    if (model < 400 || model > 611) return false;
    static const int noDamage[] = {
        430, 446, 448, 449, 452, 453, 454, 461, 462, 463, 468, 472, 473, 481, 484,
        493, 509, 510, 521, 522, 523, 537, 538, 569, 570, 581, 586, 590, 595
    };
    static const int doorless[] = {
        424, 441, 457, 465, 485, 486, 501, 504, 530, 531, 564, 568, 571, 572, 594
    };
    for (int id : noDamage) if (id == model) return false;
    for (int id : doorless) if (id == model) return false;
    return true;
}

[[maybe_unused]] bool ReadPedTail(Net::BitStreamReader& reader, Visual& visual) {
    if (!ReadAngle16(reader, visual.heading)) return false;
    uint8_t health = 0, armor = 0;
    if (!reader.Read(health) || !reader.Read(armor)) return false;
    (void)health; (void)armor;
    bool inVehicle = false;
    if (!ReadFlag(reader, inVehicle)) return false;
    if (inVehicle) {
        uint32_t vehicle = 0;
        uint8_t seat = 0;
        if (!ReadElementId(reader, vehicle) || !reader.ReadBits(&seat, 4)) return false;
    }
    for (int i = 0; i < 4; ++i) {
        bool flag = false;
        if (!ReadFlag(reader, flag)) return false;
    }
    uint32_t alpha = 0;
    if (!ReadCompressed(reader, 1, alpha)) return false;
    uint8_t moveAnim = 0;
    if (!reader.Read(moveAnim)) return false;
    uint8_t clothes = 0;
    if (!reader.Read(clothes)) return false;
    for (uint8_t i = 0; i < clothes; ++i) {
        uint8_t texLen = 0, modelLen = 0, slot = 0;
        if (!reader.Read(texLen) || !SkipBytes(reader, texLen)) return false;
        if (!reader.Read(modelLen) || !SkipBytes(reader, modelLen) || !reader.Read(slot)) return false;
    }
    for (;;) {
        uint8_t slot = 0;
        if (!reader.Read(slot)) return false;
        if (slot == 0xFF) break;
        uint8_t type = 0;
        uint16_t ammo = 0;
        if (!reader.Read(type) || !reader.Read(ammo)) return false;
    }
    uint8_t current = 0;
    if (!reader.Read(current)) return false;
    bool anim = false;
    if (!ReadFlag(reader, anim)) return false;
    if (!anim) return true;
    if (!SkipName(reader) || !SkipName(reader)) return false;
    float time = 0, blend = 0, elapsed = 0, speed = 0;
    bool loop = false, update = false, interrupt = false, freeze = false, restore = false;
    return reader.Read(time) && ReadFlag(reader, loop) && ReadFlag(reader, update) &&
           ReadFlag(reader, interrupt) && ReadFlag(reader, freeze) && reader.Read(blend) &&
           ReadFlag(reader, restore) && reader.Read(elapsed) && reader.Read(speed);
}

[[maybe_unused]] bool ReadVehicleTail(Net::BitStreamReader& reader, Visual& visual) {
    uint8_t rot[6] = {};
    if (!reader.ReadBits(rot, 48)) return false;
    const unsigned rz = rot[4] | (rot[5] << 8);
    constexpr float pi = 3.14159265f;
    visual.heading = (static_cast<float>(rz) * (360.f / 65536.f)) * pi / 180.f;
    uint16_t model = 0;
    if (!reader.Read(model)) return false;
    visual.model = model;
    uint8_t health[2] = {};
    if (!reader.ReadBits(health, 12)) return false;
    uint8_t blow = 0;
    if (!reader.ReadBits(&blow, 2)) return false;
    VehicleColors colors;
    if (!ReadVehicleColors(reader, colors)) return false;
    visual.vehicleColors = colors;

    uint8_t paint = 0;
    if (!reader.ReadBits(&paint, 2)) return false;
    uint8_t damage[8] = {};
    if (!reader.ReadBits(damage, 48)) return false;
    uint8_t variant = 0, variant2 = 0;
    if (!reader.Read(variant) || !reader.Read(variant2)) return false;
    const bool turret = model == 407 || model == 432 || model == 601;
    if (turret) {
        uint8_t aim[4] = {};
        if (!reader.ReadBits(aim, 32)) return false;
    }
    const bool adjustable = model == 406 || model == 443 || model == 486 || model == 520 ||
                            model == 524 || model == 525 || model == 530 || model == 531 || model == 592;
    if (adjustable) {
        uint32_t property = 0;
        if (!ReadCompressed(reader, 2, property)) return false;
    }
    if (VehicleHasDoors(model)) {
        for (int door = 0; door < 6; ++door) if (!ReadDoorRatio(reader)) return false;
    }
    uint8_t upgrades = 0;
    if (!reader.Read(upgrades)) return false;
    if (!SkipBytes(reader, upgrades)) return false;
    uint8_t plate[8] = {};
    if (!reader.ReadBits(plate, 64)) return false;
    uint8_t lights = 0;
    if (!reader.ReadBits(&lights, 2)) return false;
    for (int i = 0; i < 12; ++i) {
        bool flag = false;
        if (!ReadFlag(reader, flag)) return false;
    }
    uint32_t alpha = 0;
    if (!ReadCompressed(reader, 1, alpha)) return false;
    bool head = false;
    if (!ReadFlag(reader, head)) return false;
    if (head && !SkipBytes(reader, 3)) return false;
    bool handling = false;
    if (!ReadFlag(reader, handling)) return false;
    if (handling) return false;
    bool siren = false;
    if (!ReadFlag(reader, siren)) return false;
    if (!siren) return true;
    uint8_t count = 0, type = 0;
    if (!reader.Read(count) || !reader.Read(type)) return false;
    for (uint8_t i = 0; i < count && i < 8; ++i) {
        // SVehicleSirenSync is not required to place the car. Stop this element
        // rather than invent the rest of a siren block.
        return false;
    }
    return true;
}

void Remember(uint32_t id, const Visual& visual) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    auto& stored = g_visuals[id];
    const int oldBlip = stored.blipHandle;
    const bool live = stored.blipLive;
    stored = visual;
    stored.generation = ++g_generation;
    if (visual.kind == 14) PedQueries::Create(id, false, visual.ped.get());
    else if (visual.kind == 1) PedQueries::Ensure(id, true);
    stored.blipHandle = oldBlip;
    stored.blipLive = live;
    if (visual.model >= 0) stored.model = visual.model;
    if (visual.kind == 13 && std::find(g_teamOrder.begin(), g_teamOrder.end(), id) == g_teamOrder.end())
        g_teamOrder.push_back(id);
}

// CClientWeapon.cpp:22-23 registers references; CClientEntity.cpp:94-98 detaches on deletion.
// Keep snapshots from pointing at a new element that later reuses the same id.
void ForgetElementReferences(uint32_t id) {
    g_attachments.erase(id);
    g_attachmentOrder.erase(std::remove(g_attachmentOrder.begin(), g_attachmentOrder.end(), id), g_attachmentOrder.end());
    for (auto& [child, attachment] : g_attachments)
        if (attachment.parent == id) attachment.parent = 0xFFFFFFFFu;
    for (auto& [visualId, visual] : g_visuals) {
        if (visual.attached == id) visual.attached = 0xFFFFFFFFu;
        if (!visual.weapon || (visual.weapon->owner != id && visual.weapon->target != id)) continue;
        auto next = std::make_shared<WeaponSpawn>(*visual.weapon);
        if (next->owner == id) next->owner = 0xFFFFFFFFu;
        if (next->target == id) next->target = 0xFFFFFFFFu;
        visual.weapon = std::move(next);
    }
}

} // namespace

void ResetSession() {
    Combat::ResetBulletSync();
    // CClientGame.cpp:586 (shutdown) and ResetMapInfo (6429) enable every control again.
    Controls::ResetAll();
    ServerRpc::ResetSession();
    CorePackets::ResetSession();
    Script::VehicleFlagsResetSession();
    std::vector<uint32_t> peds;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (const auto& [id, visual] : g_visuals) {
            if (visual.blipLive) g_staleBlips.push_back(visual.blipHandle);
            if (visual.kind == 14) peds.push_back(id);
        }
        g_luaHandleGenerations.clear();
        g_visuals.clear();
        g_teamOrder.clear();
        PedQueries::Reset();
        g_localGeneration = ++g_generation;
        g_localSyncContext = 0;
        g_attachments.clear();
        g_attachmentOrder.clear();
        g_data.clear();
        g_nicks.clear();
        g_playerPings.clear();
        g_serverModels.clear();
        g_resourceRoot = 0;
        g_preferExtendedEntityHeader = false;
    }
    g_localDimension = 0;
    g_localInterior = 0;
    g_maxPlayers = 0;
    g_resetWorldMarkersAndBlips.store(true);
    SetSyncIntervals(SyncIntervals{});
    // Hosted, observer, and player ped state is keyed by ElementID, which the new session reuses.
    // Clear the full maps so ids absent from g_visuals (including remote players) do not leak across reconnects.
    WorldRPG::Sync::PedSyncState::ResetSession();
    Game::ResetPedNativeTaskState();
    SW_LOGI("ServerWorld reset for a new session (%zu ped visual(s) cleared)", peds.size());
}

void SetLocalPlayer(uint32_t id) {
    std::lock_guard lock(g_lock);
    if (g_local != id || !g_localGeneration) {
        g_localGeneration = ++g_generation;
        const auto found = g_visuals.find(id);
        g_localSyncContext = found == g_visuals.end() ? 0 : found->second.syncTimeContext;
    }
    g_local.store(id, std::memory_order_relaxed);
    PedQueries::Ensure(id, true);
}
uint32_t LocalPlayer() { return g_local.load(std::memory_order_relaxed); }
uint32_t LastResourceRoot() { return g_resourceRoot.load(std::memory_order_relaxed); }

int CopyActors(ActorSpawn* out, int capacity, int pedLimit, int vehicleLimit) {
    if (!out || capacity <= 0) return 0;
    // Desktop streams peds and vehicles apart (CClientManager.cpp 27-28): a ped uses the player
    // streamer (CClientPed.cpp 591-604) and stops at 110 (CClientPlayerManager::IsPlayerLimitReached,
    // CClientPlayerManager.cpp 172-174; MAX_PEDS_MTA, Common.h 17). A vehicle uses its own streamer
    // (CClientVehicle.cpp 81-82) and stops at 64 (CClientVehicleManager::IsVehicleLimitReached,
    // CClientVehicleManager.cpp 780-784; MAX_VEHICLES_MTA, Common.h 16). Callers pass the phone caps.
    // Both limits negative keeps the old shared buffer for a caller that has not split.
    const bool shared = pedLimit < 0 && vehicleLimit < 0;
    if (pedLimit < 0) pedLimit = 0;
    if (vehicleLimit < 0) vehicleLimit = 0;
    std::lock_guard<std::mutex> lock(g_lock);
    int count = 0;
    auto write = [&](uint32_t id, const Visual& visual) {
        ActorSpawn& slot = out[count++];
        slot.id = id;
        slot.kind = visual.kind;
        slot.model = visual.model;
        slot.x = visual.x;
        slot.y = visual.y;
        slot.z = visual.z;
        slot.heading = visual.heading;
        slot.rotX = visual.rotX;
        slot.rotY = visual.rotY;
        slot.health = visual.health;
        slot.vehicleDoorLock = visual.vehicleDoorLock;
        slot.vehicleFrozen = visual.vehicleFrozen;
        slot.vehicleEngineOn = visual.vehicleEngineOn;
        slot.vehicleAlpha = visual.vehicleAlpha;
        slot.nitroUpgrade = visual.nitroUpgrade;
        slot.nitroRevision = visual.nitroRevision;
        slot.vehicleColors = visual.vehicleColors;
        slot.hosted = visual.hosted;
        slot.interior = visual.interior;
    };
    if (shared) {
        for (const auto& [id, visual] : g_visuals) {
            if (visual.kind != 14 && visual.kind != 2) continue;
            if (count >= capacity) break;
            write(id, visual);
        }
        return count;
    }
    // Peds first. Prefer actors in the local dimension and closest to the local player so a
    // newly spawned vehicle near the player is never dropped when the server has more than
    // vehicleLimit total vehicles (desktop streams by distance, CClientStreamer).
    float lx = 0.f, ly = 0.f, lz = 0.f;
    bool hasLocalPos = false;
    const uint16_t localDim = g_localDimension.load(std::memory_order_relaxed);
    if (auto lit = g_visuals.find(g_local); lit != g_visuals.end()) {
        lx = lit->second.x;
        ly = lit->second.y;
        lz = lit->second.z;
        hasLocalPos = true;
    }
    struct Candidate {
        uint32_t id;
        const Visual* visual;
        uint8_t dimPenalty;
        float distSq;
    };
    std::vector<Candidate> candidates;
    for (int pass = 0; pass < 2; ++pass) {
        const int kind = pass == 0 ? 14 : 2;
        const int limit = pass == 0 ? pedLimit : vehicleLimit;
        if (limit <= 0 || count >= capacity) continue;
        candidates.clear();
        for (const auto& [id, visual] : g_visuals) {
            if (visual.kind != kind) continue;
            const uint8_t dimPenalty = (visual.dimension == localDim) ? 0 : 1;
            float d2 = 0.f;
            if (hasLocalPos) {
                const float dx = visual.x - lx;
                const float dy = visual.y - ly;
                const float dz = visual.z - lz;
                d2 = dx * dx + dy * dy + dz * dz;
            }
            candidates.push_back(Candidate{id, &visual, dimPenalty, d2});
        }
        if (candidates.size() > static_cast<size_t>(limit)) {
            std::partial_sort(
                candidates.begin(),
                candidates.begin() + limit,
                candidates.end(),
                [hasLocalPos](const Candidate& a, const Candidate& b) {
                    if (a.dimPenalty != b.dimPenalty) return a.dimPenalty < b.dimPenalty;
                    if (hasLocalPos && a.distSq != b.distSq) return a.distSq < b.distSq;
                    return a.id > b.id; // Prefer newest elements when positions tie
                });
        }
        const size_t take = std::min(candidates.size(), static_cast<size_t>(limit));
        for (size_t i = 0; i < take && count < capacity; ++i) {
            write(candidates[i].id, *candidates[i].visual);
        }
    }
    return count;
}

int CopyPlayers(uint32_t* out, int capacity) {
    if (!out || capacity <= 0) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    int count = 0;
    auto push = [&](uint32_t id) {
        if (id == 0 || id == 0xFFFFFFFFu || id == g_local || count >= capacity) return;
        for (int i = 0; i < count; ++i) {
            if (out[i] == id) return;
        }
        out[count++] = id;
    };
    for (const auto& [id, visual] : g_visuals) {
        if (visual.kind == 1) push(id);
    }
    for (const auto& [id, nick] : g_nicks) {
        (void)nick;
        push(id);
    }
    return count;
}

void SetActorHost(uint32_t id, bool host) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return;
    found->second.hosted = host;
}

bool ActorHosted(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.hosted;
}

bool ElementPose(uint32_t id, float& x, float& y, float& z) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return false;
    x = found->second.x;
    y = found->second.y;
    z = found->second.z;
    return true;
}

bool CopyVisual(uint32_t id, ActorSpawn& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return false;
    out = {};
    out.id = id;
    out.kind = found->second.kind;
    out.model = found->second.model;
    out.x = found->second.x;
    out.y = found->second.y;
    out.z = found->second.z;
    out.heading = found->second.heading;
    out.rotX = found->second.rotX;
    out.rotY = found->second.rotY;
    out.health = found->second.health;
    out.vehicleDoorLock = found->second.vehicleDoorLock;
    out.nitroUpgrade = found->second.nitroUpgrade;
    out.nitroRevision = found->second.nitroRevision;
    out.vehicleColors = found->second.vehicleColors;
    out.hosted = found->second.hosted;
    out.interior = found->second.interior;
    return true;
}

uint64_t ElementGeneration(uint32_t id) {
    std::lock_guard lock(g_lock);
    if (id && id == g_local) return g_localGeneration;
    auto it=g_visuals.find(id);
    if(it==g_visuals.end()) return 0;
    if(!it->second.generation) it->second.generation=++g_generation;
    return it->second.generation;
}
void CopySpatialElements(std::vector<Spatial::Element>& out) {
    std::lock_guard lock(g_lock);
    out.clear();
    for(auto& [id,v]:g_visuals) {
        const char* type=nullptr;
        switch(v.kind) {
            case 1:type="player";break; case 2:type="vehicle";break; case 3:type="object";break;
            case 4:type="marker";break; case 5:type="blip";break; case 6:type="pickup";break;
            case 7:type="radararea";break; case 14:type="ped";break; case 15:type="colshape";break;
            case 18:type="weapon";break; default:continue;
        }
        if(!v.generation) v.generation=++g_generation;
        Spatial::Element e;
        e.id=id; e.generation=(id==g_local && g_localGeneration)?g_localGeneration:v.generation; e.shapeRevision=v.shapeRevision; e.type=type; e.position={v.x,v.y,v.z};
        e.model=v.model; e.interior=id==g_local?g_localInterior.load():v.interior; e.dimension=id==g_local?g_localDimension.load():v.dimension;
        e.bounds={e.position,v.kind==4?v.size:0.f};
        if(v.colshape) { e.shape=*v.colshape; e.bounds=Spatial::ShapeBounds(e.position,*e.shape); }
        out.push_back(std::move(e));
    }
    if(g_local && std::none_of(out.begin(),out.end(),[](const auto& e){return e.id==g_local;})) {
        Spatial::Element e; e.id=g_local; e.generation=g_localGeneration; e.type="player"; e.dimension=g_localDimension; e.interior=g_localInterior;
        out.push_back(e);
    }
}
bool CopyColshape(uint32_t id,Spatial::Element& out) {
    std::lock_guard lock(g_lock);
    auto it=g_visuals.find(id);
    if(it==g_visuals.end() || !it->second.colshape) return false;
    auto& v=it->second;
    if(!v.generation) v.generation=++g_generation;
    out={}; out.id=id; out.generation=v.generation; out.shapeRevision=v.shapeRevision; out.type="colshape";
    out.position={v.x,v.y,v.z}; out.interior=v.interior; out.dimension=v.dimension; out.shape=*v.colshape;
    out.bounds=Spatial::ShapeBounds(out.position,*out.shape);
    return true;
}
bool UpdateColshape(uint32_t id,const std::function<bool(Spatial::Geometry&)>& update) {
    std::lock_guard lock(g_lock);
    auto it=g_visuals.find(id);
    if(it==g_visuals.end() || !it->second.colshape) return false;
    auto geometry=std::make_shared<Spatial::Geometry>(*it->second.colshape);
    if(!update(*geometry)) return false;
    it->second.colshape=std::move(geometry);
    it->second.shapeRevision=++g_generation;
    return true;
}

uint8_t SyncTimeContext(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (id == g_local) return g_localSyncContext;
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return 0;
    return found->second.syncTimeContext;
}

bool CanUpdateSync(uint32_t id, uint8_t received) {
    const auto current = SyncTimeContext(id);
    return !current || !received || current == received;
}

bool CopyPedSpawn(uint32_t id, Entity::PedSpawn& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 14 || !found->second.ped) return false;
    out = *found->second.ped;
    return true;
}

bool CopyWeaponSpawn(uint32_t id, Entity::WeaponSpawn& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 18 || !found->second.weapon) return false;
    out = *found->second.weapon;
    return true;
}

bool CopyAttachment(uint32_t id, Attachment& out) {
    std::lock_guard lock(g_lock);
    auto found = g_attachments.find(id);
    if (found == g_attachments.end()) return false;
    out = found->second;
    return true;
}

void NoteAttachedOffsets(uint32_t id, float x, float y, float z, float rx, float ry, float rz) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard lock(g_lock);
    Attachment& attachment = g_attachments[id];
    attachment.position[0] = x;
    attachment.position[1] = y;
    attachment.position[2] = z;
    attachment.rotation[0] = rx;
    attachment.rotation[1] = ry;
    attachment.rotation[2] = rz;
}

void NoteAttachTo(uint32_t id, uint32_t parent) {
    if (id == 0 || id == 0xFFFFFFFFu || id == parent) return;
    std::lock_guard lock(g_lock);
    g_attachments[id].parent = parent;
    if (parent == 0xFFFFFFFFu) g_attachments[id].bone = -1;
    g_attachmentOrder.erase(std::remove(g_attachmentOrder.begin(), g_attachmentOrder.end(), id), g_attachmentOrder.end());
    if (parent != 0xFFFFFFFFu) g_attachmentOrder.push_back(id);
    if (auto it = g_visuals.find(id); it != g_visuals.end() && it->second.kind == 5) {
        it->second.attached = parent;
    }
}

void NoteAttachBone(uint32_t id, int32_t bone) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard lock(g_lock);
    g_attachments[id].bone = bone < 0 ? -1 : bone;
}

std::vector<uint32_t> CopyAttachedElements(uint32_t parent) {
    std::lock_guard lock(g_lock);
    std::vector<uint32_t> result;
    for (uint32_t child : g_attachmentOrder) {
        auto found = g_attachments.find(child);
        if (found != g_attachments.end() && found->second.parent == parent) result.push_back(child);
    }
    return result;
}

bool HasAnyAttachments() {
    std::lock_guard lock(g_lock);
    return !g_attachmentOrder.empty();
}

namespace {
constexpr float kAttachDegToRad = 0.017453292519943295f;
constexpr float kAttachRadToDeg = 57.29577951308232f;

struct AttachMatrix {
    float r[3], f[3], u[3], p[3];
};

// Matches desktop CMatrix::SetRotation + SetPosition (Shared/sdk/CMatrix.h:250-285).
AttachMatrix MakeAttachMatrix(const float pos[3], const float rotDeg[3]) {
    const float rx = rotDeg[0] * kAttachDegToRad;
    const float ry = rotDeg[1] * kAttachDegToRad;
    const float rz = rotDeg[2] * kAttachDegToRad;
    const float cosX = std::cos(-rx), sinX = std::sin(-rx);
    const float cosY = std::cos(-ry), sinY = std::sin(-ry);
    const float cosZ = std::cos(rz), sinZ = std::sin(rz);
    AttachMatrix m{};
    m.r[0] = cosY * cosZ;
    m.r[1] = cosY * sinZ;
    m.r[2] = sinY;
    m.f[0] = sinX * sinY * cosZ - cosX * sinZ;
    m.f[1] = sinX * sinY * sinZ + cosX * cosZ;
    m.f[2] = -sinX * cosY;
    m.u[0] = -(cosX * sinY * cosZ + sinX * sinZ);
    m.u[1] = cosZ * sinX - cosX * sinY * sinZ;
    m.u[2] = cosX * cosY;
    m.p[0] = pos[0];
    m.p[1] = pos[1];
    m.p[2] = pos[2];
    return m;
}

// Matches desktop CMatrix::operator* (Shared/sdk/CMatrix.h:83-102).
AttachMatrix MulAttachMatrix(const AttachMatrix& a, const AttachMatrix& b) {
    AttachMatrix out{};
    for (int i = 0; i < 3; ++i) {
        out.r[i] = a.r[0] * b.r[i] + a.r[1] * b.f[i] + a.r[2] * b.u[i];
        out.f[i] = a.f[0] * b.r[i] + a.f[1] * b.f[i] + a.f[2] * b.u[i];
        out.u[i] = a.u[0] * b.r[i] + a.u[1] * b.f[i] + a.u[2] * b.u[i];
        out.p[i] = a.p[0] * b.r[i] + a.p[1] * b.f[i] + a.p[2] * b.u[i] + b.p[i];
    }
    return out;
}

float NormalizeDeg(float deg) {
    if (!std::isfinite(deg)) return 0.f;
    deg = std::fmod(deg, 360.f);
    if (deg < 0.f) deg += 360.f;
    return deg;
}

// Matches desktop CMatrix::GetRotation (Shared/sdk/CMatrix.h:236-248).
void ExtractAttachRotationDeg(const AttachMatrix& m, float outRotDeg[3]) {
    const float rotY = std::atan2(m.r[2], std::sqrt(m.r[0] * m.r[0] + m.r[1] * m.r[1]));
    const float rotZ = std::atan2(m.r[1], m.r[0]);
    const float sinZ = -std::sin(rotZ);
    const float cosZ = std::cos(rotZ);
    const float rotX = std::atan2(m.u[0] * sinZ + m.u[1] * cosZ, m.f[0] * sinZ + m.f[1] * cosZ);
    outRotDeg[0] = NormalizeDeg(-rotX * kAttachRadToDeg);
    outRotDeg[1] = NormalizeDeg(-rotY * kAttachRadToDeg);
    outRotDeg[2] = NormalizeDeg(rotZ * kAttachRadToDeg);
}
}  // namespace

void ComposeAttachedTransform(const float parentPos[3], const float parentRotDeg[3],
                              const float offsetPos[3], const float offsetRotDeg[3],
                              float outPos[3], float outRotDeg[3]) {
    const AttachMatrix parentMat = MakeAttachMatrix(parentPos, parentRotDeg);
    const AttachMatrix offsetMat = MakeAttachMatrix(offsetPos, offsetRotDeg);
    const AttachMatrix worldMat = MulAttachMatrix(offsetMat, parentMat);
    outPos[0] = worldMat.p[0];
    outPos[1] = worldMat.p[1];
    outPos[2] = worldMat.p[2];
    ExtractAttachRotationDeg(worldMat, outRotDeg);
}

// worldrpg_pattach/client.lua:320-329 builds rotMat from the offset angles (rx, ry, rz in degrees) and 331-395 multiplies
// it by the bone's 3x3 rows; the position is bonePosition + ox * right + oy * forward + oz * up.
void ComposeBoneAttachedTransform(const float boneMat[16], const float offsetPos[3], const float offsetRotDeg[3],
                                  float outPos[3], float outRotDeg[3]) {
    const float rx = offsetRotDeg[0] * kAttachDegToRad;
    const float ry = offsetRotDeg[1] * kAttachDegToRad;
    const float rz = offsetRotDeg[2] * kAttachDegToRad;
    const float sx = std::sin(rx), cx = std::cos(rx);
    const float sy = std::sin(ry), cy = std::cos(ry);
    const float sz = std::sin(rz), cz = std::cos(rz);
    const float rot[3][3] = {
        {cy * cz - sy * sx * sz, cy * sz + sy * sx * cz, -sy * cx},
        {-cx * sz, cx * cz, sx},
        {sy * cz + cy * sx * sz, sy * sz - cy * sx * cz, cy * cx},
    };
    const float* right = boneMat;
    const float* forward = boneMat + 4;
    const float* up = boneMat + 8;
    const float* bonePos = boneMat + 12;
    AttachMatrix world{};
    for (int i = 0; i < 3; ++i) {
        world.r[i] = rot[0][0] * right[i] + rot[0][1] * forward[i] + rot[0][2] * up[i];
        world.f[i] = rot[1][0] * right[i] + rot[1][1] * forward[i] + rot[1][2] * up[i];
        world.u[i] = rot[2][0] * right[i] + rot[2][1] * forward[i] + rot[2][2] * up[i];
        world.p[i] = bonePos[i] + offsetPos[0] * right[i] + offsetPos[1] * forward[i] + offsetPos[2] * up[i];
    }
    outPos[0] = world.p[0];
    outPos[1] = world.p[1];
    outPos[2] = world.p[2];
    ExtractAttachRotationDeg(world, outRotDeg);
}

bool ResolveAttachedTransform(
    uint32_t id,
    const std::function<bool(uint32_t, float[3], float[3])>& basePoseGetter,
    float outPos[3], float outRotDeg[3],
    const BoneMatrixGetter& boneMatrixGetter) {
    if (id == 0 || id == 0xFFFFFFFFu || !basePoseGetter) return false;
    struct Link {
        uint32_t child;
        Attachment att;
    };
    std::vector<Link> chain;
    uint32_t cur = id;
    for (int depth = 0; depth < 8; ++depth) {
        Attachment att;
        if (!CopyAttachment(cur, att) || att.parent == 0xFFFFFFFFu || att.parent == 0) break;
        bool cycle = (att.parent == id);
        for (const auto& link : chain) {
            if (link.child == att.parent) {
                cycle = true;
                break;
            }
        }
        if (cycle) return false;
        chain.push_back(Link{cur, att});
        cur = att.parent;
    }
    if (chain.empty()) return false;
    float pos[3] = {}, rotDeg[3] = {};
    if (!basePoseGetter(cur, pos, rotDeg)) return false;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        float nextPos[3] = {}, nextRot[3] = {};
        float boneMat[16] = {};
        if (it->att.bone >= 0 && boneMatrixGetter && boneMatrixGetter(it->att.parent, it->att.bone, boneMat)) {
            ComposeBoneAttachedTransform(boneMat, it->att.position, it->att.rotation, nextPos, nextRot);
        } else {
            ComposeAttachedTransform(pos, rotDeg, it->att.position, it->att.rotation, nextPos, nextRot);
        }
        for (int i = 0; i < 3; ++i) {
            pos[i] = nextPos[i];
            rotDeg[i] = nextRot[i];
        }
    }
    for (int i = 0; i < 3; ++i) {
        outPos[i] = pos[i];
        outRotDeg[i] = rotDeg[i];
    }
    return true;
}

bool CopyMarkerFields(uint32_t id, MarkerFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 4) return false;
    const auto& visual = found->second;
    out = {};
    out.type = visual.markerType;
    out.x = visual.x;
    out.y = visual.y;
    out.z = visual.z;
    out.size = visual.size;
    out.r = visual.r;
    out.g = visual.g;
    out.b = visual.b;
    out.a = visual.a;
    out.icon = visual.icon;
    out.ignoreAlpha = visual.markerIgnoreAlpha;
    out.hasTarget = visual.markerHasTarget;
    out.targetX = visual.markerTargetX;
    out.targetY = visual.markerTargetY;
    out.targetZ = visual.markerTargetZ;
    out.arrowR = visual.markerArrowR;
    out.arrowG = visual.markerArrowG;
    out.arrowB = visual.markerArrowB;
    out.arrowA = visual.markerArrowA;
    out.arrowSize = visual.markerArrowSize;
    return true;
}

void CopyTeams(std::vector<TeamFields>& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    out.clear();
    for (uint32_t id : g_teamOrder) {
        auto found = g_visuals.find(id);
        if (found == g_visuals.end() || found->second.kind != 13 || !found->second.team) continue;
        TeamFields team;
        team.id = id;
        team.name = found->second.team->name;
        team.r = found->second.r;
        team.g = found->second.g;
        team.b = found->second.b;
        team.friendlyFire = found->second.team->friendlyFire;
        team.players = found->second.team->players;
        out.push_back(std::move(team));
    }
}

bool CopyTeam(uint32_t id, TeamFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 13 || !found->second.team) return false;
    out = {};
    out.id = id;
    out.name = found->second.team->name;
    out.r = found->second.r;
    out.g = found->second.g;
    out.b = found->second.b;
    out.friendlyFire = found->second.team->friendlyFire;
    out.players = found->second.team->players;
    return true;
}

bool CopyRadarFields(uint32_t id, RadarFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 7) return false;
    const auto& visual = found->second;
    out = {};
    out.x = visual.x;
    out.y = visual.y;
    out.w = visual.w;
    out.h = visual.h;
    out.r = visual.r;
    out.g = visual.g;
    out.b = visual.b;
    out.a = visual.a;
    out.flashing = visual.radarFlashing;
    return true;
}

bool CopyBlipFields(uint32_t id, BlipFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 5) return false;
    const auto& visual = found->second;
    out = {};
    out.x = visual.x;
    out.y = visual.y;
    out.z = visual.z;
    out.icon = visual.icon;
    out.size = static_cast<int>(visual.size);
    out.r = visual.r;
    out.g = visual.g;
    out.b = visual.b;
    out.a = visual.a;
    out.ordering = visual.blipOrdering;
    out.visibleDistance = visual.blipVisibleDistance;
    out.attached = visual.attached;
    return true;
}

bool CopyPickupFields(uint32_t id, PickupFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 6) return false;
    const auto& visual = found->second;
    out = {};
    out.x = visual.x;
    out.y = visual.y;
    out.z = visual.z;
    out.type = visual.pickupType;
    out.amount = visual.pickupAmount;
    out.weapon = visual.pickupWeapon;
    out.ammo = visual.pickupAmmo;
    out.model = visual.model > 0 ? visual.model : 1240;
    out.visible = visual.pickupVisible;
    return true;
}

bool CopyObjectFields(uint32_t id, ObjectFields& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 3) return false;
    const auto& visual = found->second;
    out = {};
    out.model = visual.model;
    out.x = visual.x;
    out.y = visual.y;
    out.z = visual.z;
    out.rotX = visual.rotX;
    out.rotY = visual.rotY;
    out.rotZ = visual.heading;
    out.scaleX = visual.objectScaleX;
    out.scaleY = visual.objectScaleY;
    out.scaleZ = visual.objectScaleZ;
    out.health = visual.health >= 0.f ? visual.health : 1000.f;
    out.lowLod = visual.objectLowLod;
    out.lowLodId = visual.lowLodId;
    out.doubleSided = visual.objectDoubleSided;
    out.breakable = visual.objectBreakable;
    out.broken = visual.objectBroken;
    out.respawnable = visual.objectRespawnable;
    out.frozen = visual.objectFrozen;
    out.allDimensions = visual.objectAllDimensions;
    return true;
}

void UpdateObjectScale(uint32_t id, float sx, float sy, float sz) {
    if (id == 0 || id == 0xFFFFFFFFu || !std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(sz)) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 3) return;
    found->second.objectScaleX = sx;
    found->second.objectScaleY = sy;
    found->second.objectScaleZ = sz;
}

// CClientObject::SetVisibleInAllDimensions (CClientObject.cpp:1173-1189).
void UpdateObjectAllDimensions(uint32_t id, bool visible, uint16_t newDimension) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    const uint16_t localDim = g_localDimension.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 3) return;
    found->second.objectAllDimensions = visible;
    found->second.dimension = visible ? localDim : newDimension;
}

void SetMaxPlayers(uint32_t maxPlayers) { g_maxPlayers.store(maxPlayers, std::memory_order_relaxed); }
uint32_t MaxPlayers() { return g_maxPlayers.load(std::memory_order_relaxed); }

void SetSyncIntervals(const SyncIntervals& intervals) {
    auto clampMs = [](int32_t value, int32_t fallback) {
        if (value <= 0) return fallback;
        return std::clamp(value, 10, 60000);
    };
    auto clampDist = [](int32_t value, int32_t fallback) {
        if (value <= 0) return fallback;
        return std::clamp(value, 1, 60000);
    };
    g_syncIntervals.pureSync.store(clampMs(intervals.pureSync, 100), std::memory_order_relaxed);
    g_syncIntervals.lightSync.store(clampMs(intervals.lightSync, 1500), std::memory_order_relaxed);
    g_syncIntervals.camSync.store(clampMs(intervals.camSync, 500), std::memory_order_relaxed);
    g_syncIntervals.pedSync.store(clampMs(intervals.pedSync, 400), std::memory_order_relaxed);
    g_syncIntervals.unoccupiedVehicle.store(clampMs(intervals.unoccupiedVehicle, 400), std::memory_order_relaxed);
    g_syncIntervals.objectSync.store(clampMs(intervals.objectSync, 500), std::memory_order_relaxed);
    g_syncIntervals.keySyncRotation.store(clampMs(intervals.keySyncRotation, 100), std::memory_order_relaxed);
    g_syncIntervals.keySyncAnalogMove.store(clampMs(intervals.keySyncAnalogMove, 100), std::memory_order_relaxed);
    g_syncIntervals.pedSyncerDistance.store(clampDist(intervals.pedSyncerDistance, 100), std::memory_order_relaxed);
    g_syncIntervals.unoccupiedVehicleSyncerDistance.store(
        clampDist(intervals.unoccupiedVehicleSyncerDistance, 130), std::memory_order_relaxed);
}

SyncIntervals GetSyncIntervals() {
    SyncIntervals out;
    out.pureSync = g_syncIntervals.pureSync.load(std::memory_order_relaxed);
    out.lightSync = g_syncIntervals.lightSync.load(std::memory_order_relaxed);
    out.camSync = g_syncIntervals.camSync.load(std::memory_order_relaxed);
    out.pedSync = g_syncIntervals.pedSync.load(std::memory_order_relaxed);
    out.unoccupiedVehicle = g_syncIntervals.unoccupiedVehicle.load(std::memory_order_relaxed);
    out.objectSync = g_syncIntervals.objectSync.load(std::memory_order_relaxed);
    out.keySyncRotation = g_syncIntervals.keySyncRotation.load(std::memory_order_relaxed);
    out.keySyncAnalogMove = g_syncIntervals.keySyncAnalogMove.load(std::memory_order_relaxed);
    out.pedSyncerDistance = g_syncIntervals.pedSyncerDistance.load(std::memory_order_relaxed);
    out.unoccupiedVehicleSyncerDistance =
        g_syncIntervals.unoccupiedVehicleSyncerDistance.load(std::memory_order_relaxed);
    return out;
}

void UpdateBlip(uint32_t id, const int* icon, const int* size, const uint8_t* rgba4,
                const int16_t* ordering, const uint16_t* visibleDistance) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 5) return;
    Visual& v = found->second;
    if (icon) v.icon = *icon;
    if (size) v.size = static_cast<float>(*size);
    if (rgba4) { v.r = rgba4[0]; v.g = rgba4[1]; v.b = rgba4[2]; v.a = rgba4[3]; }
    if (ordering) v.blipOrdering = *ordering;
    if (visibleDistance) v.blipVisibleDistance = *visibleDistance;
    if (v.blipLive) {
        g_staleBlips.push_back(v.blipHandle);
        v.blipLive = false;
    }
}

void UpdateRadarArea(uint32_t id, const float* sizeXY, const uint8_t* rgba4, const bool* flashing) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 7) return;
    Visual& v = found->second;
    if (sizeXY) { v.w = sizeXY[0]; v.h = sizeXY[1]; }
    if (rgba4) { v.r = rgba4[0]; v.g = rgba4[1]; v.b = rgba4[2]; v.a = rgba4[3]; }
    if (flashing) v.radarFlashing = *flashing;
}

void UpdateMarker(uint32_t id, const int* type, const uint8_t* rgba4, const float* size,
                  const int* icon, const bool* hasTarget, const float* targetXYZ) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 4) return;
    Visual& v = found->second;
    if (type && *type >= 0 && *type <= 4 && *type != v.markerType) {
        // Desktop CClientMarker::SetMarkerType (CClientMarker.cpp:175-230): switching across
        // marker classes recreates the marker and resets checkpoint-only properties.
        const bool oldCheckpoint = v.markerType == 0 || v.markerType == 1;
        const bool newCheckpoint = *type == 0 || *type == 1;
        const bool oldSolid = v.markerType == 2 || v.markerType == 3;
        const bool newSolid = *type == 2 || *type == 3;
        v.markerType = *type;
        if (!((oldCheckpoint && newCheckpoint) || (oldSolid && newSolid))) {
            v.markerIgnoreAlpha = false;
            v.icon = 0;
            v.markerHasTarget = false;
            v.markerArrowR = 255;
            v.markerArrowG = 64;
            v.markerArrowB = 64;
            v.markerArrowA = 255;
            v.markerArrowSize = v.size * 0.625f;
        }
    }
    if (rgba4) { v.r = rgba4[0]; v.g = rgba4[1]; v.b = rgba4[2]; v.a = rgba4[3]; }
    if (size) {
        // Desktop CClientCheckpoint::SetSize (CClientCheckpoint.cpp:267-277) scales target arrow size.
        if (v.size != *size && (v.markerType == 0 || v.markerType == 1))
            v.markerArrowSize = *size * 0.625f;
        v.size = *size;
    }
    const bool checkpointFamily = v.markerType == 0 || v.markerType == 1;
    if (icon && checkpointFamily) v.icon = *icon;
    if (hasTarget && checkpointFamily) {
        v.markerHasTarget = *hasTarget;
        if (*hasTarget && targetXYZ) {
            v.markerTargetX = targetXYZ[0];
            v.markerTargetY = targetXYZ[1];
            v.markerTargetZ = targetXYZ[2];
        }
    }
}

void UpdateMarkerArrow(uint32_t id, const uint8_t* rgba4, const float* size) {
    // Desktop CMarkerRPCs::SetMarkerTargetArrowProperties (CMarkerRPCs.cpp:143-159) +
    // CClientCheckpoint::SetTargetArrowProperties (CClientCheckpoint.cpp:402-411).
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 4) return;
    Visual& v = found->second;
    if (v.markerType != 0 && v.markerType != 1) return;
    if (rgba4) {
        v.markerArrowR = rgba4[0];
        v.markerArrowG = rgba4[1];
        v.markerArrowB = rgba4[2];
        v.markerArrowA = rgba4[3];
    }
    if (size && std::isfinite(*size)) v.markerArrowSize = *size;
}

void UpdatePickupType(uint32_t id, uint8_t type, float amount, uint8_t weapon, uint16_t ammo, uint16_t model) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 6) return;
    Visual& visual = found->second;
    visual.pickupType = type;
    if (type == 0 || type == 1) {
        if (std::isfinite(amount)) visual.pickupAmount = amount;
    } else if (type == 2) {
        visual.pickupWeapon = weapon;
        visual.pickupAmmo = ammo;
    }
    if (model != 0) visual.model = model;
}

void UpdateTeam(uint32_t id, const std::string* name, const uint8_t* rgb3, const bool* friendlyFire) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 13) return;
    Visual& v = found->second;
    auto updated = v.team ? std::make_shared<Entity::TeamSpawn>(*v.team) : std::make_shared<Entity::TeamSpawn>();
    if (name) updated->name = *name;
    if (friendlyFire) updated->friendlyFire = *friendlyFire;
    if (rgb3) { v.r = rgb3[0]; v.g = rgb3[1]; v.b = rgb3[2]; }
    v.team = updated;
}

void NotePlayerTeam(uint32_t playerId, uint32_t teamId) {
    if (playerId == 0 || playerId == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto& [id, v] : g_visuals) {
        if (v.kind != 13 || !v.team) continue;
        auto it = std::find(v.team->players.begin(), v.team->players.end(), playerId);
        if (it != v.team->players.end()) {
            auto updated = std::make_shared<Entity::TeamSpawn>(*v.team);
            updated->players.erase(std::remove(updated->players.begin(), updated->players.end(), playerId),
                                   updated->players.end());
            v.team = updated;
        }
    }
    if (teamId == 0 || teamId == 0xFFFFFFFFu) return;
    auto found = g_visuals.find(teamId);
    if (found == g_visuals.end() || found->second.kind != 13) return;
    auto updated = found->second.team ? std::make_shared<Entity::TeamSpawn>(*found->second.team)
                                      : std::make_shared<Entity::TeamSpawn>();
    if (std::find(updated->players.begin(), updated->players.end(), playerId) == updated->players.end()) {
        updated->players.push_back(playerId);
    }
    found->second.team = updated;
}

void DestroyAllOfKind(int kind) {
    std::vector<uint32_t> removed;
    LifecycleHooks hooks;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        hooks = g_hooks;
        for (const auto& [id, v] : g_visuals) {
            if (v.kind == kind) removed.push_back(id);
        }
    }
    if (hooks.elementDestroy) {
        for (uint32_t id : removed) hooks.elementDestroy(id);
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (uint32_t id : removed) {
            auto it = g_visuals.find(id);
            if (it != g_visuals.end()) {
                if (it->second.blipLive) g_staleBlips.push_back(it->second.blipHandle);
                g_visuals.erase(it);
            }
            g_luaHandleGenerations.erase(id);
            if (kind == 14) PedQueries::Forget(id);
            g_data.erase(id);
            g_teamOrder.erase(std::remove(g_teamOrder.begin(), g_teamOrder.end(), id), g_teamOrder.end());
            ForgetElementReferences(id);
        }
    }
    if (kind == 14 || kind == 2) {
        for (uint32_t id : removed) {
            WorldRPG::Sync::PedSyncState::Forget(id);
            Game::ForgetPedNativeTaskState(id);
            Game::ForgetRemote(id);
            WorldRPG::RemoteVehicle::ForgetElement(id);
            Script::VehicleForget(id);
            Script::ForgetElementOnFire(id);
        }
    }
}

int CountKind(int kind) {
    std::lock_guard<std::mutex> lock(g_lock);
    int count = 0;
    for (const auto& [id, visual] : g_visuals) {
        (void)id;
        if (visual.kind == kind) ++count;
    }
    return count;
}

const char* ElementKindName(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (id == g_local) return "player";
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return id == g_resourceRoot ? "resource" : "element";
    switch (found->second.kind) {
        case 0: return found->second.dummyType.empty() ? (id == g_resourceRoot ? "resource" : "element") : "dummy";
        case 1: return "player";
        case 2: return "vehicle";
        case 3: return "object";
        case 5: return "blip";
        case 6: return "pickup";
        case 7: return "radararea";
        case 15: return "colshape";
        case 14: return "ped";
        case 16: return "scriptfile";
        case 17: return "water";
        case 18: return "weapon";
        case 4: return "marker";
        case 13: return "team";
        case 23: return "building";
        default: return "element";
    }
}

static const char* KindToTypeName(int kind) {
    switch (kind) {
        case 1: return "player";
        case 2: return "vehicle";
        case 3: return "object";
        case 4: return "marker";
        case 5: return "blip";
        case 6: return "pickup";
        case 7: return "radararea";
        case 13: return "team";
        case 14: return "ped";
        case 15: return "colshape";
        case 16: return "scriptfile";
        case 17: return "water";
        case 18: return "weapon";
        case 23: return "building";
        default: return nullptr;
    }
}

bool CopyElementTypeName(uint32_t id, std::string& out) {
    if (id == 0) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    if (id == g_local) {
        out = "player";
        return true;
    }
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) {
        if (id == g_resourceRoot) {
            out = "resource";
            return true;
        }
        return false;
    }
    if (found->second.kind == 0 && !found->second.dummyType.empty()) {
        out = found->second.dummyType;
        return true;
    }
    if (const char* name = KindToTypeName(found->second.kind)) {
        out = name;
        return true;
    }
    out = (id == g_resourceRoot) ? "resource" : "element";
    return true;
}

void CopyElementsByType(const char* typeName, std::vector<uint32_t>& out) {
    out.clear();
    if (!typeName || !typeName[0]) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (const auto& [id, visual] : g_visuals) {
        if (visual.kind == 0) {
            if (!visual.dummyType.empty() && visual.dummyType == typeName) out.push_back(id);
            continue;
        }
        const char* name = KindToTypeName(visual.kind);
        if (name && std::strcmp(name, typeName) == 0) out.push_back(id);
    }
}

void NotePlayerSkin(uint32_t id, int model) {
    if (id == 0 || id == 0xFFFFFFFFu || model < 0 || (model > 312 && !Script::IsCustomPedModel(static_cast<uint32_t>(model)))) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto& stored = g_visuals[id];
    stored.kind = 1;
    PedQueries::Ensure(id, true);
    stored.model = model;
}

int ModelOf(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return -1;
    return found->second.model;
}

uint64_t LuaHandleGeneration(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto& generation = g_luaHandleGenerations[id];
    if (!generation) generation = ++g_generation;
    return generation;
}

bool GetData(uint32_t id, const char* key, double& number, std::string& text, bool& isNumber, bool* isBoolean, bool* isElement) {
    if (!key) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    auto element = g_data.find(id);
    if (element == g_data.end()) return false;
    auto found = element->second.find(key);
    if (found == element->second.end()) return false;
    isNumber = found->second.number;
    if (isBoolean) *isBoolean = found->second.boolean;
    if (isElement) *isElement = found->second.element;
    number = found->second.value;
    text = found->second.text;
    return true;
}

void CopyElementData(uint32_t id, std::vector<std::pair<std::string, ElementDataValue>>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(g_lock);
    auto element = g_data.find(id);
    if (element == g_data.end()) return;
    out.reserve(element->second.size());
    for (const auto& [key, datum] : element->second) {
        ElementDataValue value;
        value.number = datum.number;
        value.boolean = datum.boolean;
        value.element = datum.element;
        value.value = datum.value;
        value.text = datum.text;
        out.emplace_back(key, std::move(value));
    }
}

void NotePlayerNick(uint32_t id, const std::string& nick) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    g_nicks[id] = nick;
    PedQueries::Ensure(id, true);
}

bool CopyPlayerNick(uint32_t id, std::string& out) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_nicks.find(id);
    if (found == g_nicks.end()) return false;
    out = found->second;
    return true;
}

static bool SameNick(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

static bool IsListedPlayer(uint32_t id) {
    if (id != 0 && id == g_local) return true;
    auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.kind == 1;
}

bool FindPlayerByNick(const std::string& nick, uint32_t& id) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (const auto& [playerId, name] : g_nicks) {
        if (!IsListedPlayer(playerId) || !SameNick(name, nick)) continue;
        id = playerId;
        return true;
    }
    return false;
}

void ConfigureEntityAdd(bool currentWaterFlags, bool preferExtendedHeader) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_currentWaterFlags = currentWaterFlags;
    g_preferExtendedEntityHeader = preferExtendedHeader;
}

void OnEntityAdd(const uint8_t* body, size_t length, size_t bits) {
    Net::BitStreamReader reader(body, length, bits);
    uint32_t count = 0;
    if (!ReadCompressed(reader, 4, count)) { DIAG("ENTITY_ADD count read failed bits=%zu", reader.GetReadOffsetBits()); return; }
    DIAG("ENTITY_ADD begin count=%u bodyBits=%zu bitsRead=%zu remaining=%zu", static_cast<unsigned>(count), bits, reader.GetReadOffsetBits(), reader.GetRemainingBits());
    {
        // Ground-truth dump: first 80 body bytes, lowest address first, for offline bit decoding.
        char hex[80 * 2 + 1] = {};
        const size_t dumpBytes = length < 80 ? length : 80;
        for (size_t i = 0; i < dumpBytes; ++i) std::snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(body[i]));
        DIAG("ENTITY_ADD body hex count=%u bytes=%zu %s", static_cast<unsigned>(count), dumpBytes, hex);
    }
    // Desktop CPacketHandler::Packet_EntityAdd (CPacketHandler.cpp:2983-2987) only rejects
    // NumEntities == 0; MTA's element ID space is MAX_SERVER_ELEMENTS (131072 / 17-bit IDs).
    // World RPG sends ~7,842 entities in its initial ENTITY_ADD (~2.0 MB).
    constexpr uint32_t kMaxEntityAddCount = 131072u;
    if (count == 0 || count > kMaxEntityAddCount) { DIAG("ENTITY_ADD bad count=%u", static_cast<unsigned>(count)); return; }
    // Desktop CPacketHandler::Packet_EntityAdd (CPacketHandler.cpp:2989-2995): status, then the entity
    // percentage through CCore::UpdateDummyProgress(index * 100 / count, "%").
    ConnectionLoading::Update(ConnectionLoading::Phase::World, "Preparing world", 0.0f);
    std::unique_lock<std::mutex> lock(g_lock);
    struct IncomingEntity { EntityCommon common; Visual visual; };
    struct Batch { std::vector<IncomingEntity> entities; bool complete = false; };
    struct VerboseGuard {
        bool prev;
        explicit VerboseGuard(bool v) : prev(WorldRPG::Entity::g_entityAddVerbose) {
            WorldRPG::Entity::g_entityAddVerbose = v;
        }
        ~VerboseGuard() { WorldRPG::Entity::g_entityAddVerbose = prev; }
    } verboseGuard(count <= 32u);
    const auto readBatch = [&](bool extendedHeader) {
        Net::BitStreamReader reader(body, length, bits);
        uint32_t parsedCount = 0;
        ReadCompressed(reader, 4, parsedCount); // Count already validated above.
        Batch batch;
        batch.entities.reserve(std::min<uint32_t>(count, 16384u));
        std::unordered_map<uint32_t, uint8_t> batchKinds;
        batchKinds.reserve(std::min<uint32_t>(count, 16384u));
        const ElementKindResolver resolveKind = [&](uint32_t id) -> int {
            // OnEntityAdd already holds g_lock: do not call ElementKindName here.
            if (id == 0 || id == 0xFFFFFFFFu) return -1;
            if (id == g_local || g_nicks.find(id) != g_nicks.end()) return kTypePlayer;
            if (auto inBatch = batchKinds.find(id); inBatch != batchKinds.end()) return inBatch->second;
            auto found = g_visuals.find(id);
            return found == g_visuals.end() ? -1 : found->second.kind;
        };
        uint32_t lastPercent = 0;
        for (uint32_t index = 0; index < count; ++index) {
            const uint32_t percent = static_cast<uint32_t>((static_cast<uint64_t>(index) * 100u) / count);
            if (percent != lastPercent) {
                lastPercent = percent;
                ConnectionLoading::UpdateProgress(static_cast<float>(percent) / 100.0f);
            }
            IncomingEntity entity;
            auto& [common, visual] = entity;
            if (!ReadEntityCommon(reader, common, extendedHeader)) break;
            visual.kind = common.type;
            if (!ReadEntityBody(reader, common, visual, resolveKind, g_currentWaterFlags)) break;
            batchKinds[common.id] = common.type;
            batch.entities.push_back(std::move(entity));
        }
        batch.complete = batch.entities.size() == count && reader.GetRemainingBits() < 8;
        return batch;
    };
    Batch batch = readBatch(g_preferExtendedEntityHeader);
    if (!batch.complete && g_preferExtendedEntityHeader) {
        // Servers that gate both header fields on the advertised peer version
        // still send the baseline header to this client. Try it before committing.
        Batch baseline = readBatch(false);
        if (baseline.complete || baseline.entities.size() > batch.entities.size()) batch = std::move(baseline);
    }

    std::vector<std::pair<uint32_t, uint32_t>> attachments;
    std::vector<ElementDataChange> dataChanges;  // SetCustomData in Packet_EntityAdd fires onClientElementDataChange
    struct Seat { uint32_t ped, vehicle; uint8_t index; };
    std::vector<Seat> seats;
    struct VehicleHydrate {
        uint32_t id = 0;
        std::shared_ptr<const VehicleSpawn> spawn;
        bool frozen = false;
        bool engineOn = false;
    };
    std::vector<VehicleHydrate> vehicleHydrates;
    struct ObjectApply {
        uint32_t id = 0;
        bool broken = false;
        std::shared_ptr<const ObjectMoveSpawn> move;
    };
    std::vector<ObjectApply> objectApplies;
    for (auto& [common, visual] : batch.entities) {
        if (common.id == 0 || common.id == 0xFFFFFFFFu) continue;
        for (auto& [key, value] : common.customData) dataChanges.push_back(ChangeData(common.id, key, &value));
        visual.interior = common.interior;
        visual.syncTimeContext = common.syncTimeContext;
        visual.dimension = static_cast<uint16_t>(common.dimension);
        if (common.type != kTypePlayer) {
            Remember(common.id, visual);
            if (visual.model > 0) g_serverModels[common.id] = visual.model;
        }
        if (visual.vehicle) vehicleHydrates.push_back({common.id, visual.vehicle, visual.vehicleFrozen, visual.vehicleEngineOn});
        if (common.type == kTypeObject || common.type == 3) {
            ObjectApply apply;
            apply.id = common.id;
            apply.broken = visual.objectBroken;
            apply.move = visual.objectMove;
            if (apply.broken || apply.move) objectApplies.push_back(std::move(apply));
        }
        if (visual.ped && visual.ped->vehicleId != 0xFFFFFFFFu)
            seats.push_back({common.id, visual.ped->vehicleId, visual.ped->seat});
        Attachment attachment;
        if (common.attached) {
            attachment.position[0] = common.attachedX; attachment.position[1] = common.attachedY; attachment.position[2] = common.attachedZ;
            attachment.rotation[0] = common.attachedRotX; attachment.rotation[1] = common.attachedRotY; attachment.rotation[2] = common.attachedRotZ;
            attachments.emplace_back(common.id, common.attachedTo);
        }
        if (auto prev = g_attachments.find(common.id); prev != g_attachments.end() && prev->second.parent != 0) {
            g_attachmentOrder.erase(std::remove(g_attachmentOrder.begin(), g_attachmentOrder.end(), common.id), g_attachmentOrder.end());
        }
        g_attachments[common.id] = attachment;
    }
    // CPacketHandler.cpp:4443-4467 links attachments after all entities in the
    // batch exist. Forward references must not disappear during parsing.
    for (const auto& [child, parent] : attachments) {
        const bool resolved =
            parent != 0 && parent != 0xFFFFFFFFu &&
            (parent == g_local || g_visuals.count(parent) || g_nicks.count(parent));
        if (!resolved) {
            if (auto it = g_visuals.find(child); it != g_visuals.end() && it->second.kind == 5) {
                it->second.attached = 0xFFFFFFFFu;
            }
            continue;
        }
        g_attachments[child].parent = parent;
        g_attachmentOrder.erase(std::remove(g_attachmentOrder.begin(), g_attachmentOrder.end(), child), g_attachmentOrder.end());
        g_attachmentOrder.push_back(child);
        if (auto it = g_visuals.find(child); it != g_visuals.end() && it->second.kind == 5) {
            it->second.attached = parent;
        }
    }
    lock.unlock();
    for (const auto& v : vehicleHydrates) {
        if (v.spawn) Script::VehicleApplyEntityAdd(v.id, *v.spawn, v.frozen, v.engineOn);
    }
    for (const auto& seat : seats) {
        RemoteVehicle::SetOccupant(seat.ped, seat.vehicle, seat.index);
        Game::NoteRemoteSeat(seat.ped, seat.vehicle, seat.index);
    }
    for (const auto& apply : objectApplies) {
        if (apply.move) {
            Script::ServerObjectMove move;
            for (int i = 0; i < 3; ++i) {
                move.sourcePos[i] = apply.move->sourcePos[i];
                move.sourceRot[i] = apply.move->sourceRot[i];
                move.targetPos[i] = apply.move->targetPos[i];
                move.targetRot[i] = apply.move->targetRot[i];
            }
            move.deltaRotation = apply.move->deltaRotation;
            move.easing = apply.move->easing;
            move.linear = (apply.move->easing == 0);
            move.period = apply.move->period;
            move.amplitude = apply.move->amplitude;
            move.overshoot = apply.move->overshoot;
            move.elapsedMs = apply.move->elapsedMs;
            move.totalMs = apply.move->totalMs;
            Script::ServerMoveObject(apply.id, move);
        }
        if (apply.broken) Script::ServerBreakObject(apply.id);
    }
    DIAG("ENTITY_ADD stored %zu/%u", batch.entities.size(), static_cast<unsigned>(count));
    FireDataChanges(dataChanges);
}

// CPacketHandler::Packet_EntityRemove (CPacketHandler.cpp 4491-4566) reads ids until the stream ends
// (`while (bitStream.Read(ID))`). Reading one id left every later element of a batch on the phone.
// A player id raises protocol error 45 on desktop and stops the packet; it is skipped the same way here.
void OnEntityRemove(const uint8_t* body, size_t length, size_t bits) {
    Net::BitStreamReader reader(body, length, bits);
    uint32_t id = 0;
    int removed = 0;
    while (ReadElementId(reader, id)) {
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (IsListedPlayer(id)) {
                DIAG("ENTITY_REMOVE id=%u is a player (desktop protocol error 45); packet stopped", id);
                return;
            }
            known = g_visuals.count(id) || g_data.count(id) || g_nicks.count(id) || g_attachments.count(id);
        }
        // CElementDeleter::Delete fires onClientElementDestroy before anything is unlinked. Desktop only
        // deletes an id CElementIDs knows; an element that never reached this client gets no event.
        if (known && g_hooks.elementDestroy) g_hooks.elementDestroy(id);
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_luaHandleGenerations.erase(id);
            g_visuals.erase(id);
            g_teamOrder.erase(std::remove(g_teamOrder.begin(), g_teamOrder.end(), id), g_teamOrder.end());
            PedQueries::Forget(id);
            g_data.erase(id);
            g_nicks.erase(id);
            g_playerPings.erase(id);
            g_serverModels.erase(id);
            ForgetElementReferences(id);
        }
        // Deleting a CClientPed takes it out of CPedSync (CClientPed::~CClientPed, CClientPed.cpp 926). Without this a reused
        // ElementID inherits the old hosted flag and interpolators.
        WorldRPG::Sync::PedSyncState::Forget(id);
        Game::ForgetPedNativeTaskState(id);
        // ForgetRemote takes g_remoteMutex and only queues; the body is dropped on the game thread.
        Game::ForgetRemote(id);
        WorldRPG::RemoteVehicle::ForgetElement(id);
        Script::VehicleForget(id);
        Script::ForgetElementOnFire(id);
        ++removed;
    }
    if (removed > 1) DIAG("ENTITY_REMOVE removed %d element(s)", removed);
}

void SetSyncTimeContext(uint32_t id, uint8_t context) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (id == g_local) g_localSyncContext = context;
    auto found = g_visuals.find(id);
    if (found != g_visuals.end()) found->second.syncTimeContext = context;
}

void NoteElementPosition(uint32_t id, float x, float y, float z) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return;
    auto& v=found->second;
    if(v.colshape && v.colshape->type==Spatial::ShapeType::Polygon) {
        auto geometry=std::make_shared<Spatial::Geometry>(*v.colshape);
        for(auto& point:geometry->points) { point.x+=x-v.x; point.y+=y-v.y; }
        v.colshape=std::move(geometry);
    }
    found->second.x = x;
    found->second.y = y;
    found->second.z = z;
}

void NoteElementHeading(uint32_t id, float headingRad) {
    if (!std::isfinite(headingRad)) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return;
    found->second.heading = headingRad;
}

void NoteElementHealth(uint32_t id, float health) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    if (health < 0.f) health = 0.f;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) {
        if (id == g_local || g_nicks.find(id) == g_nicks.end()) return;
        auto& stored = g_visuals[id];
        if (stored.kind == 0) stored.kind = 1;
        if (!stored.generation) stored.generation = ++g_generation;
        stored.health = health;
        return;
    }
    found->second.health = health;
}

void NoteElementInterior(uint32_t id, uint8_t interior) {
    std::lock_guard<std::mutex> lock(g_lock);
    if(id==g_local) g_localInterior=interior;
    auto found = g_visuals.find(id);
    if (found != g_visuals.end()) found->second.interior = interior;
}

void NoteElementDimension(uint32_t id, uint16_t dimension) {
    std::lock_guard<std::mutex> lock(g_lock);
    if(id==g_local) g_localDimension=dimension;
    auto found = g_visuals.find(id);
    if (found != g_visuals.end()) found->second.dimension = dimension;
}

uint16_t DimensionOf(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (id == g_local) return g_localDimension;
    auto found = g_visuals.find(id);
    if (found == g_visuals.end()) return g_localDimension.load();
    if (found->second.kind == 3 && found->second.objectAllDimensions) return g_localDimension.load();
    return found->second.dimension;
}

uint8_t InteriorOf(uint32_t id) {
    std::lock_guard lock(g_lock);
    if(id==g_local) return g_localInterior;
    auto it=g_visuals.find(id); return it==g_visuals.end()?0:it->second.interior;
}
void SetLocalDimension(uint16_t dimension) { g_localDimension = dimension; }
uint16_t LocalDimension() { return g_localDimension.load(); }

void NoteElementModel(uint32_t id, int model) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found != g_visuals.end() && model >= 0) found->second.model = model;
}

void NoteServerElementModel(uint32_t id, int model) {
    if (id == 0 || id == 0xFFFFFFFFu || model <= 0) return;
    std::lock_guard<std::mutex> lock(g_lock);
    g_serverModels[id] = model;
}

int ServerModelOf(uint32_t id) {
    if (id == 0 || id == 0xFFFFFFFFu) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_serverModels.find(id);
    return it == g_serverModels.end() ? 0 : it->second;
}

void NotePickupHideShow(uint32_t id, bool visible, uint16_t model) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 6) return;
    found->second.model = static_cast<int>(model);
    found->second.pickupVisible = visible;
}

void NotePickupVisible(uint32_t id, bool visible) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 6) return;
    found->second.pickupVisible = visible;
}

bool CopyPickupState(uint32_t id, bool& visible, int& model) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 6) return false;
    visible = found->second.pickupVisible;
    model = found->second.model;
    return true;
}

void NoteVehiclePose(uint32_t id, bool hasPos, const float pos[3], bool hasRot, const float rotDeg[3],
                     bool hasHealth, float health) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 2) return;
    if (hasPos && pos && std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2])) {
        found->second.x = pos[0];
        found->second.y = pos[1];
        found->second.z = pos[2];
    }
    if (hasRot && rotDeg && std::isfinite(rotDeg[0]) && std::isfinite(rotDeg[1]) && std::isfinite(rotDeg[2])) {
        constexpr float kDegToRad = 3.14159265f / 180.f;
        found->second.rotX = rotDeg[0];
        found->second.rotY = rotDeg[1];
        found->second.heading = rotDeg[2] * kDegToRad;
    }
    if (hasHealth && std::isfinite(health)) found->second.health = health;
}

void NoteObjectSync(uint32_t id, bool hasPos, const float pos[3], bool hasRot, const float rotRad[3],
                    bool hasHealth, float health) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 3) return;
    if (hasPos && pos) {
        found->second.x = pos[0];
        found->second.y = pos[1];
        found->second.z = pos[2];
    }
    if (hasRot && rotRad) {
        found->second.rotX = rotRad[0];
        found->second.rotY = rotRad[1];
        found->second.heading = rotRad[2];
    }
    if (hasHealth && std::isfinite(health)) found->second.health = health;
}

void SetObjectSyncHosted(uint32_t id, bool hosted) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 3) return;
    found->second.hosted = hosted;
}

bool ObjectSyncHosted(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.kind == 3 && found->second.hosted;
}

size_t CopyHostedObjectIds(uint32_t* out, size_t capacity) {
    std::lock_guard<std::mutex> lock(g_lock);
    size_t count = 0;
    for (const auto& [id, visual] : g_visuals) {
        if (visual.kind != 3 || !visual.hosted) continue;
        if (out && count < capacity) out[count] = id;
        ++count;
    }
    return count;
}

bool CopyBuildingLowLod(uint32_t id, uint32_t& outLowLod) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 23) return false;
    outLowLod = found->second.lowLodId;
    return true;
}

void NoteVehicle(uint32_t id, int model) {
    if (id == 0 || id == 0xFFFFFFFFu || model < 0) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto& stored = g_visuals[id];
    if (stored.kind != 0 && stored.kind != 2) return;
    stored.kind = 2;
    stored.model = model;
    if (stored.generation == 0) stored.generation = ++g_generation;
}

bool SetVehicleColors(uint32_t id, const VehicleColors& colors) {
    std::lock_guard<std::mutex> lock(g_lock);
    const auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 2) return false;
    found->second.vehicleColors = colors;
    return true;
}

int VehicleDoorLockMode(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    const auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.kind == 2 ? found->second.vehicleDoorLock : 1;
}

bool SetVehicleDoorLockMode(uint32_t id, int mode) {
    std::lock_guard<std::mutex> lock(g_lock);
    const auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 2) return false;
    found->second.vehicleDoorLock = mode;
    return true;
}

uint16_t VehicleNitroUpgrade(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_lock);
    const auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.kind == 2 ? found->second.nitroUpgrade : 0;
}

bool SetVehicleNitroUpgrade(uint32_t id, uint16_t upgrade, bool installed) {
    if (!VehicleModels::IsNitroUpgrade(upgrade)) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    const auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 2) return false;
    auto& vehicle = found->second;
    if (installed) {
        if (!VehicleModels::SupportsNitro(vehicle.model)) return false;
        vehicle.nitroUpgrade = upgrade;
    } else {
        if (vehicle.nitroUpgrade != upgrade) return false;
        vehicle.nitroUpgrade = 0;
    }
    // Adding the same upgrade again is also an explicit GTA refill.
    ++vehicle.nitroRevision;
    return true;
}

void NotePlayerSeen(uint32_t id) {
    if (id == 0 || id == 0xFFFFFFFFu || id == g_local) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto& stored = g_visuals[id];
    if (stored.kind == 0) stored.kind = 1;
    if (!stored.generation) stored.generation = ++g_generation;
    PedQueries::Ensure(id, true);
}

void NotePlayerPing(uint32_t id, uint16_t pingMs) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    g_playerPings[id] = pingMs;
}

uint16_t PlayerPing(uint32_t id) {
    if (id == 0 || id == 0xFFFFFFFFu) return 0;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_playerPings.find(id);
    return found != g_playerPings.end() ? found->second : 0;
}

bool IsKnownPlayer(uint32_t id) {
    if (id == 0 || id == 0xFFFFFFFFu || id == g_local) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_nicks.count(id)) return true;
    auto found = g_visuals.find(id);
    return found != g_visuals.end() && found->second.kind == 1;
}

void OnPlayerQuit(uint32_t id, const char* reason) {
    Combat::ForgetShooter(id);
    WorldRPG::Audio::VoiceRuntime::OnPlayerRemoved(id);
    if (id == 0 || id == 0xFFFFFFFFu || id == g_local) return;
    // CClientGame::QuitPlayer calls onClientPlayerQuit before deleting the player.
    if (g_hooks.playerQuit) g_hooks.playerQuit(id, reason ? reason : "Unknown");
    // Leave every team roster (CClientPlayer::~CClientPlayer / SetTeam(nullptr)).
    NotePlayerTeam(id, 0);
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_luaHandleGenerations.erase(id);
        g_visuals.erase(id);
        g_teamOrder.erase(std::remove(g_teamOrder.begin(), g_teamOrder.end(), id), g_teamOrder.end());
        PedQueries::Forget(id);
        g_data.erase(id);
        g_nicks.erase(id);
        g_playerPings.erase(id);
        ForgetElementReferences(id);
    }
    WorldRPG::Sync::PedSyncState::Forget(id);
    Game::ForgetPedNativeTaskState(id);
    // The body is destroyed on the game thread (ApplyRemotePeds g_forget -> DropBody -> DestroyRemotePlayerPed).
    Game::ForgetRemote(id);
    WorldRPG::RemoteVehicle::ForgetElement(id);
    DIAG("PLAYER_QUIT id=%u removed", id);
}

void OnCustomData(const uint8_t* body, size_t length, size_t bits) {
    Net::BitStreamReader reader(body, length, bits);
    uint32_t id = 0, nameLength = 0;
    if (!ReadElementId(reader, id) || !ReadCompressed(reader, 2, nameLength) || nameLength == 0 || nameLength > 128)
        return;
    std::vector<uint8_t> name(nameLength);
    if (!reader.ReadBits(name.data(), nameLength * 8)) return;
    Datum value;
    if (!ReadLuaValue(reader, value)) return;
    DIAG("CUSTOM_DATA id=%u local=%u name=%.*s number=%d boolean=%d value=%g", id,
         g_local.load(std::memory_order_relaxed),
         static_cast<int>(name.size()), reinterpret_cast<const char*>(name.data()), value.number ? 1 : 0,
         value.boolean ? 1 : 0, value.value);
    ElementDataChange change;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        change = ChangeData(id, std::string(name.begin(), name.end()), &value);
    }
    FireDataChanges({change});
}

bool ReadSetElementDataRpc(uint32_t id, Net::BitStreamReader& reader) {
    uint32_t nameLength = 0;
    // MAX_CUSTOMDATA_NAME_LENGTH is 128 (desktop logs and drops a longer name).
    if (!ReadCompressed(reader, 2, nameLength) || nameLength > 128) return false;
    std::vector<uint8_t> name(nameLength);
    if (nameLength && !reader.ReadBits(name.data(), nameLength * 8)) return false;
    Datum value;
    if (!ReadLuaValue(reader, value)) return false;
    ElementDataChange change;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        change = ChangeData(id, std::string(name.begin(), name.end()), &value);
    }
    FireDataChanges({change});
    return true;
}

bool ReadRemoveElementDataRpc(uint32_t id, Net::BitStreamReader& reader) {
    uint32_t nameLength = 0;
    if (!ReadCompressed(reader, 2, nameLength) || nameLength > 128) return false;
    std::vector<uint8_t> name(nameLength);
    if (nameLength && !reader.ReadBits(name.data(), nameLength * 8)) return false;
    bool recursive = false;
    if (!ReadFlag(reader, recursive)) return false;
    // DeleteCustomData fires only when the key existed (CClientEntity.cpp 501-521).
    // Recursive removal from children is not stored on the phone.
    std::vector<ElementDataChange> changes;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto element = g_data.find(id);
        const std::string key(name.begin(), name.end());
        if (element != g_data.end() && element->second.count(key)) changes.push_back(ChangeData(id, key, nullptr));
    }
    FireDataChanges(changes);
    return true;
}

void OnPlayerList(const uint8_t* body, size_t length, size_t bits) {
    {
        // Ground truth for the mobile-peer layout: the first records decode to ids like 6 and 48384 (device
        // 2026-11-14), so the wire differs from CPlayerListPacket::Write before the first ElementID. First 96 bytes.
        static int dumps = 0;
        if (dumps < 3) {
            ++dumps;
            char hex[96 * 2 + 1] = {};
            const size_t n = length < 96 ? length : 96;
            for (size_t i = 0; i < n; ++i) std::snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(body[i]));
            DIAG("PLAYER_LIST body bytes=%zu bits=%zu %s", length, bits, hex);
        }
    }
    // Desktop Packet_PlayerList first reads two strings, AC info and SD info (ReadString: ushort length + bytes,
    // CPacketHandler.cpp 831-834), then the bJustJoined bit. CPlayerListPacket::Write (server) does not write them, so
    // the net module adds them, and their bytes on the mobile peer are not two plain ReadStrings: the captured body
    // (device 2026-11-14) starts 03 00 | 02 00 "-1" | 00 00, and the first record decodes at bit 64
    // (bJustJoined 1, context 1, nick length 17, the real nick). The phone used to start at bit 0, which made every
    // record garbage (ids 6, 48384), so no player model was stored and a CJ player showed as skin 7 until it respawned.
    // Each layout is tried and the one whose first record carries a plausible nick is used.
    auto probe = [&](size_t skip) {
        Net::BitStreamReader r(body, length, bits);
        std::vector<uint8_t> dump((skip + 7) / 8 + 1);
        if (skip && !r.ReadBits(dump.data(), skip)) return false;
        bool flag = false;
        uint32_t pid = 0;
        uint8_t ctx = 0, nl = 0;
        if (!ReadFlag(r, flag) || !ReadElementId(r, pid) || !r.Read(ctx) || !r.Read(nl)) return false;
        if (nl < 1 || nl > 32) return false;
        std::vector<uint8_t> chars(nl);
        if (!r.ReadBits(chars.data(), nl * 8u)) return false;
        for (size_t i = 0; i < chars.size();) {
            const uint8_t b = chars[i];
            if (b < 0x80u) {
                if (b < 0x20u || b == 0x7Fu) return false;
                ++i;
                continue;
            }
            size_t count = 0;
            uint32_t cp = 0;
            if (b >= 0xC2u && b <= 0xDFu) { count = 2; cp = b & 0x1Fu; }
            else if (b >= 0xE0u && b <= 0xEFu) { count = 3; cp = b & 0x0Fu; }
            else if (b >= 0xF0u && b <= 0xF4u) { count = 4; cp = b & 0x07u; }
            else return false;
            if (i + count > chars.size()) return false;
            for (size_t j = 1; j < count; ++j) {
                const uint8_t next = chars[i + j];
                if ((next & 0xC0u) != 0x80u) return false;
                cp = (cp << 6) | (next & 0x3Fu);
            }
            if ((count == 2 && cp < 0x80u) || (count == 3 && cp < 0x800u) || (count == 4 && cp < 0x10000u) ||
                cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu) || (cp >= 0x80u && cp <= 0x9Fu)) {
                return false;
            }
            i += count;
        }
        return true;
    };
    auto stringsAt = [&](size_t start, size_t& end) {
        // Two ReadString from `start` (bits). False when a length runs past the body.
        Net::BitStreamReader r(body, length, bits);
        std::vector<uint8_t> dump((start + 7) / 8 + 1);
        if (start && !r.ReadBits(dump.data(), start)) return false;
        for (int i = 0; i < 2; ++i) {
            uint16_t len = 0;
            if (!r.Read(len) || len > 256 || !SkipBytes(r, len)) return false;
        }
        end = r.GetReadOffsetBits();
        return true;
    };
    size_t skip = 0;
    bool found = false;
    size_t end = 0;
    if (stringsAt(0, end) && probe(end)) { skip = end; found = true; }             // desktop: AC, SD
    if (!found && stringsAt(16, end) && probe(end)) { skip = end; found = true; }  // ushort, then AC, SD (seen live)
    if (!found && probe(0)) { skip = 0; found = true; }                            // no prefix
    if (!found) {
        DIAG("PLAYER_LIST: no layout gives a readable first record (bits=%zu); packet ignored", bits);
        return;
    }
    DIAG("PLAYER_LIST layout: records start at bit %zu", skip);
    Net::BitStreamReader reader(body, length, bits);
    if (skip) {
        std::vector<uint8_t> dump((skip + 7) / 8 + 1);
        if (!reader.ReadBits(dump.data(), skip)) return;
    }
    // bJustJoined: these players have just joined (onClientPlayerJoin, CPacketHandler.cpp 1119-1125).
    bool justJoined = false;
    if (!ReadFlag(reader, justJoined)) return;
    std::vector<uint32_t> joined;
    struct PlayerSeat { uint32_t player, vehicle; uint8_t index; };
    std::vector<PlayerSeat> seats;
    struct PlayerOnFootPose { uint32_t player; float x, y, z, heading; };
    std::vector<PlayerOnFootPose> onFootPoses;
    std::vector<std::pair<uint32_t, Game::PedRpcOp>> weapons;
    struct PlayerListApply {
        uint32_t id = 0;
        uint32_t team = 0xFFFFFFFFu;
        uint8_t alpha = 255;
        uint8_t style = 0;
        uint8_t moveAnim = 0;
        bool hasJetpack = false;
        bool nametagShowing = true;
        bool nametagColorOverridden = false;
        uint8_t nametagR = 255, nametagG = 255, nametagB = 255;
        std::string nametagText;
    };
    std::vector<PlayerListApply> applies;
    std::unique_lock<std::mutex> lock(g_lock);
    int players = 0;
    // No fixed player cap (desktop CPacketHandler::Packet_PlayerList has none).
    while (reader.GetRemainingBits() > 40) {
        uint32_t id = 0;
        uint8_t context = 0, nickLength = 0;
        if (!ReadElementId(reader, id) || !reader.Read(context) || !reader.Read(nickLength) || nickLength > 32)
            break;
        std::string nick(nickLength, '\0');
        if (nickLength && !reader.ReadBits(reinterpret_cast<uint8_t*>(nick.data()), nickLength * 8)) break;
        DIAG("PLAYER_LIST record id=%u context=%u nick=%s bit=%zu", id, static_cast<unsigned>(context), nick.c_str(),
             reader.GetReadOffsetBits());
        uint16_t version = 0;
        uint32_t build = 0;
        if (!reader.Read(version) || !reader.Read(build)) break;
        uint8_t flags = 0;
        if (!reader.Read(flags)) break;
        uint8_t tagLength = 0;
        if (!reader.Read(tagLength)) break;
        std::string nametagText;
        if (tagLength) {
            nametagText.assign(tagLength, '\0');
            if (!reader.ReadBits(reinterpret_cast<uint8_t*>(nametagText.data()), tagLength * 8u)) break;
        }
        uint8_t nametagColor[3] = {255, 255, 255};
        bool nametagColorOverridden = false;
        if (flags & 0x04) {
            if (!reader.ReadBits(nametagColor, 24)) break;
            nametagColorOverridden = true;
        }
        uint8_t moveAnim = 0;
        if (!reader.Read(moveAnim)) { DIAG("PLAYER_LIST id=%u stop at moveAnim bit=%zu", id, reader.GetReadOffsetBits()); break; }
        // bIsSpawned (0x40, the second flag bit): the model, team, pose, dimension, style, alpha, interior, weapons and
        // animation are only on the wire for a spawned player (CPacketHandler.cpp 934-995 and 1043-1104).
        PedQueries::Ensure(id, true);
        if (flags & 0x80) PedQueries::Wasted(id);
        if (!(flags & 0x40)) {
            g_nicks[id] = nick;
            DIAG("PLAYER_LIST id=%u not spawned; record ends after moveAnim", id);
            if (justJoined && id != g_local) joined.push_back(id);
            continue;
        }
        uint32_t model = 0;
        if (!ReadCompressed(reader, 2, model)) { DIAG("PLAYER_LIST id=%u stop at model bit=%zu", id, reader.GetReadOffsetBits()); break; }
        Visual visual;
        visual.kind = 1;
        visual.syncTimeContext = context;
        if (id == g_local) g_localSyncContext = context;
        visual.model = static_cast<int>(model);
        Remember(id, visual);
        g_nicks[id] = nick;
        // Known from here on, so the join fires even if the rest of the record stops early.
        if (justJoined && id != g_local) joined.push_back(id);
        ++players;
        bool hasTeam = false;
        if (!ReadFlag(reader, hasTeam)) break;
        uint32_t teamId = 0xFFFFFFFFu;
        if (hasTeam) {
            if (!ReadElementId(reader, teamId)) break;
        }
        const bool inVehicle = (flags & 0x20) != 0;
        uint32_t vehicle = 0;
        uint8_t seat = 0;
        if (inVehicle) {
            if (!ReadElementId(reader, vehicle) || !reader.ReadBits(&seat, 4)) break;
        } else {
            float x = 0, y = 0, z = 0, heading = 0;
            if (!ReadPosition(reader, x, y, z) || !ReadAngle16(reader, heading)) break;
            g_visuals[id].x = x;
            g_visuals[id].y = y;
            g_visuals[id].z = z;
            g_visuals[id].heading = heading;
            if (id != g_local) onFootPoses.push_back({id, x, y, z, heading});
        }
        uint32_t dimension = 0, alphaRaw = 0;
        uint8_t style = 0, interior = 0;
        if (!ReadCompressed(reader, 2, dimension) || !reader.Read(style)) { DIAG("PLAYER_LIST id=%u stop at dimension/style bit=%zu", id, reader.GetReadOffsetBits()); break; }
        // CClientPlayer::SetDimension (Packet_PlayerList). The local player's entry sets the streamer dimension.
        g_visuals[id].dimension = static_cast<uint16_t>(dimension);
        if (id == g_local) g_localDimension = static_cast<uint16_t>(dimension);
        if (!ReadCompressed(reader, 1, alphaRaw) || !reader.Read(interior)) { DIAG("PLAYER_LIST id=%u stop at alpha/interior bit=%zu", id, reader.GetReadOffsetBits()); break; }
        // SEntityAlphaSync encodes 255 - ucAlpha compressed on the wire (0 -> opaque 255).
        const uint8_t alpha = static_cast<uint8_t>(255u - (alphaRaw & 0xFFu));
        g_visuals[id].interior = interior;
        g_visuals[id].a = static_cast<int>(alpha);
        if (id == g_local) g_localInterior = interior;
        // Flags byte (mobile MSB-first layout used by this reader): bit7 dead, bit6 spawned,
        // bit5 inVehicle, bit4 jetpack, bit3 nametag showing, bit2 nametag color, bit1 headless, bit0 frozen.
        const bool hasJetpack = (flags & 0x10) != 0;
        const bool nametagShowing = (flags & 0x08) != 0;
        bool animated = false;
        for (int slot = 0; slot < 16; ++slot) {
            bool occupied = false;
            if (!ReadFlag(reader, occupied)) { animated = true; break; }
            if (occupied) {
                uint8_t weapon = 0;
                if (!reader.ReadBits(&weapon, 6)) { animated = true; break; }
                Game::PedRpcOp give;
                give.kind = Game::PedRpcOp::Kind::GiveWeapon;
                give.weapon = weapon & 0x3F;
                give.ammo = 1;
                give.queryGeneration = PedQueries::Generation(id);
                weapons.emplace_back(id, give);
            }
        }
        if (animated || !ReadFlag(reader, animated)) { DIAG("PLAYER_LIST id=%u stop at weapons bit=%zu", id, reader.GetReadOffsetBits()); break; }
        // Packet_PlayerList animation block (CPacketHandler.cpp 1084-1104): ReadString block and anim (ushort length +
        // bytes), int time, looped / updatePosition / interruptable / freezeLastFrame bits, int blendTime, taskRestore
        // bit, double startTime, float speed. The reader used to stop the whole packet here, so every player listed
        // after an animated one kept no model (a CJ desktop player then showed as skin 7 after a reconnect).
        // The animation itself is not applied (SetPedAnimation has no hook yet).
        if (animated) {
            std::string block, anim;
            int32_t time = 0, blend = 0;
            double startTime = 0;
            float speed = 0;
            bool looped = false, updatePosition = false, interruptable = false, freezeLast = false, restore = false;
            if (!Entity::PedWire::ReadLengthPrefixedString(reader, block) || !Entity::PedWire::ReadLengthPrefixedString(reader, anim) ||
                !reader.Read(time) || !ReadFlag(reader, looped) || !ReadFlag(reader, updatePosition) ||
                !ReadFlag(reader, interruptable) || !ReadFlag(reader, freezeLast) || !reader.Read(blend) ||
                !ReadFlag(reader, restore) || !reader.ReadBits(reinterpret_cast<uint8_t*>(&startTime), 64) || !reader.Read(speed))
                break;
            DIAG("PLAYER_LIST id=%u animation %s/%s (not applied)", id, block.c_str(), anim.c_str());
        }
        if (inVehicle) seats.push_back({id, vehicle, seat});
        PlayerListApply apply;
        apply.id = id;
        apply.team = teamId;
        apply.alpha = alpha;
        apply.style = style;
        apply.moveAnim = moveAnim;
        apply.hasJetpack = hasJetpack;
        apply.nametagShowing = nametagShowing;
        apply.nametagColorOverridden = nametagColorOverridden;
        apply.nametagR = nametagColor[0];
        apply.nametagG = nametagColor[1];
        apply.nametagB = nametagColor[2];
        apply.nametagText = std::move(nametagText);
        applies.push_back(std::move(apply));
    }
    lock.unlock();
    for (const auto& pose : onFootPoses) {
        RemoteVehicle::ClearOccupant(pose.player);
        Game::EnsureRemoteOnFoot(pose.player);
        Game::NoteRemotePed(pose.player, pose.x, pose.y, pose.z, pose.heading);
    }
    for (const auto& entry : seats) {
        RemoteVehicle::SetOccupant(entry.player, entry.vehicle, entry.index);
        Game::NoteRemoteSeat(entry.player, entry.vehicle, entry.index);
    }
    // Never acquire the game registry lock while holding the world registry.
    for (const auto& [id, give] : weapons) Game::QueuePedRpc(id, give);
    for (const auto& apply : applies) {
        // CPacketHandler::Packet_PlayerList (CPacketHandler.cpp:1024-1071).
        NotePlayerTeam(apply.id, apply.team);
        PedQueries::Jetpack(apply.id, apply.hasJetpack);
        Game::RpcSetAlpha(apply.id, apply.alpha);
        Script::RpcSetPedFightingStyle(apply.id, apply.style);
        Script::RpcSetPedMoveAnim(apply.id, apply.moveAnim);
        if (!apply.nametagText.empty())
            Script::RpcSetPlayerNametagText(apply.id, apply.nametagText, false);
        Script::RpcSetPlayerNametagShowing(apply.id, apply.nametagShowing);
        if (apply.nametagColorOverridden)
            Script::RpcSetPlayerNametagColor(apply.id, apply.nametagR, apply.nametagG, apply.nametagB);
        else
            Script::RpcRemovePlayerNametagColor(apply.id);
    }
    if (players > 0) SW_LOGI("PLAYER_LIST stored %d player model(s), %zu bits left", players, reader.GetRemainingBits());
    if (g_hooks.playerJoin)
        for (uint32_t id : joined) g_hooks.playerJoin(id);
}

void SetLifecycleHooks(const LifecycleHooks& hooks) { g_hooks = hooks; }

// Takes the descriptor ParseResourceStart already built for either layout (desktop or mobile shim),
// so the layout is detected once, in ResourceFiles.cpp, and not read a second time here.
void OnResourceStart(const Net::ResourceStartInfo& info) {
    constexpr uint32_t kInvalidElement = 0xFFFFFFFFu;
    const uint32_t root = info.entityId == kInvalidElement ? 0 : info.entityId;
    SW_LOGI("Resource %s id=%u root=%u", info.name.c_str(), static_cast<unsigned>(info.resourceId), static_cast<unsigned>(root));
    std::lock_guard<std::mutex> lock(g_lock);
    g_resourceRoot = root;
    Visual visual;
    visual.kind = 0;
    Remember(root, visual);
    Remember(info.dynamicEntityId, visual);
}

void ForgetPlaceholder(uint32_t id) {
    if (id == 0 || id == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(g_lock);
    auto found = g_visuals.find(id);
    if (found == g_visuals.end() || found->second.kind != 0) return;
    g_luaHandleGenerations.erase(found->first);
    g_visuals.erase(found);
    ForgetElementReferences(id);
    if (g_resourceRoot == id) g_resourceRoot = 0;
}

// Server objects (ENTITY_ADD type 3) for the game-thread streamer, twice a second.
static void PublishServerObjects() {
    static int frames = 0;
    if (++frames < 30) return;
    frames = 0;
    std::vector<WorldObjects::State> states;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (const auto& [id, visual] : g_visuals) {
            if (visual.kind != 3 || visual.model < 0) continue;
            WorldObjects::State state;
            state.id = id;
            state.model = visual.model;
            state.x = visual.x;
            state.y = visual.y;
            state.z = visual.z;
            state.rx = visual.rotX;
            state.ry = visual.rotY;
            state.rz = visual.heading;
            state.scaleX = visual.objectScaleX;
            state.scaleY = visual.objectScaleY;
            state.scaleZ = visual.objectScaleZ;
            state.dimension = visual.dimension;
            state.interior = visual.interior;
            state.alpha = static_cast<uint8_t>(std::clamp(visual.a, 0, 255));
            state.allDimensions = visual.objectAllDimensions;
            state.frozen = visual.objectFrozen;
            // Low LOD twins (setLowLODElement) are drawn by the high LOD object's
            // CEntity::m_pLod link on desktop; that link is not built here, so they
            // stay out rather than drawing on top of their high LOD object.
            state.visible = !visual.objectLowLod;
            states.push_back(state);
        }
    }
    WorldObjects::Publish(WorldObjects::Source::Server, std::move(states));
}

void Tick(float playerX, float playerY, float playerZ) {
    PublishServerObjects();
#ifdef __ANDROID__
    ResolveBlips();

    struct MarkerDrawCandidate {
        uint64_t key = 0;
        uint32_t rawId = 0;
        int kind = 2; // 0=Checkpoint, 1=Ring, 2=Cylinder, 3=Arrow, 4=Corona
        float x = 0.f, y = 0.f, z = 0.f, size = 1.f;
        int r = 255, g = 255, b = 255, a = 255;
        bool ignoreAlpha = false;
        int icon = 0;
        bool hasTarget = false;
        float targetX = 0.f, targetY = 0.f, targetZ = 0.f;
        bool reflection = false;
        float distSq = 0.f;
    };

    struct BlipDrawCandidate {
        uint64_t key = 0;
        float x = 0.f, y = 0.f, z = 0.f;
        int icon = 0;
        int size = 2;
        int r = 255, g = 0, b = 0, a = 255;
        int ordering = 0;
        float distSq = 0.f;
    };

    struct LiveRadarEntry {
        int handle = 0;
        int icon = -1;
        int size = -1;
        unsigned rgba = 0;
    };

    // Game-thread owned active state for native checkpoints and CRadar blips.
    static std::unordered_map<uint32_t, uint16_t> s_liveCheckpoints;
    static std::unordered_map<uint64_t, LiveRadarEntry> s_liveBlips;

    const uint16_t localDim = g_localDimension.load();
    const uint8_t localInt = g_localInterior.load();

    std::vector<MarkerDrawCandidate> markers3d;
    std::vector<MarkerDrawCandidate> checkpoints;
    std::vector<MarkerDrawCandidate> coronas;
    std::vector<BlipDrawCandidate> blips;

    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_clearBlip) {
            for (int handle : g_staleBlips) g_clearBlip(handle);
        }
        g_staleBlips.clear();

        if (g_resetWorldMarkersAndBlips.exchange(false)) {
            if (g_clearBlip) {
                for (const auto& [key, live] : s_liveBlips) {
                    (void)key;
                    if (live.handle != 0) g_clearBlip(live.handle);
                }
            }
            s_liveBlips.clear();
            if (g_deleteCheckpoint) {
                for (const auto& [cpId, cpType] : s_liveCheckpoints) {
                    g_deleteCheckpoint(cpId, cpType);
                }
            }
            s_liveCheckpoints.clear();
        }

        auto resolveServerAttachedPos = [&](uint32_t id, const Visual& visual, float& x, float& y, float& z, uint16_t& dim) {
            x = visual.x;
            y = visual.y;
            z = visual.z;
            dim = visual.dimension;
            if (visual.attached == 0xFFFFFFFFu) return true;
            float offX = 0.f, offY = 0.f, offZ = 0.f;
            if (auto att = g_attachments.find(id); att != g_attachments.end()) {
                offX = att->second.position[0];
                offY = att->second.position[1];
                offZ = att->second.position[2];
            }
            if (visual.attached == g_local) {
                x = playerX + offX;
                y = playerY + offY;
                z = playerZ + offZ;
                dim = localDim;
                return true;
            }
            if (auto parent = g_visuals.find(visual.attached); parent != g_visuals.end()) {
                float px = parent->second.x, py = parent->second.y, pz = parent->second.z;
                Game::CopyRemotePose(visual.attached, px, py, pz);
                x = px + offX;
                y = py + offY;
                z = pz + offZ;
                dim = parent->second.dimension;
                return true;
            }
            return false;
        };

        for (const auto& [id, visual] : g_visuals) {
            if (visual.kind == 4) {
                float x = 0.f, y = 0.f, z = 0.f;
                uint16_t dim = visual.dimension;
                if (!resolveServerAttachedPos(id, visual, x, y, z, dim)) continue;
                if (dim != localDim || visual.interior != localInt) continue;
                if (visual.size <= 0.01f) continue;
                const float dx = x - playerX, dy = y - playerY, dz = z - playerZ;
                const float distSq = dx * dx + dy * dy + dz * dz;
                if (distSq > 260.f * 260.f) continue;

                MarkerDrawCandidate m;
                m.key = static_cast<uint64_t>(id);
                m.rawId = id;
                m.kind = std::clamp(visual.markerType, 0, 4);
                m.x = x;
                m.y = y;
                m.z = z;
                m.size = visual.size;
                m.r = std::clamp(visual.r, 0, 255);
                m.g = std::clamp(visual.g, 0, 255);
                m.b = std::clamp(visual.b, 0, 255);
                m.a = std::clamp(visual.a, 0, 255);
                m.ignoreAlpha = visual.markerIgnoreAlpha;
                m.icon = std::clamp(visual.icon, 0, 2);
                m.hasTarget = visual.markerHasTarget;
                m.targetX = visual.markerTargetX;
                m.targetY = visual.markerTargetY;
                m.targetZ = visual.markerTargetZ;
                m.distSq = distSq;
                if (m.kind == 0 || m.kind == 1) checkpoints.push_back(m);
                else if (m.kind == 4) coronas.push_back(m);
                else markers3d.push_back(m);
            } else if (visual.kind == 5) {
                float x = 0.f, y = 0.f, z = 0.f;
                uint16_t dim = visual.dimension;
                if (!resolveServerAttachedPos(id, visual, x, y, z, dim)) continue;
                if (dim != localDim || visual.a <= 0) continue;
                const float dx = x - playerX, dy = y - playerY;
                const float distSq = dx * dx + dy * dy;
                const float maxDist = static_cast<float>(visual.blipVisibleDistance);
                if (distSq > maxDist * maxDist) continue;

                BlipDrawCandidate b;
                b.key = static_cast<uint64_t>(id);
                b.x = x;
                b.y = y;
                b.z = z;
                b.icon = std::clamp(visual.icon, 0, 63);
                b.size = std::clamp(static_cast<int>(visual.size), 1, 25);
                b.r = std::clamp(visual.r, 0, 255);
                b.g = std::clamp(visual.g, 0, 255);
                b.b = std::clamp(visual.b, 0, 255);
                b.a = std::clamp(visual.a, 0, 255);
                b.ordering = visual.blipOrdering;
                b.distSq = distSq;
                blips.push_back(b);
            }
        }
    }

    // Merge client-created markers (createMarker in Lua).
    std::vector<Script::ClientMarkerSnapshot> clientMarkers;
    Script::CopyPublishedClientMarkers(clientMarkers);
    for (const auto& cm : clientMarkers) {
        if (cm.dimension != localDim || cm.interior != localInt) continue;
        if (cm.size <= 0.01f) continue;
        const float dx = cm.x - playerX, dy = cm.y - playerY, dz = cm.z - playerZ;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq > 260.f * 260.f) continue;

        MarkerDrawCandidate m;
        m.key = (1ULL << 31) | static_cast<uint64_t>(cm.id);
        m.rawId = (1u << 31) | (cm.id & 0x7FFFFFFFu);
        m.kind = std::clamp(cm.kind, 0, 4);
        m.x = cm.x;
        m.y = cm.y;
        m.z = cm.z;
        m.size = cm.size;
        m.r = std::clamp(cm.r, 0, 255);
        m.g = std::clamp(cm.g, 0, 255);
        m.b = std::clamp(cm.b, 0, 255);
        m.a = std::clamp(cm.a, 0, 255);
        m.ignoreAlpha = cm.ignoreAlpha;
        m.icon = std::clamp(cm.icon, 0, 2);
        m.hasTarget = cm.hasTarget;
        m.targetX = cm.targetX;
        m.targetY = cm.targetY;
        m.targetZ = cm.targetZ;
        m.reflection = cm.reflection;
        m.distSq = distSq;
        if (m.kind == 0 || m.kind == 1) checkpoints.push_back(m);
        else if (m.kind == 4) coronas.push_back(m);
        else markers3d.push_back(m);
    }

    // Merge client-created blips (createBlip / createBlipAttachedTo in Lua).
    std::vector<Script::ClientBlipSnapshot> clientBlips;
    Script::CopyPublishedClientBlips(clientBlips);
    for (const auto& cb : clientBlips) {
        if (cb.dimension != localDim || cb.a <= 0) continue;
        float x = cb.x, y = cb.y, z = cb.z;
        if (cb.attached != 0) {
            if (cb.attached == g_local.load()) {
                x = playerX;
                y = playerY;
                z = playerZ;
            } else {
                Game::CopyRemotePose(cb.attached, x, y, z);
            }
        }
        const float dx = x - playerX, dy = y - playerY;
        const float distSq = dx * dx + dy * dy;
        const float maxDist = static_cast<float>(cb.visibleDistance);
        if (distSq > maxDist * maxDist) continue;

        BlipDrawCandidate b;
        b.key = (1ULL << 32) | static_cast<uint64_t>(cb.id);
        b.x = x;
        b.y = y;
        b.z = z;
        b.icon = std::clamp(cb.icon, 0, 63);
        b.size = std::clamp(cb.size, 1, 25);
        b.r = std::clamp(cb.r, 0, 255);
        b.g = std::clamp(cb.g, 0, 255);
        b.b = std::clamp(cb.b, 0, 255);
        b.a = std::clamp(cb.a, 0, 255);
        b.ordering = cb.ordering;
        b.distSq = distSq;
        blips.push_back(b);
    }

    // 1. Render 3D markers (cylinder = MARKER3D_CYLINDER2 (1), arrow = MARKER3D_ARROW (0)).
    if (g_place3dMarker && !markers3d.empty()) {
        std::sort(markers3d.begin(), markers3d.end(),
                  [](const MarkerDrawCandidate& a, const MarkerDrawCandidate& b) { return a.distSq < b.distSq; });
        const size_t limit = std::min<size_t>(markers3d.size(), 28u);
        for (size_t i = 0; i < limit; ++i) {
            const auto& m = markers3d[i];
            const int alpha = (!m.ignoreAlpha && m.kind == 3) ? 255 : m.a;
            if (alpha <= 0) continue;
            const uint16_t gtaType = (m.kind == 2) ? 1u : 0u;
            const uint32_t styleSig = (static_cast<uint32_t>(gtaType) << 28) ^
                                      (static_cast<uint32_t>(m.r) << 20) ^
                                      (static_cast<uint32_t>(m.g) << 12) ^
                                      (static_cast<uint32_t>(m.b) << 4) ^
                                      static_cast<uint32_t>(alpha) ^
                                      (static_cast<uint32_t>(m.size * 50.f) * 2654435761u);
            const uint64_t markerId = (static_cast<uint64_t>(styleSig) << 32) | (m.key & 0xFFFFFFFFULL);
            Vec3 pos{m.x, m.y, m.z};
            g_place3dMarker(markerId, gtaType, pos, m.size,
                            static_cast<uint8_t>(m.r), static_cast<uint8_t>(m.g),
                            static_cast<uint8_t>(m.b), static_cast<uint8_t>(alpha),
                            1024u, 0.2f, 0, 0.f, 0.f, 0.f, false);
        }
    }

    // 2. Render Checkpoints & Rings (CCheckpoints::PlaceMarker / DeleteCP).
    if (g_placeCheckpoint) {
        std::sort(checkpoints.begin(), checkpoints.end(),
                  [](const MarkerDrawCandidate& a, const MarkerDrawCandidate& b) { return a.distSq < b.distSq; });
        const size_t limit = std::min<size_t>(checkpoints.size(), 24u);
        std::unordered_map<uint32_t, uint16_t> wantedCheckpoints;
        wantedCheckpoints.reserve(limit);
        for (size_t i = 0; i < limit; ++i) {
            const auto& m = checkpoints[i];
            const int alpha = (!m.ignoreAlpha && m.kind == 0) ? 128 : m.a;
            if (alpha <= 0) continue;
            uint16_t cpType = 2u; // CHECKPOINT_EMPTYTUBE
            if (m.kind == 1) cpType = 3u; // CHECKPOINT_TORUS ("ring")
            else if (m.icon == 1) cpType = 0u; // CHECKPOINT_TUBE ("arrow")
            else if (m.icon == 2) cpType = 1u; // CHECKPOINT_ENDTUBE ("finish")
            const uint32_t cpId = 0x1000u + (m.rawId == 0 ? 1u : m.rawId);
            wantedCheckpoints[cpId] = cpType;
        }
        for (auto it = s_liveCheckpoints.begin(); it != s_liveCheckpoints.end();) {
            const auto w = wantedCheckpoints.find(it->first);
            if (w == wantedCheckpoints.end() || w->second != it->second) {
                if (g_deleteCheckpoint) g_deleteCheckpoint(it->first, it->second);
                it = s_liveCheckpoints.erase(it);
            } else {
                ++it;
            }
        }
        for (size_t i = 0; i < limit; ++i) {
            const auto& m = checkpoints[i];
            const int alpha = (!m.ignoreAlpha && m.kind == 0) ? 128 : m.a;
            if (alpha <= 0) continue;
            const uint32_t cpId = 0x1000u + (m.rawId == 0 ? 1u : m.rawId);
            const uint16_t cpType = wantedCheckpoints[cpId];
            Vec3 pos{m.x, m.y, m.z};
            Vec3 dir{1.f, 0.f, 0.f};
            if (m.hasTarget) {
                const float tx = m.targetX - m.x, ty = m.targetY - m.y, tz = m.targetZ - m.z;
                const float len = std::sqrt(tx * tx + ty * ty + tz * tz);
                if (len > 0.001f) dir = Vec3{tx / len, ty / len, tz / len};
            }
            g_placeCheckpoint(cpId, cpType, pos, dir, m.size,
                              static_cast<uint8_t>(m.r), static_cast<uint8_t>(m.g),
                              static_cast<uint8_t>(m.b), static_cast<uint8_t>(alpha),
                              1024u, 0.2f, 0);
            s_liveCheckpoints[cpId] = cpType;
        }
    }

    // 3. Render Coronas (CCoronas::RegisterCorona).
    if (g_registerCorona && !coronas.empty()) {
        std::sort(coronas.begin(), coronas.end(),
                  [](const MarkerDrawCandidate& a, const MarkerDrawCandidate& b) { return a.distSq < b.distSq; });
        const size_t limit = std::min<size_t>(coronas.size(), 48u);
        for (size_t i = 0; i < limit; ++i) {
            const auto& m = coronas[i];
            if (m.a <= 0) continue;
            const Vec3 pos{m.x, m.y, m.z};
            const uint64_t coronaId = 0xC0A00000ULL | (m.key & 0xFFFFFFFFULL);
            g_registerCorona(coronaId, nullptr,
                             static_cast<uint8_t>(m.r), static_cast<uint8_t>(m.g),
                             static_cast<uint8_t>(m.b), static_cast<uint8_t>(m.a),
                             pos, m.size, 220.f, 0u, 0u,
                             static_cast<uint8_t>(m.reflection ? 1u : 0u), 0u, 0u,
                             0.f, false, 0.8f, false, 15.f, false, false);
        }
    }

    // 4. Sync Radar Blips (CRadar).
    if (g_setBlip) {
        std::sort(blips.begin(), blips.end(), [](const BlipDrawCandidate& a, const BlipDrawCandidate& b) {
            if (a.distSq != b.distSq) return a.distSq < b.distSq;
            return a.ordering < b.ordering;
        });
        if (blips.size() > 64u) blips.resize(64u);
        // Sort chosen blips by ordering so higher-ordering blips allocate higher slots.
        std::stable_sort(blips.begin(), blips.end(), [](const BlipDrawCandidate& a, const BlipDrawCandidate& b) {
            return a.ordering < b.ordering;
        });

        std::unordered_map<uint64_t, const BlipDrawCandidate*> activeSet;
        activeSet.reserve(blips.size());
        for (const auto& b : blips) activeSet[b.key] = &b;

        for (auto it = s_liveBlips.begin(); it != s_liveBlips.end();) {
            if (activeSet.find(it->first) == activeSet.end()) {
                if (g_clearBlip && it->second.handle != 0) g_clearBlip(it->second.handle);
                it = s_liveBlips.erase(it);
            } else {
                ++it;
            }
        }

        for (const auto& b : blips) {
            int rr = b.r, gg = b.g, bb = b.b;
            if (rr == 0 && gg == 0 && bb == 0) { rr = 1; gg = 1; bb = 1; }
            const unsigned rgba = (static_cast<unsigned>(rr) << 24u) |
                                  (static_cast<unsigned>(gg) << 16u) |
                                  (static_cast<unsigned>(bb) << 8u) |
                                  static_cast<unsigned>(b.a);
            auto liveIt = s_liveBlips.find(b.key);
            if (liveIt != s_liveBlips.end() && g_radarTrace) {
                const unsigned idx = static_cast<unsigned>(liveIt->second.handle) & 0xFFFFu;
                const uint16_t counter = static_cast<uint16_t>(static_cast<unsigned>(liveIt->second.handle) >> 16u);
                if (idx >= 250u || *reinterpret_cast<const uint16_t*>(g_radarTrace + idx * 0x30u + 0x14u) != counter) {
                    s_liveBlips.erase(liveIt);
                    liveIt = s_liveBlips.end();
                }
            }
            if (liveIt == s_liveBlips.end()) {
                char name[16] = "wrpg";
                const int handle = g_setBlip(4, Vec3{b.x, b.y, b.z}, rgba, 2, name);
                if (handle == 0 || handle == -1) continue;
                LiveRadarEntry entry;
                entry.handle = handle;
                entry.icon = b.icon;
                entry.size = b.size;
                entry.rgba = rgba;
                if (g_setBlipSprite && b.icon > 0) g_setBlipSprite(handle, b.icon);
                if (g_changeBlipColour && b.icon == 0) g_changeBlipColour(handle, rgba);
                if (g_changeBlipScale) g_changeBlipScale(handle, b.size);
                s_liveBlips[b.key] = entry;
            } else {
                LiveRadarEntry& entry = liveIt->second;
                if (g_radarTrace) {
                    const unsigned idx = static_cast<unsigned>(entry.handle) & 0xFFFFu;
                    if (idx < 250u) {
                        auto* tracePos = reinterpret_cast<float*>(g_radarTrace + idx * 0x30u + 0x08u);
                        tracePos[0] = b.x;
                        tracePos[1] = b.y;
                        tracePos[2] = b.z;
                    }
                }
                if (entry.icon != b.icon && g_setBlipSprite) {
                    g_setBlipSprite(entry.handle, b.icon);
                    entry.icon = b.icon;
                }
                if (b.icon == 0 && entry.rgba != rgba && g_changeBlipColour) {
                    g_changeBlipColour(entry.handle, rgba);
                    entry.rgba = rgba;
                }
                if (entry.size != b.size && g_changeBlipScale) {
                    g_changeBlipScale(entry.handle, b.size);
                    entry.size = b.size;
                }
            }
        }
    }
#else
    (void)playerX; (void)playerY; (void)playerZ;
#endif
}

std::string MapSnapshot(float playerX, float playerY, float playerHeading) {
    float minX = -3000.f, maxX = 3000.f, minY = -3000.f, maxY = 3000.f;
    std::vector<std::pair<int, int>> radarTiles;
    Script::CopyRadarMapSnapshotInfo(minX, maxX, minY, maxY, radarTiles);

    std::lock_guard<std::mutex> lock(g_lock);
    char line[128];
    std::string out;
    std::snprintf(line, sizeof(line), "P %.2f %.2f %.3f\n", playerX, playerY, playerHeading);
    out += line;
    std::snprintf(line, sizeof(line), "W %.1f %.1f %.1f %.1f\n", minX, maxX, minY, maxY);
    out += line;
    for (const auto& [col, row] : radarTiles) {
        std::snprintf(line, sizeof(line), "T %d %d\n", col, row);
        out += line;
    }
    int drawn = 0;
    for (const auto& [id, visual] : g_visuals) {
        if (drawn > 200) break;
        if (visual.kind != 4 && visual.kind != 5 && visual.kind != 7) continue;
        float x = visual.x, y = visual.y;
        if (visual.attached != 0xFFFFFFFFu) {
            // CClientRadarMarker.cpp:60-62: attached blip tracks target position + attached offset.
            float offX = 0.f, offY = 0.f;
            if (auto att = g_attachments.find(id); att != g_attachments.end()) {
                offX = att->second.position[0];
                offY = att->second.position[1];
            }
            if (visual.attached == g_local) {
                x = playerX + offX;
                y = playerY + offY;
            } else if (auto parent = g_visuals.find(visual.attached); parent != g_visuals.end()) {
                x = parent->second.x + offX;
                y = parent->second.y + offY;
            }
        }
        if (visual.kind == 7) {
            std::snprintf(line, sizeof(line), "A %.1f %.1f %.1f %.1f %d %d %d %d\n",
                x, y, visual.w, visual.h, visual.r, visual.g, visual.b, visual.a);
        } else {
            std::snprintf(line, sizeof(line), "%c %.1f %.1f %d %d %d %d\n",
                visual.kind == 5 ? 'B' : 'M', x, y, visual.r, visual.g, visual.b, visual.icon);
        }
        out += line;
        ++drawn;
        (void)id;
    }
    const uint16_t localDim = g_localDimension.load();
    std::vector<Script::ClientBlipSnapshot> clientBlips;
    Script::CopyPublishedClientBlips(clientBlips);
    for (const auto& cb : clientBlips) {
        if (drawn > 260) break;
        if (cb.dimension != localDim || cb.a <= 0) continue;
        std::snprintf(line, sizeof(line), "B %.1f %.1f %d %d %d %d\n", cb.x, cb.y, cb.r, cb.g, cb.b, cb.icon);
        out += line;
        ++drawn;
    }
    return out;
}

} // namespace WorldRPG::ServerWorld
