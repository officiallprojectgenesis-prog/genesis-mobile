#pragma once
#include <cstdint>

namespace WorldRPG::Gta {
void InstallWorldShaderHook(void* gtasaHandle);
void TickWorldShaderReplacements();
void* OnWorldTextureRead(void* rwTexture, const char* name);
void PrepareVehicleClumpShaders(void* clump);
void ApplyVehicleClumpShaders(void* clump, uint32_t vehicleId);
}
