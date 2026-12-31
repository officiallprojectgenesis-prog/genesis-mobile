#include "EngineModelLoader.h"
#include "../gtasa/WorldShaderHook.h"

#include <algorithm>
#include <fstream>

namespace WorldRPG::Script {
namespace {

constexpr std::size_t kChunkHeader = 12;
constexpr std::size_t kMaxAssetBytes = 64 * 1024 * 1024;
constexpr std::uint32_t kChunkClump = 0x10;
constexpr std::uint32_t kChunkStruct = 0x01;
constexpr std::uint32_t kChunkNativeTexture = 0x15;
constexpr std::uint32_t kChunkTextureDictionary = 0x16;

std::uint16_t ReadLE16(std::span<const std::uint8_t> bytes) {
    return std::uint16_t(bytes[0]) | (std::uint16_t(bytes[1]) << 8);
}

std::uint32_t ReadLE32(std::span<const std::uint8_t> bytes) {
    return std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8) |
           (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
}

bool IsChunkContainer(std::uint32_t type) {
    switch (type) {
        case 0x03: // Extension (plugin headers and opaque plugin data)
        case 0x06: // Texture
        case 0x07: // Material
        case 0x08: // Material list
        case 0x0E: // Frame list
        case 0x0F: // Geometry
        case kChunkClump:
        case 0x12: // Light
        case 0x14: // Atomic
        case 0x1A: // Geometry list
            return true;
        default:
            return false;
    }
}

bool ValidChunks(std::span<const std::uint8_t> bytes, unsigned depth, bool plugins = false) {
    if (depth > 12) return false;
    while (!bytes.empty()) {
        if (bytes.size() < kChunkHeader) return false;
        const auto type = ReadLE32(bytes);
        const auto length = ReadLE32(bytes.subspan(4));
        if (length > bytes.size() - kChunkHeader) return false;
        if (!plugins && IsChunkContainer(type) &&
            !ValidChunks(bytes.subspan(kChunkHeader, length), depth + 1, type == 0x03))
            return false;
        bytes = bytes.subspan(kChunkHeader + length);
    }
    return true;
}

std::span<const std::uint8_t> FindChunk(std::span<const std::uint8_t> bytes, std::uint32_t wanted) {
    if (bytes.size() > kMaxAssetBytes) return {};
    while (bytes.size() >= kChunkHeader) {
        const auto length = ReadLE32(bytes.subspan(4));
        if (length > bytes.size() - kChunkHeader) return {};
        const auto chunk = bytes.first(kChunkHeader + length);
        if (ReadLE32(chunk) == wanted) return chunk;
        bytes = bytes.subspan(chunk.size());
    }
    return {};
}

using FindAsset = std::span<const std::uint8_t> (*)(std::span<const std::uint8_t>);

std::vector<std::uint8_t> ReadFileChunk(const char* path, FindAsset find) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < static_cast<std::streamoff>(kChunkHeader) || size > static_cast<std::streamoff>(kMaxAssetBytes)) return {};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!file.seekg(0) || !file.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
    const auto chunk = find(bytes);
    if (chunk.empty()) return {};
    bytes.erase(bytes.begin(), bytes.begin() + (chunk.data() - bytes.data()));
    bytes.resize(chunk.size());
    return bytes;
}

// Desktop D3D8/D3D9 textures use the native raster header and length-prefixed mip levels.
// Decoded in C++ to 32-bit RGBA8888 single-mip GLES rasters in NativeLoadTXD so PowerVR GPUs
// never hit 16bpp untwiddle / inconsistent mipmap crashes.
bool ValidD3D9Texture(std::span<const std::uint8_t> data) {
    if (data.size() < 88) return false;
    const auto platform = ReadLE32(data);
    const auto rasterFormat = ReadLE32(data.subspan(72));
    const auto format = ReadLE32(data.subspan(76));
    unsigned width = ReadLE16(data.subspan(80));
    unsigned height = ReadLE16(data.subspan(82));
    const unsigned depth = data[84];
    const unsigned mipCount = data[85];
    const unsigned compFlags = data[87];
    if (!width || !height || width > 4096 || height > 4096 || !mipCount || mipCount > 14) return false;

    const bool pal8 = (rasterFormat & 0x2000u) != 0;
    const bool pal4 = (rasterFormat & 0x4000u) != 0;
    unsigned blockBytes = 0;
    unsigned pixelBytes = 0;
    if (platform == 9) {
        if (format == 0x31545844u) blockBytes = 8; // DXT1
        else if (format == 0x32545844u || format == 0x33545844u ||
                 format == 0x34545844u || format == 0x35545844u) blockBytes = 16; // DXT2..5
        else if (pal8) pixelBytes = 1;
        else if (pal4) pixelBytes = 1;
        else if (format == 21 || format == 22 || format == 32) pixelBytes = 4;
        else if (format == 23 || format == 24 || format == 25 || format == 26 || format == 51) pixelBytes = 2;
        else if (format == 28 || format == 50) pixelBytes = 1;
        else return false;
    } else if (platform == 8) {
        if (compFlags == 1) blockBytes = 8;
        else if (compFlags >= 2 && compFlags <= 5) blockBytes = 16;
        else if (pal8 || pal4) pixelBytes = 1;
        else if (depth == 32) pixelBytes = 4;
        else if (depth == 24) pixelBytes = 3;
        else if (depth == 16) pixelBytes = 2;
        else if (depth == 8) pixelBytes = 1;
        else return false;
    } else {
        return true;
    }

    std::size_t offset = 88;
    if (pal8) {
        if (data.size() < offset + 1024) return false;
        offset += 1024;
    } else if (pal4) {
        const std::size_t palBytes = (platform == 8 && depth == 4) ? 64u : 128u;
        if (data.size() < offset + palBytes) return false;
        if (data.size() >= offset + 128 && ReadLE32(data.subspan(offset + 64)) > width * height) {
            offset += 128;
        } else {
            offset += 64;
        }
    }

    for (unsigned mip = 0; mip < mipCount; ++mip) {
        if (offset + 4 > data.size()) return false;
        const auto size = ReadLE32(data.subspan(offset));
        offset += 4;
        if (size > data.size() - offset) return false;
        if (mip == 0) {
            const std::size_t expected = blockBytes
                ? static_cast<std::size_t>((width + 3) / 4) * ((height + 3) / 4) * blockBytes
                : (pal4 && depth == 4 ? (static_cast<std::size_t>(width) * height + 1) / 2
                                      : static_cast<std::size_t>(width) * height * pixelBytes);
            if (size < expected) return false;
        }
        offset += size;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    return true;
}

} // namespace

std::span<const std::uint8_t> FindDffClump(std::span<const std::uint8_t> data) {
    const auto clump = FindChunk(data, kChunkClump);
    if (clump.size() < 2 * kChunkHeader + 4) return {};
    const auto payload = clump.subspan(kChunkHeader);
    // RenderWare expects the clump struct first, followed by its child chunks.
    if (ReadLE32(payload) != kChunkStruct || ReadLE32(payload.subspan(4)) < 4 || !ValidChunks(payload, 0)) return {};
    return clump;
}

std::vector<std::uint8_t> ReadDffClump(const char* filepath) {
    return ReadFileChunk(filepath, FindDffClump);
}

std::span<const std::uint8_t> FindTxdDictionary(std::span<const std::uint8_t> data) {
    const auto dictionary = FindChunk(data, kChunkTextureDictionary);
    constexpr std::size_t kDictHeader = 2 * kChunkHeader + 4;
    if (dictionary.size() < kDictHeader) return {};
    auto payload = dictionary.subspan(kChunkHeader);
    // The GTA dictionary reader reads the struct into a four-byte local.
    if (ReadLE32(payload) != kChunkStruct || ReadLE32(payload.subspan(4)) != 4 || !ValidChunks(payload, 0)) return {};
    unsigned textures = ReadLE16(payload.subspan(kChunkHeader));
    if (!textures) return {};
    payload = dictionary.subspan(kDictHeader);
    for (; textures > 0; --textures) {
        if (payload.size() < 2 * kChunkHeader + 4 || ReadLE32(payload) != kChunkNativeTexture) return {};
        const auto length = ReadLE32(payload.subspan(4));
        if (length < kChunkHeader + 4 || length > payload.size() - kChunkHeader) return {};
        const auto native = payload.subspan(kChunkHeader, length);
        if (ReadLE32(native) != kChunkStruct || !ValidChunks(native, 0)) return {};
        const auto structLength = ReadLE32(native.subspan(4));
        if (structLength < 4) return {};
        const auto raster = native.subspan(kChunkHeader, structLength);
        const auto platformId = ReadLE32(raster);
        if ((platformId == 9 || platformId == 8) && !ValidD3D9Texture(raster)) return {};
        payload = payload.subspan(kChunkHeader + length);
    }
    if (!payload.empty() && ReadLE32(payload) != 0x03) return {};
    return dictionary;
}

std::vector<std::uint8_t> ReadTxdDictionary(const char* filepath) {
    return ReadFileChunk(filepath, FindTxdDictionary);
}

} // namespace WorldRPG::Script

#if defined(__ANDROID__)
#include "../gtasa/GameTasks.h"
#include "../hook/MemoryPatcher.h"
#include "ModelInfoRead.h"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace WorldRPG::Script {
namespace {

struct RwStream;
struct RpClump;
struct RpAtomic;
struct RwImage;
struct RwRaster;
struct RwTexture;
struct RwTexDictionary;

constexpr int kStreamMemory = 3;
constexpr int kStreamRead = 1;
constexpr unsigned kVehicleModel = 6;
constexpr unsigned kPedModel = 7;

// libGTASA's _rwStreamInitialize reads the pointer and 32-bit size at 0 and 8.
struct RwMemory {
    const void* bytes;
    std::uint32_t length;
};
static_assert(offsetof(RwMemory, length) == 8);

template <typename T>
T& Field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(object) + offset);
}

using LoadModel = bool (*)(RwStream*, std::uint32_t);
using ReadTexture = RwTexture* (*)(const char*, const char*);
using ReadClump = RpClump* (*)(RwStream*);
using ReadDictionary = RwTexDictionary* (*)(RwStream*);

