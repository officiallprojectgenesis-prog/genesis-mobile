#include "ControlMask.h"
#include "GameEngine.h"
#include "GameImports.h"
#include "PlayerPedPort.h"
#include "../shared/ControlToggles.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace WorldRPG::Game {

#if defined(__ANDROID__) && defined(__aarch64__)
namespace {

using Controls::Getter;
using Original = int32_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

struct Row {
    Getter getter;
    const char* symbol;
    uintptr_t slot;  // R_AARCH64_JUMP_SLOT offset in libGTASA 2.10 arm64
};

// Every row is a CPad member that returns an integer or bool in w0 and takes no float argument, so one wrapper
// shape serves them all: the six integer argument registers are passed through untouched, the original runs, and
// only w0 is replaced. The slots come from `readelf -r libGTASA.so`; BindImports compares each with dlsym.
constexpr std::array<Row, 44> kRows = {{
    {Getter::PedWalkLeftRight, "_ZN4CPad19GetPedWalkLeftRightEv", 0x841dd0},
    {Getter::PedWalkUpDown, "_ZN4CPad16GetPedWalkUpDownEv", 0x840ec0},
    {Getter::SteeringLeftRight, "_ZN4CPad20GetSteeringLeftRightEv", 0x8467f8},
    {Getter::SteeringUpDown, "_ZN4CPad17GetSteeringUpDownEv", 0x844b98},
    {Getter::Accelerate, "_ZN4CPad13GetAccelerateEv", 0x8479a0},
    {Getter::AccelerateJustDown, "_ZN4CPad21GetAccelerateJustDownEv", 0x8460d0},
    {Getter::Brake, "_ZN4CPad8GetBrakeEv", 0x83e358},
    {Getter::Jump, "_ZN4CPad7GetJumpEv", 0x83fb98},
    {Getter::JumpJustDown, "_ZN4CPad12JumpJustDownEv", 0x840808},
    {Getter::SwimJumpJustDown, "_ZN4CPad16SwimJumpJustDownEv", 0x846c68},
    {Getter::MeleeAttack, "_ZN4CPad14GetMeleeAttackEv", 0x842648},
    {Getter::MeleeAttackJustDown, "_ZN4CPad19MeleeAttackJustDownEv", 0x842190},
    {Getter::Duck, "_ZN4CPad7GetDuckEv", 0x83ef98},
    {Getter::DuckJustDown, "_ZN4CPad12DuckJustDownEP4CPed", 0x844488},
    {Getter::Sprint, "_ZN4CPad9GetSprintEi", 0x8418b8},
    {Getter::SprintJustDown, "_ZN4CPad14SprintJustDownEv", 0x841170},
    {Getter::Weapon, "_ZN4CPad9GetWeaponEP4CPedb", 0x844f50},
    {Getter::WeaponJustDown, "_ZN4CPad14WeaponJustDownEP4CPedbb", 0x848150},
    {Getter::ExitVehicle, "_ZN4CPad14GetExitVehicleEv", 0x843ed8},
    {Getter::ExitVehicleJustDown, "_ZN4CPad19ExitVehicleJustDownEbP8CVehiclebRK7CVector", 0x83e2d8},
    {Getter::Horn, "_ZN4CPad7GetHornEb", 0x8451c0},
    {Getter::HornJustDown, "_ZN4CPad12HornJustDownEv", 0x844d68},
    {Getter::HandBrake, "_ZN4CPad12GetHandBrakeEv", 0x840c28},
    {Getter::LookBehindForPed, "_ZN4CPad19GetLookBehindForPedEv", 0x840df0},
    {Getter::LookBehindForCar, "_ZN4CPad19GetLookBehindForCarEv", 0x83ea78},
    {Getter::LookLeft, "_ZN4CPad11GetLookLeftEb", 0x845588},
    {Getter::LookRight, "_ZN4CPad12GetLookRightEb", 0x843890},
    {Getter::Target, "_ZN4CPad9GetTargetEb", 0x83dda0},
    {Getter::EnterTargeting, "_ZN4CPad17GetEnterTargetingEv", 0x8489c0},
    {Getter::CycleWeaponLeftJustDown, "_ZN4CPad23CycleWeaponLeftJustDownEv", 0x83ef50},
    {Getter::CycleWeaponRightJustDown, "_ZN4CPad24CycleWeaponRightJustDownEv", 0x83fa40},
    {Getter::CycleCameraModeDownJustDown, "_ZN4CPad27CycleCameraModeDownJustDownEv", 0x840920},
    {Getter::ConversationYesJustDown, "_ZN4CPad23ConversationYesJustDownEv", 0x845c88},
    {Getter::ConversationNoJustDown, "_ZN4CPad22ConversationNoJustDownEv", 0x847870},
    {Getter::GroupControlForwardJustDown, "_ZN4CPad27GroupControlForwardJustDownEb", 0x841f98},
    {Getter::GroupControlBackJustDown, "_ZN4CPad24GroupControlBackJustDownEb", 0x83f3a0},
    {Getter::GroupControlForward, "_ZN4CPad22GetGroupControlForwardEbb", 0x8466c0},
    {Getter::GroupControlBack, "_ZN4CPad19GetGroupControlBackEbb", 0x842d70},
    {Getter::SniperZoomIn, "_ZN4CPad12SniperZoomInEv", 0x83e2f8},
    {Getter::SniperZoomOut, "_ZN4CPad13SniperZoomOutEv", 0x83e810},
    {Getter::NextStationJustUp, "_ZN4CPad17NextStationJustUpEv", 0x843578},
    {Getter::LastStationJustUp, "_ZN4CPad17LastStationJustUpEv", 0x83dfe0},
    {Getter::CarGunJustDown, "_ZN4CPad14CarGunJustDownEv", 0x842758},
    {Getter::CarGunFired, "_ZN4CPad14GetCarGunFiredEbb", 0x849750},
}};

std::array<Original, kRows.size()> g_original{};
std::atomic<bool> g_ready{false};
std::atomic<int> g_virtualSteering{0};
std::atomic<int> g_virtualAccelerate{0};
std::atomic<int> g_virtualBrake{0};
std::atomic<bool> g_virtualHandBrake{false};
std::atomic<bool> g_virtualHorn{false};
std::atomic<bool> g_virtualExitVehicle{false};
std::atomic<bool> g_virtualExitJustDown{false};
std::atomic<bool> g_virtualEnterJustDown{false};
std::atomic<int64_t> g_virtualEnterHoldUntilMs{0};
std::atomic<int> g_virtualWalkX{0};
std::atomic<int> g_virtualWalkY{0};
std::atomic<bool> g_virtualSprint{false};
std::atomic<bool> g_virtualJump{false};
std::atomic<bool> g_virtualAttack{false};
std::atomic<bool> g_virtualDuck{false};
std::atomic<bool> g_virtualAim{false};
std::atomic<bool> g_steeringArrowsEnabled{true};

int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <size_t I>
int32_t Gate(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    if (!g_original[I]) return 0;
    int32_t raw = 0;
    if constexpr (kRows[I].getter == Getter::Weapon) {
        ScopedWeaponGateCaller caller(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
        raw = g_original[I](a0, a1, a2, a3, a4, a5);
    } else {
        raw = g_original[I](a0, a1, a2, a3, a4, a5);
    }
    if constexpr (kRows[I].getter == Getter::Horn || kRows[I].getter == Getter::Accelerate ||
                  kRows[I].getter == Getter::Brake) {
        // TEMPORARY DIAG: who reads the driving pad, to find what shows the pedal, brake and horn buttons on foot.
        static std::atomic<int> logged{0};
        if (logged.load(std::memory_order_relaxed) < 40) {
            const void* caller = __builtin_return_address(0);
            Dl_info info{};
            const uintptr_t offset = dladdr(caller, &info) && info.dli_fbase
                ? reinterpret_cast<uintptr_t>(caller) - reinterpret_cast<uintptr_t>(info.dli_fbase) : 0;
            static std::atomic<uintptr_t> lastCaller[3]{};
            const int slot = kRows[I].getter == Getter::Horn ? 0 : kRows[I].getter == Getter::Accelerate ? 1 : 2;
            if (lastCaller[slot].exchange(offset) != offset) {
                logged.fetch_add(1);
                ENGINE_LOGI("DIAG drive pad getter %s caller=%s+0x%zx remote=%d",
                            kRows[I].symbol, info.dli_fname ? info.dli_fname : "?", static_cast<size_t>(offset),
                            InRemoteControlContext() ? 1 : 0);
            }
        }
    }
    // A remote player's body runs CPlayerPed::ProcessControl on a swapped pad (PlayerPedPort.cpp
    // RemotePlayerProcessControl). That pad belongs to the remote player, so the local toggles do not apply to it.
    if (InRemoteControlContext()) return raw;
    if (g_steeringArrowsEnabled.load(std::memory_order_relaxed)) {
        const uint32_t veh = LocalVehicleId();
        const bool inVeh = (veh != 0 && veh != 0xFFFFFFFFu);
        if constexpr (kRows[I].getter == Getter::SteeringLeftRight) {
            raw = g_virtualSteering.load(std::memory_order_relaxed);
        } else if constexpr (kRows[I].getter == Getter::ExitVehicle) {
            if (inVeh) {
                raw = g_virtualExitVehicle.load(std::memory_order_relaxed) ? 1 : 0;
            } else if (SteadyNowMs() <= g_virtualEnterHoldUntilMs.load(std::memory_order_relaxed)) {
                raw = 1;
            }
        } else if constexpr (kRows[I].getter == Getter::ExitVehicleJustDown) {
            if (inVeh) {
                raw = g_virtualExitJustDown.exchange(false, std::memory_order_relaxed) ? 1 : 0;
            } else if (!raw && ConsumeVirtualEnterVehiclePulse()) {
                raw = 1;
            }
        } else if constexpr (kRows[I].getter == Getter::Accelerate ||
                             kRows[I].getter == Getter::AccelerateJustDown ||
                             kRows[I].getter == Getter::Brake ||
                             kRows[I].getter == Getter::HandBrake ||
                             kRows[I].getter == Getter::Horn ||
                             kRows[I].getter == Getter::HornJustDown) {
            if (inVeh) {
                if constexpr (kRows[I].getter == Getter::Accelerate) {
                    raw = g_virtualAccelerate.load(std::memory_order_relaxed);
                } else if constexpr (kRows[I].getter == Getter::AccelerateJustDown) {
                    raw = g_virtualAccelerate.load(std::memory_order_relaxed) > 0 ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::Brake) {
                    raw = g_virtualBrake.load(std::memory_order_relaxed);
                } else if constexpr (kRows[I].getter == Getter::HandBrake) {
                    raw = g_virtualHandBrake.load(std::memory_order_relaxed) ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::Horn ||
                                     kRows[I].getter == Getter::HornJustDown) {
                    raw = g_virtualHorn.load(std::memory_order_relaxed) ? 1 : 0;
                }
            }
        } else if constexpr (kRows[I].getter == Getter::PedWalkLeftRight ||
                             kRows[I].getter == Getter::PedWalkUpDown ||
                             kRows[I].getter == Getter::Sprint ||
                             kRows[I].getter == Getter::SprintJustDown ||
                             kRows[I].getter == Getter::Jump ||
                             kRows[I].getter == Getter::JumpJustDown ||
                             kRows[I].getter == Getter::MeleeAttack ||
                             kRows[I].getter == Getter::MeleeAttackJustDown ||
                             kRows[I].getter == Getter::Weapon ||
                             kRows[I].getter == Getter::WeaponJustDown ||
                             kRows[I].getter == Getter::Duck ||
                             kRows[I].getter == Getter::DuckJustDown ||
                             kRows[I].getter == Getter::Target ||
                             kRows[I].getter == Getter::EnterTargeting) {
            if (!inVeh) {
                if constexpr (kRows[I].getter == Getter::PedWalkLeftRight) {
                    raw = g_virtualWalkX.load(std::memory_order_relaxed);
                } else if constexpr (kRows[I].getter == Getter::PedWalkUpDown) {
                    raw = g_virtualWalkY.load(std::memory_order_relaxed);
                } else if constexpr (kRows[I].getter == Getter::Sprint ||
                                     kRows[I].getter == Getter::SprintJustDown) {
                    raw = g_virtualSprint.load(std::memory_order_relaxed) ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::Jump ||
                                     kRows[I].getter == Getter::JumpJustDown) {
                    raw = g_virtualJump.load(std::memory_order_relaxed) ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::MeleeAttack ||
                                     kRows[I].getter == Getter::MeleeAttackJustDown ||
                                     kRows[I].getter == Getter::Weapon ||
                                     kRows[I].getter == Getter::WeaponJustDown) {
                    raw = g_virtualAttack.load(std::memory_order_relaxed) ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::Duck ||
                                     kRows[I].getter == Getter::DuckJustDown) {
                    raw = g_virtualDuck.load(std::memory_order_relaxed) ? 1 : 0;
                } else if constexpr (kRows[I].getter == Getter::Target ||
                                     kRows[I].getter == Getter::EnterTargeting) {
                    raw = g_virtualAim.load(std::memory_order_relaxed) ? 1 : 0;
                }
            }
        }
    }
    return Controls::MaskGetter(kRows[I].getter, raw);
}

template <size_t... I>
std::array<Import, sizeof...(I)> MakeImports(std::index_sequence<I...>) {
    return {{Import{kRows[I].symbol, kRows[I].slot, reinterpret_cast<void*>(&Gate<I>)}...}};
}

}  // namespace

bool InstallControlMask() {
    if (ControlMaskReady()) return true;
    void* lib = dlopen("libGTASA.so", RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL);
    if (!lib) return false;
    // The wrappers read g_original the moment a slot is stored, so it is filled from dlsym first. BindImports
    // refuses to patch any slot whose current value is not that same address.
    bool symbols = true;
    for (size_t i = 0; i < kRows.size(); ++i) {
        g_original[i] = reinterpret_cast<Original>(dlsym(lib, kRows[i].symbol));
        symbols = symbols && g_original[i] != nullptr;
    }
    auto imports = MakeImports(std::make_index_sequence<kRows.size()>{});
    // JNI_OnLoad runs before the GTA game thread can reach the patched entries.
    const bool installed = symbols && BindImports(lib, imports);
    if (installed) g_ready.store(true, std::memory_order_release);
    else ENGINE_LOGE("Control mask unavailable: a CPad getter slot did not match GTA 2.10");
    dlclose(lib);
    return installed;
}

bool ControlMaskReady() { return g_ready.load(std::memory_order_acquire); }

void SetVirtualSteering(int value) {
    if (value < -128) value = -128;
    if (value > 128) value = 128;
    g_virtualSteering.store(value, std::memory_order_relaxed);
}
int VirtualSteering() { return g_virtualSteering.load(std::memory_order_relaxed); }

void SetVirtualAccelerate(int value) {
    if (value < 0) value = 0;
    if (value > 255) value = 255;
    g_virtualAccelerate.store(value, std::memory_order_relaxed);
}
int VirtualAccelerate() { return g_virtualAccelerate.load(std::memory_order_relaxed); }

void SetVirtualBrake(int value) {
    if (value < 0) value = 0;
    if (value > 255) value = 255;
    g_virtualBrake.store(value, std::memory_order_relaxed);
}
int VirtualBrake() { return g_virtualBrake.load(std::memory_order_relaxed); }

void SetVirtualHandBrake(bool pressed) { g_virtualHandBrake.store(pressed, std::memory_order_relaxed); }
bool VirtualHandBrake() { return g_virtualHandBrake.load(std::memory_order_relaxed); }

void SetVirtualHorn(bool pressed) { g_virtualHorn.store(pressed, std::memory_order_relaxed); }
bool VirtualHorn() { return g_virtualHorn.load(std::memory_order_relaxed); }

void SetVirtualExitVehicle(bool pressed) {
    const bool prev = g_virtualExitVehicle.exchange(pressed, std::memory_order_relaxed);
    if (pressed && !prev) {
        g_virtualExitJustDown.store(true, std::memory_order_relaxed);
    } else if (!pressed) {
        g_virtualExitJustDown.store(false, std::memory_order_relaxed);
    }
}
bool VirtualExitVehicle() { return g_virtualExitVehicle.load(std::memory_order_relaxed); }

void TriggerVirtualEnterVehicle() {
    g_virtualEnterHoldUntilMs.store(SteadyNowMs() + 90, std::memory_order_relaxed);
    g_virtualEnterJustDown.store(true, std::memory_order_relaxed);
    RequestLocalEnterNearestVehicle();
}

bool ConsumeVirtualEnterVehiclePulse() {
    if (!g_virtualEnterJustDown.exchange(false, std::memory_order_relaxed)) return false;
    return SteadyNowMs() <= g_virtualEnterHoldUntilMs.load(std::memory_order_relaxed) + 350;
}

void SetVirtualWalk(int x, int y) {
    if (x < -128) x = -128;
    if (x > 128) x = 128;
    if (y < -128) y = -128;
    if (y > 128) y = 128;
    g_virtualWalkX.store(x, std::memory_order_relaxed);
    g_virtualWalkY.store(y, std::memory_order_relaxed);
}
int VirtualWalkX() { return g_virtualWalkX.load(std::memory_order_relaxed); }
int VirtualWalkY() { return g_virtualWalkY.load(std::memory_order_relaxed); }

void SetVirtualOnFootActions(bool sprint, bool jump, bool attack, bool duck, bool aim) {
    g_virtualSprint.store(sprint, std::memory_order_relaxed);
    g_virtualJump.store(jump, std::memory_order_relaxed);
    g_virtualAttack.store(attack, std::memory_order_relaxed);
    g_virtualDuck.store(duck, std::memory_order_relaxed);
    g_virtualAim.store(aim, std::memory_order_relaxed);
}
bool VirtualSprint() { return g_virtualSprint.load(std::memory_order_relaxed); }
bool VirtualJump() { return g_virtualJump.load(std::memory_order_relaxed); }
bool VirtualAttack() { return g_virtualAttack.load(std::memory_order_relaxed); }
bool VirtualDuck() { return g_virtualDuck.load(std::memory_order_relaxed); }
bool VirtualAim() { return g_virtualAim.load(std::memory_order_relaxed); }

void SetSteeringArrowsEnabled(bool enabled) { g_steeringArrowsEnabled.store(enabled, std::memory_order_relaxed); }
bool SteeringArrowsEnabled() { return g_steeringArrowsEnabled.load(std::memory_order_relaxed); }

#else

bool InstallControlMask() { return false; }
bool ControlMaskReady() { return false; }
void SetVirtualSteering(int) {}
int VirtualSteering() { return 0; }
void SetVirtualAccelerate(int) {}
int VirtualAccelerate() { return 0; }
void SetVirtualBrake(int) {}
int VirtualBrake() { return 0; }
void SetVirtualHandBrake(bool) {}
bool VirtualHandBrake() { return false; }
void SetVirtualHorn(bool) {}
bool VirtualHorn() { return false; }
void SetVirtualExitVehicle(bool) {}
bool VirtualExitVehicle() { return false; }
void TriggerVirtualEnterVehicle() {}
bool ConsumeVirtualEnterVehiclePulse() { return false; }
void SetVirtualWalk(int, int) {}
int VirtualWalkX() { return 0; }
int VirtualWalkY() { return 0; }
void SetVirtualOnFootActions(bool, bool, bool, bool, bool) {}
bool VirtualSprint() { return false; }
bool VirtualJump() { return false; }
bool VirtualAttack() { return false; }
bool VirtualDuck() { return false; }
bool VirtualAim() { return false; }
void SetSteeringArrowsEnabled(bool) {}
bool SteeringArrowsEnabled() { return true; }

#endif

}  // namespace WorldRPG::Game
