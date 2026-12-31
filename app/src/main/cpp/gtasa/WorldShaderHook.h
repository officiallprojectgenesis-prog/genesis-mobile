#pragma once

namespace WorldRPG::Gta {
void InstallWorldShaderHook(void* gtasaHandle);
void TickWorldShaderReplacements();
void* OnWorldTextureRead(void* rwTexture, const char* name);
}