struct RenderWare {
    void** engineInstance = nullptr;
    void** models = nullptr;
    const std::uint8_t* streamingInfo = nullptr;
    void (*removeModel)(int) = nullptr;
    void (*requestModel)(int, int) = nullptr;
    RwStream* (*open)(int, int, const void*) = nullptr;
    int (*close)(RwStream*, void*) = nullptr;
    int (*findChunk)(RwStream*, std::uint32_t, std::uint32_t*, std::uint32_t*) = nullptr;
    RwTexture* (*findTexture)(RwTexDictionary*, const char*) = nullptr;
    RwTexDictionary* (*forEachTexture)(const RwTexDictionary*, RwTexture* (*)(RwTexture*, void*), void*) = nullptr;
    RwTexture* (*detachTexture)(RwTexture*) = nullptr;
    int (*destroyTexture)(RwTexture*) = nullptr;
    ReadDictionary readDictionary = nullptr;
    ReadDictionary readFilteredDictionary = nullptr;
    int (*destroyDictionary)(RwTexDictionary*) = nullptr;
    int (*destroyClump)(RpClump*) = nullptr;
    int (*atomicCount)(RpClump*) = nullptr;
    RpAtomic* (*firstAtomic)(RpClump*) = nullptr;
    void* (*geometrySkin)(void*) = nullptr;
    void* (*skinHierarchy)(RpClump*) = nullptr;

    // Pure 32-bit RGBA8888 single-mip GLES dictionary builders (prevents PowerVR 16bpp untwiddle crashes).
    RwTexDictionary* (*createDictionary)() = nullptr;
    RwTexture* (*addTexture)(RwTexDictionary*, RwTexture*) = nullptr;
    RwImage* (*createImage)(int, int, int) = nullptr;
    RwImage* (*allocateImagePixels)(RwImage*) = nullptr;
    int (*destroyImage)(RwImage*) = nullptr;
    RwRaster* (*createRaster)(int, int, int, int) = nullptr;
    RwRaster* (*rasterSetFromImage)(RwRaster*, RwImage*) = nullptr;
    RwTexture* (*createTexture)(RwRaster*) = nullptr;
    RwTexture* (*setTextureName)(RwTexture*, const char*) = nullptr;
    RwTexture* (*setTextureMaskName)(RwTexture*, const char*) = nullptr;

    LoadModel loadClump = nullptr;
    LoadModel loadAtomic = nullptr;
    ReadClump readClump = nullptr;
    ReadTexture readTexture = nullptr;
};

RenderWare rw;
Hook::MemoryPatcher hooks;

struct ImportedTxd {
    std::uint64_t asset;
    RwTexDictionary* dictionary;
};
struct Replacement {
    std::uint64_t asset;
    DffSource source;
    bool alpha;
    std::optional<bool> originalAlpha;
    bool logged = false;
};
struct ModelAssets {
    std::optional<Replacement> replacement;
    std::vector<ImportedTxd> textures;
};

// CStreaming::ConvertBufferToObject calls the loaders synchronously on the game thread.
thread_local std::unordered_map<std::uint16_t, ModelAssets> modelAssets;
std::unordered_map<int, void*> customModels;  // engineRequestModel slots this client owns
std::mutex customModelMetaMu;
std::unordered_map<int, int> customModelParents;  // native slot -> parent GTA model
std::unordered_map<int, int> customModelKinds;    // native slot -> ModelType (1/5=obj, 6=veh, 7=ped)
std::unordered_map<std::uint16_t, int> serverLogicalModels;  // RPC 221 logical → native slot
std::unordered_map<std::uint16_t, int> serverLogicalParents;  // RPC 221 logical → parent GTA model
thread_local std::unordered_set<std::uint16_t> pendingRefreshes;
thread_local bool refreshQueued = false;
thread_local const std::vector<ImportedTxd>* currentTextures = nullptr;
thread_local RwStream* replacementStream = nullptr;
thread_local bool replacementIsPed = false;

void* GetModel(std::uint32_t id) {
    return rw.models && id < Models::kStockModelCount ? rw.models[id] : nullptr;
}

unsigned ModelType(void* model) {
    // CFileLoader::LoadClumpFile, 0x4d057c, uses GetModelType at vtable+0x28.
    return Field<std::uint8_t (*)(void*)>(*static_cast<void**>(model), 0x28)(model);
}

void SetAlpha(void* model, bool enabled) {
    // Draw-last bit in CBaseModelInfo::m_flags, see ModelInfoRead.
    auto& flags = Field<std::uint16_t>(model, 0x2c);
    flags = enabled ? flags | 2u : flags & ~2u;
}

void RestoreAlpha(std::uint16_t model, const Replacement& replacement) {
    if (void* info = GetModel(model); info && replacement.originalAlpha.has_value())
        SetAlpha(info, *replacement.originalAlpha);
}

RwStream* OpenMemory(std::span<const std::uint8_t> bytes) {
    const RwMemory memory{bytes.data(), static_cast<std::uint32_t>(bytes.size())};
    return rw.open(kStreamMemory, kStreamRead, &memory);
}

RwTexture* ReadModelTexture(const char* name, const char* mask) {
    if (name && currentTextures) {
        for (auto it = currentTextures->rbegin(); it != currentTextures->rend(); ++it) {
            if (auto* texture = rw.findTexture(it->dictionary, name)) {
                // RwTextureRead (0x274310) increments refCount for a dictionary hit.
                if (auto* rep = static_cast<RwTexture*>(WorldRPG::Gta::OnWorldTextureRead(texture, name))) {
                    ++Field<int>(rep, 0x64);
                    return rep;
                }
                ++Field<int>(texture, 0x64);
                return texture;
            }
        }
    }
    RwTexture* result = rw.readTexture(name, mask);
    if (result && name) {
        if (auto* rep = static_cast<RwTexture*>(WorldRPG::Gta::OnWorldTextureRead(result, name))) {
            ++Field<int>(rep, 0x64);
            return rep;
        }
    }
    return result;
}

RpClump* ReadReplacementClump(RwStream* stream) {
    auto* clump = rw.readClump(stream);
    if (!clump || stream != replacementStream) return clump;
    bool valid = rw.atomicCount(clump) > 0;
    if (valid && replacementIsPed) {
        // CClumpModelInfo::SetClump (0x45b8dc-0x45b93c) binds the frame
        // hierarchy to the first atomic's skin after the clump is decoded.
        auto* atomic = rw.firstAtomic(clump);
        auto* geometry = atomic ? Field<void*>(atomic, 0x30) : nullptr;
        valid = geometry && rw.geometrySkin(geometry) && rw.skinHierarchy(clump);
    }
    if (!valid) {
        rw.destroyClump(clump);
        return nullptr;
    }
    return clump;
}

bool LoadWithOverrides(RwStream* stock, std::uint32_t id, LoadModel loader) {
    if (id >= Models::kStockModelCount) return loader(stock, id);
    auto it = modelAssets.find(static_cast<std::uint16_t>(id));
    void* model = GetModel(id);
    if (it == modelAssets.end() || !model) return loader(stock, id);

    auto& assets = it->second;
    const auto* previousTextures = std::exchange(currentTextures, &assets.textures);
    bool loaded = false;
    if (assets.replacement) {
        auto& replacement = *assets.replacement;
        const auto& source = replacement.source;
        const auto disk = source.path.empty() ? std::vector<std::uint8_t>{} : ReadDffClump(source.path.c_str());
        const auto& data = source.path.empty() ? source.bytes : disk;
        if (!data.empty()) {
            if (auto* stream = OpenMemory(data)) {
                auto* before = std::exchange(replacementStream, stream);
                const bool wasPed = std::exchange(replacementIsPed, ModelType(model) == kPedModel);
                loaded = loader(stream, id);
                replacementStream = before;
                replacementIsPed = wasPed;
                rw.close(stream, nullptr);
            }
        }
        if (loaded) {
            if (!replacement.originalAlpha.has_value())
                replacement.originalAlpha = (Field<std::uint16_t>(model, 0x2c) & 2u) != 0;
            SetAlpha(model, replacement.alpha);
        }
        if (!replacement.logged) {
            if (loaded) HOOK_LOGI("RenderWare: applied resource DFF to model %u", id);
            else HOOK_LOGE("RenderWare: could not apply resource DFF to model %u (%s)", id,
                           source.path.empty() ? "raw data" : source.path.c_str());
            replacement.logged = true;
        }
    }
    if (!loaded) loaded = loader(stock, id);
    currentTextures = previousTextures;
    if (loaded) pendingRefreshes.erase(static_cast<std::uint16_t>(id));
    return loaded;
}

bool LoadClumpModel(RwStream* stream, std::uint32_t id) {
    return LoadWithOverrides(stream, id, rw.loadClump);
}

bool LoadAtomicModel(RwStream* stream, std::uint32_t id) {
    return LoadWithOverrides(stream, id, rw.loadAtomic);
}

