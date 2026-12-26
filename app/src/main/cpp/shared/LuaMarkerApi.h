#pragma once
#include <cstdint>
#include <vector>
struct lua_State;
namespace WorldRPG::Script {

struct ClientMarkerSnapshot {
    uint32_t id = 0;
    int kind = 0; // 0=Checkpoint, 1=Ring, 2=Cylinder, 3=Arrow, 4=Corona
    float x = 0.f, y = 0.f, z = 0.f, size = 4.f;
    int r = 0, g = 0, b = 255, a = 255;
    bool ignoreAlpha = false;
    int icon = 0;
    bool hasTarget = false;
    float targetX = 0.f, targetY = 0.f, targetZ = 0.f;
    bool reflection = false;
    uint16_t dimension = 0;
    uint8_t interior = 0;
};

void InstallMarkerLua(lua_State* L);
void MarkerRelease(uint32_t id);
// VM thread: publishes client-created markers with current dimension/interior/alpha for game-thread 3D rendering.
void PublishClientMarkersFromVm();
// Game/any thread: copies latest published client-created markers.
void CopyPublishedClientMarkers(std::vector<ClientMarkerSnapshot>& out);
// Colshape owned by this marker, creating it the way CClientMarker::CreateOfType does.
// 0 when id is not a marker or no resource can own the shape.
uint32_t MarkerColShape(uint32_t id);
}
