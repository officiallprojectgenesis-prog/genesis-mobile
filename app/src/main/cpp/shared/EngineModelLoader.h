#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace WorldRPG::Script {

// Returns a validated RenderWare chunk including its header.
std::span<const std::uint8_t> FindDffClump(std::span<const std::uint8_t> data);
std::vector<std::uint8_t> ReadDffClump(const char* filepath);
std::span<const std::uint8_t> FindTxdDictionary(std::span<const std::uint8_t> data);
std::vector<std::uint8_t> ReadTxdDictionary(const char* filepath);

struct DffSource {
    std::string path;
    std::vector<std::uint8_t> bytes;
};

void* NativeLoadTXD(std::span<const std::uint8_t> bytes, bool filtering);
bool NativeImportTXD(std::uint16_t model, std::uint64_t asset, void* dictionary);
bool NativeReplaceDFF(std::uint16_t model, std::uint64_t asset, const DffSource& source, bool alpha);
bool NativeRestoreDFF(std::uint16_t model);
bool NativeReplaceCOL(std::uint16_t model, std::span<const std::uint8_t> colBytes);
bool NativeRestoreCOL(std::uint16_t model);
bool NativeLoadIFP(std::span<const std::uint8_t> ifpBytes, std::string* outEngineAlias = nullptr);
bool NativeGetModelTextureNames(std::uint16_t model, std::vector<std::string>& outNames);
void NativeReleaseModelAsset(std::uint64_t asset, void* dictionary);
// engineRequestModel("object" / "vehicle" / "ped", parent): a new model id copied from the
// parent model info, or -1. engineFreeModel: false while an entity still uses it.
int NativeAllocateObjectModel(int parent);
int NativeAllocateVehicleModel(int parent);
int NativeAllocatePedModel(int parent);
int NativeCustomModelParent(int id);
int NativeCustomModelKind(int id);  // 1/5=object, 6=vehicle, 7=ped, 0=none
bool NativeFreeModel(int id);
// RPC 221/222: map a server logical model id onto a free native object slot.
bool NativeBindServerModel(uint16_t logicalId, int parentId, uint8_t type, const std::string& name);
bool NativeFreeServerModel(uint16_t logicalId);
int NativeResolveServerModel(uint16_t logicalId);  // native id or -1
// Parent GTA model for a server logical id (RPC 221), or -1.
int NativeServerModelParent(uint16_t logicalId);
// For outbound vehicle sync: map a non-stock model id to its parent (400-611), else return model.
int ResolveVehicleSyncModel(int model);


} // namespace WorldRPG::Script