bool ResolveRenderWare() {
    if (rw.open) return rw.engineInstance && *rw.engineInstance;
    void* lib = dlopen("libGTASA.so", RTLD_NOW | RTLD_NOLOAD);
    if (!lib) return false;
    RenderWare symbols;
    const auto resolve = [lib](auto& entry, const char* symbol) {
        entry = reinterpret_cast<std::remove_reference_t<decltype(entry)>>(dlsym(lib, symbol));
        return entry != nullptr;
    };
    const bool ready =
        resolve(symbols.engineInstance, "RwEngineInstance") &&
        resolve(symbols.models, "_ZN10CModelInfo16ms_modelInfoPtrsE") &&
        resolve(symbols.streamingInfo, "_ZN10CStreaming16ms_aInfoForModelE") &&
        resolve(symbols.removeModel, "_ZN10CStreaming11RemoveModelEi") &&
        resolve(symbols.requestModel, "_ZN10CStreaming12RequestModelEii") &&
        resolve(symbols.open, "_Z12RwStreamOpen12RwStreamType18RwStreamAccessTypePKv") &&
        resolve(symbols.close, "_Z13RwStreamCloseP8RwStreamPv") &&
        resolve(symbols.findChunk, "_Z17RwStreamFindChunkP8RwStreamjPjS1_") &&
        resolve(symbols.findTexture, "_Z31RwTexDictionaryFindNamedTextureP15RwTexDictionaryPKc") &&
        resolve(symbols.forEachTexture, "_Z29RwTexDictionaryForAllTexturesPK15RwTexDictionaryPFP9RwTextureS3_PvES4_") &&
        resolve(symbols.detachTexture, "_Z28RwTexDictionaryRemoveTextureP9RwTexture") &&
        resolve(symbols.destroyTexture, "_Z16RwTextureDestroyP9RwTexture") &&
        resolve(symbols.readDictionary, "_Z25RwTexDictionaryStreamReadP8RwStream") &&
        resolve(symbols.readFilteredDictionary, "_Z28RwTexDictionaryGtaStreamReadP8RwStream") &&
        resolve(symbols.destroyDictionary, "_Z22RwTexDictionaryDestroyP15RwTexDictionary") &&
        resolve(symbols.destroyClump, "_Z14RpClumpDestroyP7RpClump") &&
        resolve(symbols.atomicCount, "_Z20RpClumpGetNumAtomicsP7RpClump") &&
        resolve(symbols.firstAtomic, "_Z14GetFirstAtomicP7RpClump") &&
        resolve(symbols.geometrySkin, "RpSkinGeometryGetSkin") &&
        resolve(symbols.skinHierarchy, "_Z25GetAnimHierarchyFromClumpP7RpClump");
    // Optional RGBA8888 builder symbols (present in libGTASA.so 2.10 arm64).
    resolve(symbols.createDictionary, "_Z21RwTexDictionaryCreatev");
    resolve(symbols.addTexture, "_Z25RwTexDictionaryAddTextureP15RwTexDictionaryP9RwTexture");
    resolve(symbols.createImage, "_Z13RwImageCreateiii");
    resolve(symbols.allocateImagePixels, "_Z21RwImageAllocatePixelsP7RwImage");
    resolve(symbols.destroyImage, "_Z14RwImageDestroyP7RwImage");
    resolve(symbols.createRaster, "_Z14RwRasterCreateiiii");
    resolve(symbols.rasterSetFromImage, "_Z20RwRasterSetFromImageP8RwRasterP7RwImage");
    resolve(symbols.createTexture, "_Z15RwTextureCreateP8RwRaster");
    resolve(symbols.setTextureName, "_Z16RwTextureSetNameP9RwTexturePKc");
    resolve(symbols.setTextureMaskName, "_Z20RwTextureSetMaskNameP9RwTexturePKc");
    dlclose(lib);
    if (!ready) return false;
    rw = symbols;
    return *rw.engineInstance != nullptr;
}

template <typename Fn>
bool InstallHook(void* lib, const char* symbol, Fn replacement, Fn& original,
                 const std::array<std::uint32_t, 4>& prologue) {
    if (original) return true;
    void* target = dlsym(lib, symbol);
    // The trampoline copies these instructions verbatim. Reject unknown code
    // before patching; these arm64 GTA 2.10 prologues have no PC-relative instructions.
    if (!target || std::memcmp(target, prologue.data(), sizeof(prologue)) != 0) {
        HOOK_LOGE("RenderWare: unsupported prologue for %s", symbol);
        return false;
    }
    const auto hook = hooks.installHook(reinterpret_cast<std::uintptr_t>(target),
                                        reinterpret_cast<std::uintptr_t>(replacement));
    if (!hook.success) return false;
    original = reinterpret_cast<Fn>(hook.trampolineAddress);
    return true;
}

bool EnableOverrides() {
    if (!ResolveRenderWare()) return false;
    if (rw.loadAtomic && rw.loadClump) return true;
    void* lib = dlopen("libGTASA.so", RTLD_NOW | RTLD_NOLOAD);
    if (!lib) return false;
    const bool ready =
        InstallHook(lib, "_Z13RwTextureReadPKcS0_", ReadModelTexture, rw.readTexture,
                    {0xa9bd57f6, 0xa9014ff4, 0xa9027bfd, 0x910083fd}) &&
        InstallHook(lib, "_Z17RpClumpStreamReadP8RwStream", ReadReplacementClump, rw.readClump,
                    {0xd102c3ff, 0xa90667fa, 0xa9075ff8, 0xa90857f6}) &&
        InstallHook(lib, "_ZN11CFileLoader13LoadClumpFileEP8RwStreamj", LoadClumpModel, rw.loadClump,
                    {0xa9bc5ff8, 0xa90157f6, 0xa9024ff4, 0xa9037bfd}) &&
        InstallHook(lib, "_ZN11CFileLoader14LoadAtomicFileEP8RwStreamj", LoadAtomicModel, rw.loadAtomic,
                    {0xa9bd57f6, 0xa9014ff4, 0xa9027bfd, 0x910083fd});
    dlclose(lib);
    return ready;
}

bool RefreshWhenUnused(std::uint16_t id) {
    void* model = GetModel(id);
    if (!model) return true;
    // CStreaming::RemoveModel (0x392014) reads the state at stride 0x14 + 0x10.
    const auto* stream = rw.streamingInfo + 0x14 * id;
    const auto state = stream[0x10];
    if (state == 4) return false; // Two-phase load still owns the model.
    if (state != 1) return true;  // Normal streaming will use the new override.
    // CBaseModelInfo::AddRef (0x45b528) uses the halfword at +0x22.
    if (Field<std::uint16_t>(model, 0x22) != 0) return false;
    const auto flags = stream[6];
    rw.removeModel(id);
    if (flags & 0x0e) rw.requestModel(id, flags); // Game/mission required or kept in memory.
    return true;
}

void RefreshModel(std::uint16_t id) {
    if (RefreshWhenUnused(id)) {
        pendingRefreshes.erase(id);
        return;
    }
    pendingRefreshes.insert(id);
    if (refreshQueued) return;
    refreshQueued = true;
    GameTasks::Defer([] {
        std::erase_if(pendingRefreshes, RefreshWhenUnused);
        refreshQueued = !pendingRefreshes.empty();
        return !refreshQueued;
    });
}

void DecodeRgb565(std::uint16_t c, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) {
    const unsigned rv = (c >> 11) & 0x1Fu;
    const unsigned gv = (c >> 5) & 0x3Fu;
    const unsigned bv = c & 0x1Fu;
    r = static_cast<std::uint8_t>((rv << 3) | (rv >> 2));
    g = static_cast<std::uint8_t>((gv << 2) | (gv >> 4));
    b = static_cast<std::uint8_t>((bv << 3) | (bv >> 2));
}

void DecodeDxtColorBlock(const std::uint8_t* src, std::uint8_t colors[4][4], bool dxt1PunchAlpha) {
    const std::uint16_t c0 = static_cast<std::uint16_t>(src[0] | (src[1] << 8));
    const std::uint16_t c1 = static_cast<std::uint16_t>(src[2] | (src[3] << 8));
    DecodeRgb565(c0, colors[0][0], colors[0][1], colors[0][2]);
    colors[0][3] = 255;
    DecodeRgb565(c1, colors[1][0], colors[1][1], colors[1][2]);
    colors[1][3] = 255;
    if (c0 > c1 || !dxt1PunchAlpha) {
        for (int ch = 0; ch < 3; ++ch) {
            colors[2][ch] = static_cast<std::uint8_t>((2u * colors[0][ch] + colors[1][ch] + 1u) / 3u);
            colors[3][ch] = static_cast<std::uint8_t>((colors[0][ch] + 2u * colors[1][ch] + 1u) / 3u);
        }
        colors[2][3] = 255;
        colors[3][3] = 255;
    } else {
        for (int ch = 0; ch < 3; ++ch) {
            colors[2][ch] = static_cast<std::uint8_t>((colors[0][ch] + colors[1][ch]) / 2u);
            colors[3][ch] = 0;
        }
        colors[2][3] = 255;
        colors[3][3] = 0;
    }
}

