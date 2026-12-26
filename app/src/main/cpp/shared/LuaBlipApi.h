#pragma once
#include <cstdint>
#include <vector>
struct lua_State;
namespace WorldRPG::Script {

struct ClientBlipSnapshot {
    uint32_t id = 0;
    uint32_t attached = 0;
    float x = 0.f, y = 0.f, z = 0.f;
    int icon = 0;
    int size = 2;
    int r = 255, g = 0, b = 0, a = 255;
    int ordering = 0;
    int visibleDistance = 16383;
    uint16_t dimension = 0;
};

void InstallBlipLua(lua_State* L);
void BlipRelease(uint32_t id);
// VM thread: publishes client-created blips (including attached element world positions & dimensions).
void PublishClientBlipsFromVm(lua_State* L);
// Game/any thread: copies latest published client-created blips.
void CopyPublishedClientBlips(std::vector<ClientBlipSnapshot>& out);
}