bool DecodeDesktopRasterMip0(std::span<const std::uint8_t> raster,
                             unsigned& outW, unsigned& outH,
                             std::uint8_t& outFilter, std::uint8_t& outUvAddr,
                             char (&outName)[33], char (&outMask)[33],
                             std::vector<std::uint8_t>& outRgba) {
    if (raster.size() < 88) return false;
    const auto platform = ReadLE32(raster);
    if (platform != 9 && platform != 8) return false;
    outFilter = raster[4];
    outUvAddr = raster[5];
    std::memcpy(outName, raster.data() + 8, 32);
    outName[32] = '\0';
    std::memcpy(outMask, raster.data() + 40, 32);
    outMask[32] = '\0';

    const auto rasterFormat = ReadLE32(raster.subspan(72));
    const auto d3dFormat = ReadLE32(raster.subspan(76));
    outW = ReadLE16(raster.subspan(80));
    outH = ReadLE16(raster.subspan(82));
    const unsigned depth = raster[84];
    const unsigned compFlags = raster[87];
    if (!outW || !outH || outW > 4096 || outH > 4096) return false;

    const bool pal8 = (rasterFormat & 0x2000u) != 0;
    const bool pal4 = (rasterFormat & 0x4000u) != 0;
    const bool hasAlphaHint = (platform == 9)
        ? ((compFlags & 0x01u) != 0 || outMask[0] != '\0' || (rasterFormat & 0x0500u) == 0x0500u || (rasterFormat & 0x0300u) == 0x0300u)
        : (d3dFormat != 0 || outMask[0] != '\0');

    std::size_t offset = 88;
    const std::uint8_t* palette = nullptr;
    if (pal8) {
        if (raster.size() < offset + 1024) return false;
        palette = raster.data() + offset;
        offset += 1024;
    } else if (pal4) {
        if (raster.size() < offset + 64) return false;
        palette = raster.data() + offset;
        if (raster.size() >= offset + 132 && ReadLE32(raster.subspan(offset + 64)) > outW * outH) offset += 128;
        else offset += 64;
    }

    if (offset + 4 > raster.size()) return false;
    const auto mipSize = ReadLE32(raster.subspan(offset));
    offset += 4;
    if (mipSize > raster.size() - offset) return false;
    const std::uint8_t* src = raster.data() + offset;

    outRgba.assign(static_cast<std::size_t>(outW) * outH * 4u, 255u);

    std::uint32_t dxtKind = 0;
    if (platform == 9) {
        if (d3dFormat == 0x31545844u) dxtKind = 1;
        else if (d3dFormat == 0x32545844u || d3dFormat == 0x33545844u) dxtKind = 3;
        else if (d3dFormat == 0x34545844u || d3dFormat == 0x35545844u) dxtKind = 5;
    } else if (compFlags >= 1 && compFlags <= 5) {
        dxtKind = (compFlags == 1) ? 1 : (compFlags <= 3 ? 3 : 5);
    }

    if (dxtKind != 0) {
        const unsigned bxCount = (outW + 3u) / 4u;
        const unsigned byCount = (outH + 3u) / 4u;
        const std::size_t blockStride = (dxtKind == 1) ? 8u : 16u;
        if (mipSize < static_cast<std::size_t>(bxCount) * byCount * blockStride) return false;
        for (unsigned by = 0; by < byCount; ++by) {
            for (unsigned bx = 0; bx < bxCount; ++bx) {
                const std::uint8_t* blk = src + (static_cast<std::size_t>(by) * bxCount + bx) * blockStride;
                std::uint8_t alpha[16];
                const std::uint8_t* colorBlk = blk;
                if (dxtKind == 1) {
                    std::memset(alpha, 255, sizeof(alpha));
                } else if (dxtKind == 3) {
                    for (int i = 0; i < 8; ++i) {
                        alpha[i * 2 + 0] = static_cast<std::uint8_t>((blk[i] & 0x0Fu) * 17u);
                        alpha[i * 2 + 1] = static_cast<std::uint8_t>((blk[i] >> 4u) * 17u);
                    }
                    colorBlk = blk + 8;
                } else {
                    const std::uint8_t a0 = blk[0];
                    const std::uint8_t a1 = blk[1];
                    std::uint8_t lut[8];
                    lut[0] = a0;
                    lut[1] = a1;
                    if (a0 > a1) {
                        for (int k = 1; k <= 6; ++k)
                            lut[k + 1] = static_cast<std::uint8_t>(((7 - k) * a0 + k * a1 + 3) / 7);
                    } else {
                        for (int k = 1; k <= 4; ++k)
                            lut[k + 1] = static_cast<std::uint8_t>(((5 - k) * a0 + k * a1 + 2) / 5);
                        lut[6] = 0;
                        lut[7] = 255;
                    }
                    std::uint64_t bits = 0;
                    for (int i = 0; i < 6; ++i) bits |= static_cast<std::uint64_t>(blk[2 + i]) << (8 * i);
                    for (int i = 0; i < 16; ++i) alpha[i] = lut[(bits >> (3 * i)) & 0x7u];
                    colorBlk = blk + 8;
                }

                std::uint8_t colors[4][4];
                DecodeDxtColorBlock(colorBlk, colors, dxtKind == 1);
                const std::uint32_t idxBits = static_cast<std::uint32_t>(colorBlk[4]) |
                                              (static_cast<std::uint32_t>(colorBlk[5]) << 8) |
                                              (static_cast<std::uint32_t>(colorBlk[6]) << 16) |
                                              (static_cast<std::uint32_t>(colorBlk[7]) << 24);
                for (unsigned py = 0; py < 4; ++py) {
                    const unsigned y = by * 4u + py;
                    if (y >= outH) continue;
                    for (unsigned px = 0; px < 4; ++px) {
                        const unsigned x = bx * 4u + px;
                        if (x >= outW) continue;
                        const unsigned p = py * 4u + px;
                        const unsigned ci = (idxBits >> (2u * p)) & 0x3u;
                        std::uint8_t* dst = outRgba.data() + (static_cast<std::size_t>(y) * outW + x) * 4u;
                        dst[0] = colors[ci][0];
                        dst[1] = colors[ci][1];
                        dst[2] = colors[ci][2];
                        dst[3] = (dxtKind == 1) ? (hasAlphaHint ? colors[ci][3] : 255u) : alpha[p];
                    }
                }
            }
        }
        return true;
    }

    const std::size_t totalPixels = static_cast<std::size_t>(outW) * outH;
    if (pal8 && palette) {
        if (mipSize < totalPixels) return false;
        for (std::size_t i = 0; i < totalPixels; ++i) {
            const std::uint8_t* pe = palette + static_cast<std::size_t>(src[i]) * 4u;
            std::uint8_t* dst = outRgba.data() + i * 4u;
            dst[0] = pe[0];
            dst[1] = pe[1];
            dst[2] = pe[2];
            dst[3] = hasAlphaHint ? pe[3] : 255u;
        }
        return true;
    }
    if (pal4 && palette) {
        if (depth == 4) {
            if (mipSize < (totalPixels + 1) / 2) return false;
            for (std::size_t i = 0; i < totalPixels; ++i) {
                const unsigned idx = (i & 1u) ? ((src[i / 2] >> 4u) & 0xFu) : (src[i / 2] & 0xFu);
                const std::uint8_t* pe = palette + idx * 4u;
                std::uint8_t* dst = outRgba.data() + i * 4u;
                dst[0] = pe[0];
                dst[1] = pe[1];
                dst[2] = pe[2];
                dst[3] = hasAlphaHint ? pe[3] : 255u;
            }
        } else {
            if (mipSize < totalPixels) return false;
            for (std::size_t i = 0; i < totalPixels; ++i) {
                const std::uint8_t* pe = palette + (src[i] & 0xFu) * 4u;
                std::uint8_t* dst = outRgba.data() + i * 4u;
                dst[0] = pe[0];
                dst[1] = pe[1];
                dst[2] = pe[2];
                dst[3] = hasAlphaHint ? pe[3] : 255u;
            }
        }
        return true;
    }

    if ((platform == 9 && (d3dFormat == 21 || d3dFormat == 22)) || (platform == 8 && depth == 32)) {
        if (mipSize < totalPixels * 4u) return false;
        const bool keepAlpha = (platform == 9) ? (d3dFormat == 21) : hasAlphaHint;
        for (std::size_t i = 0; i < totalPixels; ++i) {
            const std::uint8_t* p = src + i * 4u;
            std::uint8_t* dst = outRgba.data() + i * 4u;
            dst[0] = p[2];
            dst[1] = p[1];
            dst[2] = p[0];
            dst[3] = keepAlpha ? p[3] : 255u;
        }
        return true;
    }
    if (platform == 9 && d3dFormat == 32) { // A8B8G8R8 (RGBA in memory)
        if (mipSize < totalPixels * 4u) return false;
        std::memcpy(outRgba.data(), src, totalPixels * 4u);
        return true;
    }
    if (platform == 8 && depth == 24) {
        if (mipSize < totalPixels * 3u) return false;
        for (std::size_t i = 0; i < totalPixels; ++i) {
            const std::uint8_t* p = src + i * 3u;
            std::uint8_t* dst = outRgba.data() + i * 4u;
            dst[0] = p[2];
            dst[1] = p[1];
            dst[2] = p[0];
            dst[3] = 255u;
        }
        return true;
    }
    if ((platform == 9 && (d3dFormat == 23 || d3dFormat == 24 || d3dFormat == 25 || d3dFormat == 26 || d3dFormat == 51)) ||
        (platform == 8 && depth == 16)) {
        if (mipSize < totalPixels * 2u) return false;
        for (std::size_t i = 0; i < totalPixels; ++i) {
            const std::uint16_t v = static_cast<std::uint16_t>(src[i * 2] | (src[i * 2 + 1] << 8));
            std::uint8_t* dst = outRgba.data() + i * 4u;
            if (platform == 9 && d3dFormat == 26) { // A4R4G4B4
                dst[0] = static_cast<std::uint8_t>(((v >> 8) & 0xFu) * 17u);
                dst[1] = static_cast<std::uint8_t>(((v >> 4) & 0xFu) * 17u);
                dst[2] = static_cast<std::uint8_t>((v & 0xFu) * 17u);
                dst[3] = static_cast<std::uint8_t>(((v >> 12) & 0xFu) * 17u);
            } else if (platform == 9 && (d3dFormat == 24 || d3dFormat == 25)) { // X1R5G5B5 / A1R5G5B5
                const unsigned r5 = (v >> 10) & 0x1Fu;
                const unsigned g5 = (v >> 5) & 0x1Fu;
                const unsigned b5 = v & 0x1Fu;
                dst[0] = static_cast<std::uint8_t>((r5 << 3) | (r5 >> 2));
                dst[1] = static_cast<std::uint8_t>((g5 << 3) | (g5 >> 2));
                dst[2] = static_cast<std::uint8_t>((b5 << 3) | (b5 >> 2));
                dst[3] = (d3dFormat == 25) ? ((v & 0x8000u) ? 255u : 0u) : 255u;
            } else if (platform == 9 && d3dFormat == 51) { // A8L8
                dst[0] = dst[1] = dst[2] = static_cast<std::uint8_t>(v & 0xFFu);
                dst[3] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
            } else { // R5G6B5
                DecodeRgb565(v, dst[0], dst[1], dst[2]);
                dst[3] = 255u;
            }
        }
        return true;
    }
    if (platform == 9 && (d3dFormat == 28 || d3dFormat == 50)) { // A8 / L8
        if (mipSize < totalPixels) return false;
        for (std::size_t i = 0; i < totalPixels; ++i) {
            std::uint8_t* dst = outRgba.data() + i * 4u;
            if (d3dFormat == 28) {
                dst[0] = dst[1] = dst[2] = 255u;
                dst[3] = src[i];
            } else {
                dst[0] = dst[1] = dst[2] = src[i];
                dst[3] = 255u;
            }
        }
        return true;
    }
    return false;
}

// Builds an RwTexDictionary with 32-bit RGBA8888 single-mip GLES rasters when the TXD contains
// desktop D3D8/D3D9 textures. Eliminates PowerVR libGLESv2_powervr.so 16bpp untwiddle crashes.
RwTexDictionary* TryLoadDesktopTxdRgba32(std::span<const std::uint8_t> bytes, bool filtering) {
    if (!rw.createDictionary || !rw.addTexture || !rw.createImage || !rw.allocateImagePixels ||
        !rw.destroyImage || !rw.createRaster || !rw.rasterSetFromImage || !rw.createTexture ||
        !rw.setTextureName || !rw.setTextureMaskName || !rw.destroyDictionary) {
        return nullptr;
    }
    const auto dictionary = FindChunk(bytes, kChunkTextureDictionary);
    constexpr std::size_t kDictHeader = 2 * kChunkHeader + 4;
    if (dictionary.size() < kDictHeader) return nullptr;
    auto payload = dictionary.subspan(kChunkHeader);
    if (ReadLE32(payload) != kChunkStruct || ReadLE32(payload.subspan(4)) != 4) return nullptr;
    const unsigned textureCount = ReadLE16(payload.subspan(kChunkHeader));
    if (!textureCount) return nullptr;

    // Check whether this TXD actually contains desktop D3D8/D3D9 textures.
    bool hasDesktopRaster = false;
    auto scan = dictionary.subspan(kDictHeader);
    for (unsigned i = 0; i < textureCount; ++i) {
        if (scan.size() < 2 * kChunkHeader + 4 || ReadLE32(scan) != kChunkNativeTexture) return nullptr;
        const auto length = ReadLE32(scan.subspan(4));
        if (length < kChunkHeader + 4 || length > scan.size() - kChunkHeader) return nullptr;
        const auto native = scan.subspan(kChunkHeader, length);
        const auto structLength = ReadLE32(native.subspan(4));
        if (structLength < 4 || structLength > native.size() - kChunkHeader) return nullptr;
        const auto platform = ReadLE32(native.subspan(kChunkHeader, structLength));
        if (platform == 9 || platform == 8) hasDesktopRaster = true;
        else return nullptr; // Mixed/mobile native dictionary -> use GTA's native mobile reader.
        scan = scan.subspan(kChunkHeader + length);
    }
    if (!hasDesktopRaster) return nullptr;

    RwTexDictionary* dict = rw.createDictionary();
    if (!dict) return nullptr;

    payload = dictionary.subspan(kDictHeader);
    std::vector<std::uint8_t> rgba;
    unsigned loadedCount = 0;
    for (unsigned i = 0; i < textureCount; ++i) {
        const auto length = ReadLE32(payload.subspan(4));
        const auto native = payload.subspan(kChunkHeader, length);
        const auto structLength = ReadLE32(native.subspan(4));
        const auto rasterChunk = native.subspan(kChunkHeader, structLength);
        payload = payload.subspan(kChunkHeader + length);

        unsigned w = 0, h = 0;
        std::uint8_t filterMode = 2, uvAddr = 0x11;
        char texName[33] = {};
        char maskName[33] = {};
        if (!DecodeDesktopRasterMip0(rasterChunk, w, h, filterMode, uvAddr, texName, maskName, rgba)) {
            HOOK_LOGE("RenderWare: failed decoding desktop texture #%u ('%s')", i, texName);
            continue;
        }

        RwImage* image = rw.createImage(static_cast<int>(w), static_cast<int>(h), 32);
        if (!image) continue;
        if (!rw.allocateImagePixels(image)) {
            rw.destroyImage(image);
            continue;
        }
        // Verified libGTASA.so 2.10 arm64 RwImage: +0x10 = int32 stride, +0x18 = uint8_t* cpPixels.
        const int stride = Field<int>(image, 0x10);
        auto* dstPixels = Field<std::uint8_t*>(image, 0x18);
        const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
        if (!dstPixels || stride < static_cast<int>(rowBytes)) {
            rw.destroyImage(image);
            continue;
        }
        for (unsigned y = 0; y < h; ++y) {
            std::memcpy(dstPixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride),
                        rgba.data() + static_cast<std::size_t>(y) * rowBytes,
                        rowBytes);
        }

        // rwRASTERTYPETEXTURE (0x04) | rwRASTERFORMAT8888 (0x0500), NO mipmap flag -> single level 32bpp RGBA.
        RwRaster* raster = rw.createRaster(static_cast<int>(w), static_cast<int>(h), 32, 0x0504);
        if (!raster) {
            rw.destroyImage(image);
            continue;
        }
        if (!rw.rasterSetFromImage(raster, image)) {
            rw.destroyImage(image);
            continue;
        }
        rw.destroyImage(image);

        RwTexture* tex = rw.createTexture(raster);
        if (!tex) continue;

        // RwTexture +0x60 low 16 bits: bits 0..7 = filterMode (1=NEAREST, 2=LINEAR),
        // bits 8..11 = uAddressing, bits 12..15 = vAddressing. Force non-mipmapped filter (1 or 2).
        std::uint8_t uAddr = uvAddr & 0x0Fu;
        if (uAddr < 1 || uAddr > 4) uAddr = 1;
        std::uint8_t vAddr = (uvAddr >> 4u) & 0x0Fu;
        if (vAddr < 1 || vAddr > 4) vAddr = uAddr;
        const std::uint8_t safeFilter = (filtering && filterMode != 1) ? 2u : 1u;
        Field<std::uint16_t>(tex, 0x60) =
            static_cast<std::uint16_t>(safeFilter | (static_cast<std::uint16_t>(uAddr) << 8u) |
                                       (static_cast<std::uint16_t>(vAddr) << 12u));

        rw.setTextureName(tex, texName);
        rw.setTextureMaskName(tex, maskName);
        rw.addTexture(dict, tex);
        ++loadedCount;
    }

    if (loadedCount == 0) {
        rw.destroyDictionary(dict);
        return nullptr;
    }
    return dict;
}

int FindFreeCustomModelSlot(std::uint8_t* streaming) {
    // Prefer IDs >= 612 so custom object/vehicle/ped IDs never collide with stock ped (0..312),
    // weapon (321..372), or vehicle (400..611) numeric ranges.
    for (int pass = 0; pass < 2; ++pass) {
        const int begin = (pass == 0) ? 612 : 1;
        const int end = (pass == 0) ? static_cast<int>(Models::kStockModelCount) : 612;
        for (int id = begin; id < end; ++id) {
            std::uint8_t* entry = streaming + 0x14 * id;
            if (rw.models[id] || entry[0x10] != 0 || Field<std::uint32_t>(entry, 0x0C) != 0) continue;
            return id;
        }
    }
    return -1;
}

void CopyParentStreamingSlot(std::uint8_t* streaming, int id, int parent) {
    std::uint8_t* entry = streaming + 0x14 * id;
    const std::uint8_t* from = streaming + 0x14 * parent;
    std::memset(entry, 0, 0x14);
    Field<std::uint16_t>(entry, 0x0) = 0xFFFF;  // prev, next, next in IMG: unlinked
    Field<std::uint16_t>(entry, 0x2) = 0xFFFF;
    Field<std::uint16_t>(entry, 0x4) = 0xFFFF;
    entry[0x7] = from[0x7];                     // archive
    std::memcpy(entry + 0x8, from + 0x8, 8);    // offset and size in blocks
}

} // namespace

void* NativeLoadTXD(std::span<const std::uint8_t> bytes, bool filtering) {
    RwTexDictionary* result = nullptr;
    GameTasks::Run([&] {
        if (!ResolveRenderWare()) return;
        result = TryLoadDesktopTxdRgba32(bytes, filtering);
        if (result) return;
        auto* stream = OpenMemory(bytes);
        if (!stream) return;
        if (rw.findChunk(stream, kChunkTextureDictionary, nullptr, nullptr))
            result = (filtering ? rw.readFilteredDictionary : rw.readDictionary)(stream);
        rw.close(stream, nullptr);
    });
    return result;
}

bool NativeImportTXD(std::uint16_t model, std::uint64_t asset, void* dictionary) {
    bool imported = false;
    GameTasks::Run([&] {
        if (!dictionary || !EnableOverrides() || !GetModel(model)) return;
        auto& textures = modelAssets[model].textures;
        std::erase_if(textures, [asset](const ImportedTxd& entry) { return entry.asset == asset; });
        textures.push_back({asset, static_cast<RwTexDictionary*>(dictionary)});
        RefreshModel(model);
        imported = true;
    });
    return imported;
}

bool NativeReplaceDFF(std::uint16_t model, std::uint64_t asset, const DffSource& source, bool alpha) {
    bool replaced = false;
    GameTasks::Run([&] {
        if (!EnableOverrides() || !GetModel(model)) return;
        auto& replacement = modelAssets[model].replacement;
        if (replacement) RestoreAlpha(model, *replacement);
        replacement = Replacement{asset, source, alpha, std::nullopt};
        RefreshModel(model);
        replaced = true;
    });
    return replaced;
}

bool NativeRestoreDFF(std::uint16_t model) {
    bool restored = false;
    GameTasks::Run([&] {
        const auto it = modelAssets.find(model);
        if (it == modelAssets.end() || !it->second.replacement) return;
        RestoreAlpha(model, *it->second.replacement);
        it->second.replacement.reset();
        if (it->second.textures.empty()) modelAssets.erase(it);
        RefreshModel(model);
        restored = true;
    });
    return restored;
}

void NativeReleaseModelAsset(std::uint64_t asset, void* dictionary) {
    GameTasks::Defer([=] {
        for (auto it = modelAssets.begin(); it != modelAssets.end();) {
            const auto model = it->first;
            auto& assets = it->second;
            const auto previousCount = assets.textures.size();
            std::erase_if(assets.textures, [asset](const ImportedTxd& txd) { return txd.asset == asset; });
            bool changed = assets.textures.size() != previousCount;
            if (assets.replacement && assets.replacement->asset == asset) {
                RestoreAlpha(model, *assets.replacement);
                assets.replacement.reset();
                changed = true;
            }
            if (changed) RefreshModel(model);
            if (!assets.replacement && assets.textures.empty()) it = modelAssets.erase(it);
            else ++it;
        }
        if (auto* txd = static_cast<RwTexDictionary*>(dictionary)) {
            // GTA's destroy-dictionary leaves surviving textures linked to
            // the old list. Detach textures still owned by streamed materials.
            rw.forEachTexture(txd, [](RwTexture* texture, void*) {
                if (Field<int>(texture, 0x64) > 1) {
                    rw.detachTexture(texture);
                    rw.destroyTexture(texture);
                }
                return texture;
            }, nullptr);
            rw.destroyDictionary(txd);
        }
        return true;
    });
}

// CModelInfoSA::MakeObjectModel / CopyStreamingInfoFromModel (CModelInfoSA.cpp
// 2039-2060, 1925-1935): a new object model is a copy of the parent's model info
// with no references, no RwObject and no 2D effects, in a free ms_modelInfoPtrs
// slot, streaming from the parent's archive entry. A model replacement for the new
// id then loads instead of the parent's DFF (the streaming override above).
// CClientModelManager::GetFirstFreeModelID: the lowest id with neither model info
// nor a streaming entry.
int NativeAllocateObjectModel(int parent) {
    int allocated = -1;
    GameTasks::Run([&] {
        if (!ResolveRenderWare() || parent < 0 || parent >= static_cast<int>(Models::kStockModelCount)) return;
        void* base = rw.models[parent];
        // Object parents only: their model info is a CAtomicModelInfo (0x48 bytes) or a
        // CClumpModelInfo (0x50, the animation index at +0x48).
        const unsigned type = base ? ModelType(base) : 0;
        if (!base || (type != 1 && type != 5)) return;
        auto* streaming = const_cast<std::uint8_t*>(rw.streamingInfo);
        const int id = FindFreeCustomModelSlot(streaming);
        if (id < 0) return;
        auto* info = static_cast<std::uint8_t*>(::operator new(0x50));
        std::memset(info, 0, 0x50);
        std::memcpy(info, base, 0x48);
        Field<std::uint16_t>(info, 0x22) = 0;       // CBaseModelInfo::AddRef count
        Field<std::uint8_t>(info, 0x27) = 0;        // 2D effect count (SetAtomic recomputes it)
        Field<std::uint16_t>(info, 0x2C) &= ~0x80u; // Do not own parent's CColModel
        Field<void*>(info, 0x40) = nullptr;         // RwObject (CAtomicModelInfo::SetAtomic)
        Field<std::int32_t>(info, 0x48) = -1;       // CClumpModelInfo animation index
        CopyParentStreamingSlot(streaming, id, parent);
        rw.models[id] = info;
        customModels[id] = info;
        {
            std::lock_guard<std::mutex> lock(customModelMetaMu);
            customModelParents[id] = parent;
            customModelKinds[id] = static_cast<int>(type);
        }
        allocated = id;
    });
    return allocated;
}

// Verified libGTASA.so 2.10 arm64 (_ZN10CModelInfo15AddVehicleModelEi 0x45cbbc,
// _ZN17CVehicleModelInfo14DeleteRwObjectEv 0x45f218, _ZN17CVehicleModelInfo8SetClumpEP7RpClump 0x45e07c):
// sizeof(CVehicleModelInfo) == 0x6B0, ModelType == 6.
int NativeAllocateVehicleModel(int parent) {
    int allocated = -1;
    GameTasks::Run([&] {
        if (!ResolveRenderWare() || parent < 400 || parent > 611) return;
        void* base = rw.models[parent];
        if (!base || ModelType(base) != kVehicleModel) return;
        auto* streaming = const_cast<std::uint8_t*>(rw.streamingInfo);
        const int id = FindFreeCustomModelSlot(streaming);
        if (id < 0) return;
        constexpr std::size_t kVehicleModelInfoSize = 0x6B0;
        auto* info = static_cast<std::uint8_t*>(::operator new(kVehicleModelInfoSize));
        std::memcpy(info, base, kVehicleModelInfoSize);
        Field<std::uint16_t>(info, 0x22) = 0;       // m_nRefCount
        Field<std::uint8_t>(info, 0x27) = 0;        // m_n2dfxCount
        Field<std::uint16_t>(info, 0x2C) &= ~0x80u; // Do not own parent's CColModel
        Field<void*>(info, 0x40) = nullptr;         // m_pRwObject (RpClump*)
        Field<void*>(info, 0x50) = nullptr;         // m_pPlateMaterial
        Field<void*>(info, 0x90) = nullptr;         // m_pVehicleStruct (built on SetClump)
        CopyParentStreamingSlot(streaming, id, parent);
        rw.models[id] = info;
        customModels[id] = info;
        {
            std::lock_guard<std::mutex> lock(customModelMetaMu);
            customModelParents[id] = parent;
            customModelKinds[id] = static_cast<int>(kVehicleModel);
        }
        HOOK_LOGI("RenderWare: allocated custom vehicle model %d from parent %d", id, parent);
        allocated = id;
    });
    return allocated;
}

// Verified libGTASA.so 2.10 arm64 (_ZN10CModelInfo11AddPedModelEi 0x45cc18,
// _ZN13CPedModelInfo14DeleteRwObjectEv 0x45d744): sizeof(CPedModelInfo) == 0x78, ModelType == 7.
int NativeAllocatePedModel(int parent) {
    int allocated = -1;
    if (parent == 0) parent = 7;  // CJ (0) uses special player clothes; clone male01 (7) as base ped info.
    GameTasks::Run([&] {
        if (!ResolveRenderWare() || parent < 1 || parent > 312) return;
        void* base = rw.models[parent];
        if (!base || ModelType(base) != kPedModel) {
            base = rw.models[7];
            parent = 7;
            if (!base || ModelType(base) != kPedModel) return;
        }
        auto* streaming = const_cast<std::uint8_t*>(rw.streamingInfo);
        const int id = FindFreeCustomModelSlot(streaming);
        if (id < 0) return;
        constexpr std::size_t kPedModelInfoSize = 0x78;
        auto* info = static_cast<std::uint8_t*>(::operator new(kPedModelInfoSize));
        std::memcpy(info, base, kPedModelInfoSize);
        Field<std::uint16_t>(info, 0x22) = 0;       // m_nRefCount
        Field<std::uint8_t>(info, 0x27) = 0;        // m_n2dfxCount
        Field<std::uint16_t>(info, 0x2C) &= ~0x80u; // Do not own parent's CColModel
        Field<void*>(info, 0x40) = nullptr;         // m_pRwObject (RpClump*)
        Field<void*>(info, 0x60) = nullptr;         // m_pHitColModel (built by CreateHitColModelSkinned)
        CopyParentStreamingSlot(streaming, id, parent);
        rw.models[id] = info;
        customModels[id] = info;
        {
            std::lock_guard<std::mutex> lock(customModelMetaMu);
            customModelParents[id] = parent;
            customModelKinds[id] = static_cast<int>(kPedModel);
        }
        HOOK_LOGI("RenderWare: allocated custom ped model %d from parent %d", id, parent);
        allocated = id;
    });
    return allocated;
}

int NativeCustomModelParent(int id) {
    std::lock_guard<std::mutex> lock(customModelMetaMu);
    const auto it = customModelParents.find(id);
    return it == customModelParents.end() ? -1 : it->second;
}

int NativeCustomModelKind(int id) {
    std::lock_guard<std::mutex> lock(customModelMetaMu);
    const auto it = customModelKinds.find(id);
    return it == customModelKinds.end() ? 0 : it->second;
}

// CModelInfoSA::DeallocateModel: the slot is cleared once nothing uses the model.
bool NativeFreeModel(int id) {
    bool freed = false;
    GameTasks::Run([&] {
        const auto found = customModels.find(id);
        if (found == customModels.end() || !ResolveRenderWare()) return;
        auto* info = static_cast<std::uint8_t*>(found->second);
        if (Field<std::uint16_t>(info, 0x22) != 0) return;  // still referenced by an entity
        auto* entry = const_cast<std::uint8_t*>(rw.streamingInfo) + 0x14 * id;
        if (entry[0x10] == 1) rw.removeModel(id);
        if (entry[0x10] != 0) return;
        rw.models[id] = nullptr;
        std::memset(entry, 0, 0x14);
        Field<std::uint16_t>(entry, 0x0) = 0xFFFF;
        Field<std::uint16_t>(entry, 0x2) = 0xFFFF;
        Field<std::uint16_t>(entry, 0x4) = 0xFFFF;
        ::operator delete(info);
        customModels.erase(found);
        {
            std::lock_guard<std::mutex> lock(customModelMetaMu);
            customModelParents.erase(id);
            customModelKinds.erase(id);
        }
        modelAssets.erase(static_cast<std::uint16_t>(id));
        for (auto it = serverLogicalModels.begin(); it != serverLogicalModels.end();) {
            if (it->second == id) {
                serverLogicalParents.erase(it->first);
                it = serverLogicalModels.erase(it);
            } else {
                ++it;
            }
        }
        freed = true;
    });
    return freed;
}

// Desktop ServerModelRegistry (bitstream >= ServerModelRegistry): the server assigns a
// logical id; the client maps it onto a free native object-model slot.
bool NativeBindServerModel(uint16_t logicalId, int parentId, uint8_t /*type*/, const std::string& /*name*/) {
    if (logicalId == 0) return false;
    const auto existing = serverLogicalModels.find(logicalId);
    if (existing != serverLogicalModels.end()) return existing->second > 0;
    int allocated = -1;
    if (parentId >= 400 && parentId <= 611) allocated = NativeAllocateVehicleModel(parentId);
    else if (parentId >= 0 && parentId <= 312) allocated = NativeAllocatePedModel(parentId);
    else allocated = NativeAllocateObjectModel(parentId);
    if (allocated < 0) return false;
    serverLogicalModels[logicalId] = allocated;
    serverLogicalParents[logicalId] = parentId;
    return true;
}

bool NativeFreeServerModel(uint16_t logicalId) {
    const auto found = serverLogicalModels.find(logicalId);
    if (found == serverLogicalModels.end()) return false;
    const int native = found->second;
    serverLogicalModels.erase(found);
    serverLogicalParents.erase(logicalId);
    return NativeFreeModel(native);
}

int NativeResolveServerModel(uint16_t logicalId) {
    const auto found = serverLogicalModels.find(logicalId);
    return found == serverLogicalModels.end() ? -1 : found->second;
}

int NativeServerModelParent(uint16_t logicalId) {
    const auto found = serverLogicalParents.find(logicalId);
    return found == serverLogicalParents.end() ? -1 : found->second;
}

// CNetAPI::WriteVehiclePuresync (CNetAPI.cpp:1625-1629): non-stock ids write the parent.
int ResolveVehicleSyncModel(int model) {
    if (model >= 400 && model <= 611) return model;
    if (model <= 0 || model > 65535) return model;
    const int customParent = NativeCustomModelParent(model);
    if (customParent >= 400 && customParent <= 611) return customParent;
    const int parent = NativeServerModelParent(static_cast<uint16_t>(model));
    if (parent >= 400 && parent <= 611) return parent;
    // Allocated native slot from RPC 221 may be the body model; map logical by scanning.
    for (const auto& [logical, native] : serverLogicalModels) {
        if (native == model) {
            const auto pit = serverLogicalParents.find(logical);
            if (pit != serverLogicalParents.end() && pit->second >= 400 && pit->second <= 611)
                return pit->second;
        }
    }
    return model;
}

namespace {
struct ColOverride {
    void* originalCol = nullptr;
    bool originalOwned = false;
    void* customCol = nullptr;
};
std::unordered_map<std::uint16_t, ColOverride> customCols;

struct ColSymbols {
    bool resolved = false;
    bool ok = false;
    void* (*colNew)(std::size_t) = nullptr;
    void (*colDelete)(void*) = nullptr;
    void (*colCtor)(void*) = nullptr;
    void (*colDtor)(void*) = nullptr;
    void (*loadVer1)(unsigned char*, void*, const char*) = nullptr;
    void (*loadVer2)(unsigned char*, unsigned int, void*, const char*) = nullptr;
    void (*loadVer3)(unsigned char*, unsigned int, void*, const char*) = nullptr;
    void (*loadVer4)(unsigned char*, unsigned int, void*, const char*) = nullptr;
    void (*setColModel)(void*, void*, bool) = nullptr;
};

ColSymbols& ResolveColSymbols() {
    static ColSymbols syms;
    if (syms.resolved) return syms;
    syms.resolved = true;
    void* lib = dlopen("libGTASA.so", RTLD_NOLOAD | RTLD_NOW);
    if (!lib) return syms;
    auto sym = [&](const char* name) { return dlsym(lib, name); };
    syms.colNew = reinterpret_cast<void* (*)(std::size_t)>(sym("_ZN9CColModelnwEm"));
    syms.colDelete = reinterpret_cast<void (*)(void*)>(sym("_ZN9CColModeldlEPv"));
    syms.colCtor = reinterpret_cast<void (*)(void*)>(sym("_ZN9CColModelC1Ev"));
    syms.colDtor = reinterpret_cast<void (*)(void*)>(sym("_ZN9CColModelD1Ev"));
    syms.loadVer1 = reinterpret_cast<void (*)(unsigned char*, void*, const char*)>(
        sym("_ZN11CFileLoader18LoadCollisionModelEPhR9CColModelPKc"));
    syms.loadVer2 = reinterpret_cast<void (*)(unsigned char*, unsigned int, void*, const char*)>(
        sym("_ZN11CFileLoader22LoadCollisionModelVer2EPhjR9CColModelPKc"));
    syms.loadVer3 = reinterpret_cast<void (*)(unsigned char*, unsigned int, void*, const char*)>(
        sym("_ZN11CFileLoader22LoadCollisionModelVer3EPhjR9CColModelPKc"));
    syms.loadVer4 = reinterpret_cast<void (*)(unsigned char*, unsigned int, void*, const char*)>(
        sym("_ZN11CFileLoader22LoadCollisionModelVer4EPhjR9CColModelPKc"));
    syms.setColModel = reinterpret_cast<void (*)(void*, void*, bool)>(
        sym("_ZN14CBaseModelInfo11SetColModelEP9CColModelb"));
    syms.ok = syms.colNew && syms.colDelete && syms.colCtor && syms.colDtor &&
              syms.loadVer1 && syms.loadVer2 && syms.loadVer3 && syms.setColModel;
    return syms;
}
}  // namespace

// Desktop CRenderWareSA::ReadCOL (CRenderWareSA.cpp:454-488) + CBaseModelInfo::SetColModel.
bool NativeReplaceCOL(std::uint16_t model, std::span<const std::uint8_t> colBytes) {
    if (colBytes.size() < 48 || colBytes[0] != 'C' || colBytes[1] != 'O' || colBytes[2] != 'L') return false;
    const char ver = static_cast<char>(colBytes[3]);
    if (ver != 'L' && ver != '2' && ver != '3' && ver != '4') return false;
    std::uint32_t fileSize = 0;
    std::memcpy(&fileSize, colBytes.data() + 4, 4);
    if (fileSize < 0x18u || static_cast<std::size_t>(fileSize) + 8u > colBytes.size()) return false;
    std::vector<std::uint8_t> copy(colBytes.begin(), colBytes.end());
    bool replaced = false;
    GameTasks::Run([&] {
        auto& syms = ResolveColSymbols();
        if (!syms.ok || !ResolveRenderWare()) return;
        void* info = GetModel(model);
        if (!info) return;
        if (ver == '4' && !syms.loadVer4) return;
        void* col = syms.colNew(0x38);
        if (!col) return;
        syms.colCtor(col);
        unsigned char* payload = copy.data() + 32;
        const unsigned int payloadSize = fileSize - 0x18u;
        if (ver == 'L') syms.loadVer1(payload, col, nullptr);
        else if (ver == '2') syms.loadVer2(payload, payloadSize, col, nullptr);
        else if (ver == '3') syms.loadVer3(payload, payloadSize, col, nullptr);
        else if (ver == '4') syms.loadVer4(payload, payloadSize, col, nullptr);

        auto it = customCols.find(model);
        if (it == customCols.end()) {
            // CBaseModelInfo +0x30 m_pColModel, +0x2C bit 7 bDoWeOwnTheColModel (verified _ZN14CBaseModelInfo11SetColModelEP9CColModelb).
            ColOverride entry;
            entry.originalCol = Field<void*>(info, 0x30);
            entry.originalOwned = (Field<std::uint16_t>(info, 0x2C) & 0x80u) != 0;
            entry.customCol = col;
            customCols[model] = entry;
        } else {
            void* oldCustom = it->second.customCol;
            it->second.customCol = col;
            syms.setColModel(info, col, false);
            if (oldCustom) {
                syms.colDtor(oldCustom);
                syms.colDelete(oldCustom);
            }
            replaced = true;
            return;
        }
        syms.setColModel(info, col, false);
        replaced = true;
    });
    return replaced;
}

bool NativeRestoreCOL(std::uint16_t model) {
    bool restored = false;
    GameTasks::Run([&] {
        const auto it = customCols.find(model);
        if (it == customCols.end()) return;
        auto& syms = ResolveColSymbols();
        if (syms.ok && ResolveRenderWare()) {
            if (void* info = GetModel(model)) {
                syms.setColModel(info, it->second.originalCol, it->second.originalOwned);
            }
            if (it->second.customCol) {
                syms.colDtor(it->second.customCol);
                syms.colDelete(it->second.customCol);
            }
        }
        customCols.erase(it);
        restored = true;
    });
    return restored;
}

// Verified libGTASA.so 2.10 arm64: _ZN12CAnimManager12LoadAnimFileEP8RwStreambPA32_Kc (0x46776c).
bool NativeLoadIFP(std::span<const std::uint8_t> ifpBytes, std::string* outEngineAlias) {
    if (ifpBytes.size() < 8 || ifpBytes.size() > kMaxAssetBytes) return false;
    if (std::memcmp(ifpBytes.data(), "ANP", 3) != 0) return false;
    std::vector<std::uint8_t> copy(ifpBytes.begin(), ifpBytes.end());
    bool loaded = false;
    std::string registeredAlias;
    GameTasks::Run([&] {
        if (!ResolveRenderWare() || !rw.open || !rw.close) return;
        using LoadAnimFileFn = void (*)(RwStream*, bool, const char (*)[32]);
        static LoadAnimFileFn loadAnimFile = []() -> LoadAnimFileFn {
            void* lib = dlopen("libGTASA.so", RTLD_NOLOAD | RTLD_NOW);
            if (!lib) return nullptr;
            return reinterpret_cast<LoadAnimFileFn>(
                dlsym(lib, "_ZN12CAnimManager12LoadAnimFileEP8RwStreambPA32_Kc"));
        }();
        if (!loadAnimFile) return;

        // Safety guard (device-neutral, evidence from libGTASA.so 2.10 arm64):
        //  - ms_aAnimations is 0x186a0 bytes and CAnimBlendHierarchy is 0x28 bytes (GetAnimation
        //    0x466aa4: `mov w12,#0x28; madd`), so the global array holds exactly 2500 hierarchies.
        //    It is followed directly by ms_aAnimBlocks (0xba7220), so an overflow corrupts the block table.
        //  - ms_aAnimBlocks is 0x1680 bytes of 0x20-byte CAnimBlock entries, so 180 blocks.
        //  - LoadAnimFile reuses the block whose name matches the ANP2/ANP3 name field
        //    (CAnimManager::GetOrCreateAnimBlock in gta-reversed AnimManager.cpp:591-617), so a
        //    file named "ped" would re-point GTA's own "ped" block at the new hierarchies.
        constexpr std::int32_t kMaxHierarchies = 2500;
        constexpr std::int32_t kMaxBlocks = 180;
        constexpr std::size_t kHeaderName = 8;      // ANP2/ANP3: fourcc, size, char name[24], int count
        constexpr std::size_t kHeaderCount = 32;
        constexpr std::size_t kAliasMax = 15;       // CAnimBlock::Name is char[16]
        if (copy.size() < kHeaderCount + 4 || (std::memcmp(copy.data(), "ANP3", 4) != 0 && std::memcmp(copy.data(), "ANP2", 4) != 0)) {
            HOOK_LOGE("IFP: only ANP2/ANP3 files are loaded (header %.4s); animation block skipped",
                      reinterpret_cast<const char*>(copy.data()));
            return;
        }
        void* lib = dlopen("libGTASA.so", RTLD_NOLOAD | RTLD_NOW);
        auto* numAnims = lib ? static_cast<std::int32_t*>(dlsym(lib, "_ZN12CAnimManager16ms_numAnimationsE")) : nullptr;
        auto* numBlocks = lib ? static_cast<std::int32_t*>(dlsym(lib, "_ZN12CAnimManager16ms_numAnimBlocksE")) : nullptr;
        auto* blocks = lib ? static_cast<std::uint8_t*>(dlsym(lib, "_ZN12CAnimManager14ms_aAnimBlocksE")) : nullptr;
        if (!numAnims || !numBlocks || !blocks) {
            HOOK_LOGE("IFP: CAnimManager globals not resolved; animation block skipped");
            return;
        }
        // GTA never frees a block or its hierarchy slots, so the same file loaded again (a resource restart, a
        // reconnect, two resources shipping one IFP) is given the block it already has instead of a new one.
        // Compared with the name field blanked, since that is the only part that differs between loads.
        std::memset(copy.data() + kHeaderName, 0, 24);
        struct LoadedIfp {
            std::vector<std::uint8_t> bytes;
            std::string alias;
        };
        static std::vector<LoadedIfp> loadedIfps;  // game thread only
        const auto blockLoaded = [&](const std::string& name) {
            for (std::int32_t i = 0; i < *numBlocks && i < kMaxBlocks; ++i) {
                const std::uint8_t* b = blocks + static_cast<std::size_t>(i) * 0x20u;
                if (strncmp(reinterpret_cast<const char*>(b), name.c_str(), 16) == 0) return b[0x10] != 0;
            }
            return false;
        };
        for (const LoadedIfp& previous : loadedIfps) {
            if (previous.bytes != copy || !blockLoaded(previous.alias)) continue;
            HOOK_LOGI("DIAG IFP: same file as block %s, reused (hierarchies used %d of %d)", previous.alias.c_str(),
                      *numAnims, kMaxHierarchies);
            registeredAlias = previous.alias;
            loaded = true;
            return;
        }
        std::vector<std::uint8_t> cacheKey = copy;

        std::int32_t fileAnims = 0;
        std::memcpy(&fileAnims, copy.data() + kHeaderCount, sizeof(fileAnims));
        if (fileAnims <= 0 || *numAnims < 0 || *numBlocks < 0 ||
            *numAnims + fileAnims > kMaxHierarchies || *numBlocks + 1 > kMaxBlocks) {
            HOOK_LOGE("IFP: GTA animation array has no room (file %d anims, used %d of %d, blocks %d of %d); "
                      "block skipped, ped keeps the default animations",
                      fileAnims, *numAnims, kMaxHierarchies, *numBlocks, kMaxBlocks);
            return;
        }

        // Unique short engine alias so the real "ped" block (and any other GTA block) is never reused.
        static std::uint32_t aliasSerial = 0;
        char alias[kAliasMax + 1] = {};
        std::snprintf(alias, sizeof(alias), "wrifp%u", ++aliasSerial);
        std::memcpy(copy.data() + kHeaderName, alias, std::strlen(alias));

        RwMemory mem{copy.data(), static_cast<std::uint32_t>(copy.size())};
        RwStream* stream = rw.open(kStreamMemory, kStreamRead, &mem);
        if (!stream) return;
        const std::int32_t firstAnim = *numAnims;
        loadAnimFile(stream, true, nullptr);
        rw.close(stream, nullptr);

        // CAnimBlock: Name +0x00, IsLoaded +0x10, FirstAnimIdx +0x14, NumAnims +0x18 (GetAnimation 0x466aa4).
        bool found = false;
        for (std::int32_t i = 0; i < *numBlocks && i < kMaxBlocks; ++i) {
            const std::uint8_t* b = blocks + static_cast<std::size_t>(i) * 0x20u;
            if (strncmp(reinterpret_cast<const char*>(b), alias, 16) != 0) continue;
            found = true;
            HOOK_LOGI("DIAG IFP block %s: index %d loaded=%u first=%d anims=%d (hierarchies used %d->%d of %d)",
                      alias, i, static_cast<unsigned>(b[0x10]), *reinterpret_cast<const std::int32_t*>(b + 0x14),
                      *reinterpret_cast<const std::int32_t*>(b + 0x18), firstAnim, *numAnims, kMaxHierarchies);
            break;
        }
        if (!found) {
            HOOK_LOGE("IFP: block %s was not registered by LoadAnimFile", alias);
        } else {
            registeredAlias = alias;
            loadedIfps.push_back({std::move(cacheKey), alias});
        }
        loaded = found;
    });
    if (loaded && outEngineAlias) *outEngineAlias = std::move(registeredAlias);
    return loaded;
}

// Verified libGTASA.so 2.10 arm64: CBaseModelInfo +0x24 = int16 m_nTxdIndex,
// CTxdStore::ms_pTxdPool = CPool<TxdDef>* (m_pObjects +0x00, m_byteMap +0x08, m_nSize +0x10),
// TxdDef stride 0x40 (_ZN9CTxdStore6AddRefEi lsl #6), TxdDef +0x00 = RwTexDictionary*,
// RwTexture +0x20 = 32-byte texture name.
bool NativeGetModelTextureNames(std::uint16_t model, std::vector<std::string>& outNames) {
    outNames.clear();
    bool ok = false;
    GameTasks::Run([&] {
        if (!ResolveRenderWare() || !rw.forEachTexture) return;
        void* info = GetModel(model);
        if (!info) return;
        struct CollectCtx {
            std::vector<std::string>* out;
            std::unordered_set<std::string> seen;
        } ctx{&outNames, {}};
        auto collect = [](RwTexture* tex, void* user) -> RwTexture* {
            if (!tex || !user) return tex;
            auto* c = static_cast<CollectCtx*>(user);
            const char* raw = reinterpret_cast<const char*>(tex) + 0x20;
            const std::size_t len = strnlen(raw, 32);
            if (len > 0) {
                std::string s(raw, len);
                if (c->seen.insert(s).second) c->out->push_back(std::move(s));
            }
            return tex;
        };

        static void** txdPoolPtr = []() -> void** {
            void* lib = dlopen("libGTASA.so", RTLD_NOLOAD | RTLD_NOW);
            if (!lib) return nullptr;
            return static_cast<void**>(dlsym(lib, "_ZN9CTxdStore11ms_pTxdPoolE"));
        }();
        const std::int16_t txdIdx = Field<std::int16_t>(info, 0x24);
        if (txdPoolPtr && *txdPoolPtr && txdIdx >= 0) {
            auto* pool = static_cast<std::uint8_t*>(*txdPoolPtr);
            auto* objects = *reinterpret_cast<std::uint8_t**>(pool + 0x00);
            auto* byteMap = *reinterpret_cast<std::uint8_t**>(pool + 0x08);
            const std::int32_t poolSize = *reinterpret_cast<std::int32_t*>(pool + 0x10);
            if (objects && byteMap && txdIdx < poolSize && (byteMap[txdIdx] & 0x80u) == 0) {
                auto* dict = *reinterpret_cast<RwTexDictionary**>(
                    objects + static_cast<std::size_t>(txdIdx) * 0x40u);
                if (dict) rw.forEachTexture(dict, collect, &ctx);
            }
        }
        if (auto it = modelAssets.find(model); it != modelAssets.end()) {
            for (const auto& imported : it->second.textures) {
                if (imported.dictionary) rw.forEachTexture(imported.dictionary, collect, &ctx);
            }
        }
        ok = true;
    });
    return ok;
}

} // namespace WorldRPG::Script

#else

namespace WorldRPG::Script {

void* NativeLoadTXD(std::span<const std::uint8_t> bytes, bool) {
    // On host builds without RenderWare, return a non-null sentinel for validated TXD payloads
    // so engineLoadTXD / engineSetRadarMapTile / TXD lifecycle tests run end-to-end.
    return bytes.empty() ? nullptr : reinterpret_cast<void*>(static_cast<uintptr_t>(1));
}
bool NativeImportTXD(std::uint16_t, std::uint64_t, void*) { return false; }
bool NativeReplaceDFF(std::uint16_t, std::uint64_t, const DffSource&, bool) { return false; }
bool NativeRestoreDFF(std::uint16_t) { return false; }
bool NativeReplaceCOL(std::uint16_t, std::span<const std::uint8_t> colBytes) {
    return colBytes.size() >= 32 && colBytes[0] == 'C' && colBytes[1] == 'O' && colBytes[2] == 'L';
}
bool NativeRestoreCOL(std::uint16_t) { return true; }
bool NativeLoadIFP(std::span<const std::uint8_t> ifpBytes, std::string* outEngineAlias) {
    if (ifpBytes.size() >= 8 && ifpBytes[0] == 'A' && ifpBytes[1] == 'N' && ifpBytes[2] == 'P') {
        if (outEngineAlias) *outEngineAlias = "wrifp0";
        return true;
    }
    return false;
}
bool NativeGetModelTextureNames(std::uint16_t, std::vector<std::string>&) { return false; }
void NativeReleaseModelAsset(std::uint64_t, void*) {}
int NativeAllocateObjectModel(int) { return -1; }
int NativeAllocateVehicleModel(int) { return -1; }
int NativeAllocatePedModel(int) { return -1; }
int NativeCustomModelParent(int) { return -1; }
int NativeCustomModelKind(int) { return 0; }
bool NativeFreeModel(int) { return false; }
bool NativeBindServerModel(uint16_t, int, uint8_t, const std::string&) { return false; }
bool NativeFreeServerModel(uint16_t) { return false; }
int NativeResolveServerModel(uint16_t) { return -1; }
int NativeServerModelParent(uint16_t) { return -1; }
int ResolveVehicleSyncModel(int model) { return model; }

} // namespace WorldRPG::Script

#endif
