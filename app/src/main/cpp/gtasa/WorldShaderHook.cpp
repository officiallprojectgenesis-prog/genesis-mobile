#include "WorldShaderHook.h"

#include "../hook/MemoryPatcher.h"
#include "../shared/DxShader.h"
#include "../shared/FxWorld.h"
#include "../shared/WorldShaderMatches.h"
#include "../shared/WorldShaderRuntime.h"

#include <android/log.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define WSH_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WorldRPGNeon", "WorldShader: " __VA_ARGS__)
#define WSH_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WorldRPGNeon", "WorldShader: " __VA_ARGS__)

namespace WorldRPG::Gta {
namespace {

// Verified libGTASA.so 2.10 arm64 offsets (EngineModelLoader.cpp / RenderGuard.cpp):
//   CTxdStore::ms_pTxdPool = CPool<TxdDef>* (m_pObjects +0x00, m_byteMap +0x08, m_nSize +0x10)
//   TxdDef stride 0x40, TxdDef +0x00 = RwTexDictionary*
//   RpAtomic  +0x30: RpGeometry* geometry
//   RpMaterial+0x00: RwTexture* texture
//   RwTexture +0x00: RwRaster* raster
//   RwTexture +0x20: 32-byte C string name
//   RwTexture +0x60: uint16 filter/addressing (bits 0..7 filter, 8..11 uAddr, 12..15 vAddr)
//   RwImage   +0x10: int32 stride
//   RwImage   +0x18: uint8_t* cpPixels
constexpr size_t kTxdDefStride = 0x40;
constexpr size_t kRpAtomicGeometryOff = 0x30;
constexpr size_t kRpMaterialTextureOff = 0x00;
constexpr size_t kRwTextureRasterOff = 0x00;
constexpr size_t kRwTextureNameOff = 0x20;
constexpr size_t kRwTextureNameLen = 32;
constexpr size_t kRwTextureFilterOff = 0x60;
constexpr size_t kRwImageStrideOff = 0x10;
constexpr size_t kRwImagePixelsOff = 0x18;

// rwRASTERTYPETEXTURE (0x04) | rwRASTERFORMAT8888 (0x0500), no mipmaps.
constexpr int kRwRasterTexture8888 = 0x0504;

using RwTexDictForAllFn = void* (*)(const void* dict, void* (*cb)(void*, void*), void* data);
using RpClumpForAllAtomicsFn = void* (*)(void* clump, void* (*cb)(void*, void*), void* data);
using RpGeomForAllMaterialsFn = void* (*)(void* geom, void* (*cb)(void*, void*), void* data);
using TextureSetFn = void (*)(void* texture);
using DrawElementsFn = void (*)(unsigned mode, int count, unsigned type, const void* indices);

struct RwApi {
    void** txdPoolSlot = nullptr;
    void** modelInfoPtrs = nullptr;
    const uint8_t* streamingInfo = nullptr;
    RwTexDictForAllFn forEachTexture = nullptr;
    RpClumpForAllAtomicsFn clumpForAllAtomics = nullptr;
    RpGeomForAllMaterialsFn geomForAllMaterials = nullptr;
    void* (*firstAtomic)(void* clump) = nullptr;
    void* (*createImage)(int w, int h, int depth) = nullptr;
    void* (*allocateImagePixels)(void* image) = nullptr;
    int (*destroyImage)(void* image) = nullptr;
    void* (*createRaster)(int w, int h, int depth, int flags) = nullptr;
    void* (*rasterSetFromImage)(void* raster, void* image) = nullptr;
    void* (*createTexture)(void* raster) = nullptr;
    int (*destroyTexture)(void* texture) = nullptr;
    void* (*setTextureName)(void* texture, const char* name) = nullptr;
    void* (*setTextureMaskName)(void* texture, const char* name) = nullptr;

    bool RasterBuilderReady() const {
        return createImage && allocateImagePixels && destroyImage && createRaster && rasterSetFromImage;
    }

    bool TxdScannerReady() const {
        return RasterBuilderReady() && txdPoolSlot && forEachTexture;
    }

    bool Ready() const {
        return RasterBuilderReady() && createTexture && setTextureName && setTextureMaskName;
    }
};

struct CachedRwReplacement {
    void* rwTexture = nullptr;
    void* rwRaster = nullptr;
    uint64_t revision = 0;
    unsigned width = 0;
    unsigned height = 0;
    std::string texKey;
};

struct PatchedTexState {
    void* origRaster = nullptr;
    void* appliedRaster = nullptr;
    uint16_t origFilterBits = 0;
    uint32_t shaderId = 0;
    std::string texName;
};

struct OrigMaterialInfo {
    void* origTex = nullptr;
    std::string origName;
};

TextureSetFn g_origTextureSet = nullptr;
DrawElementsFn g_origDrawElements = nullptr;
RwApi g_rw;
std::atomic<void*> g_currentTexture{nullptr};
std::atomic<bool> g_currentReplacedByRw{false};
std::atomic<bool> g_hookInstalled{false};
std::atomic<bool> g_txdScannerReady{false};
std::atomic<bool> g_texHookInstalled{false};

std::mutex g_rwCacheMutex;
std::unordered_map<uint32_t, CachedRwReplacement> g_rwCache;
std::unordered_set<void*> g_ownedRwTextures;
std::vector<void*> g_retiredRwTextures;
std::vector<void*> g_retiredRwRasters;

// Only accessed on the game thread inside TickWorldShaderReplacements() / ApplyVehicleClumpShaders().
std::unordered_map<void*, PatchedTexState> g_patchedTextures;
std::unordered_map<void*, OrigMaterialInfo> g_materialOrigTex;
std::unordered_set<void*> g_activeOverriddenMaterials;
// Populated from EngineModelLoader's verified RwTextureRead hook (catches mobile .texdb textures).
std::mutex g_seenMutex;
std::unordered_map<void*, std::string> g_seenTextures;
std::atomic<int> g_loggedReadCount{0};
uint64_t g_lastMatchRevision = 0;
std::chrono::steady_clock::time_point g_lastScanTime{};
std::atomic<int> g_loggedPatchedCount{0};
bool g_loggedScannerActive = false;
uint32_t g_worldModelScanCursor = 321;
int g_fastWorldScanPassesRemaining = 0;

template <typename T>
T& Field(void* base, size_t offset) {
    return *reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(base) + offset);
}

std::string TextureName(void* texture) {
    if (!texture) return {};
    const char* name = reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(texture) + kRwTextureNameOff);
    size_t len = 0;
    while (len < kRwTextureNameLen && name[len] != '\0') ++len;
    return std::string(name, len);
}

float ShaderTimeSeconds() {
    using clock = std::chrono::steady_clock;
    static const auto start = clock::now();
    return std::chrono::duration<float>(clock::now() - start).count();
}

uint16_t SafeNonMipFilter(uint16_t origFilterBits) {
    uint8_t filterMode = static_cast<uint8_t>(origFilterBits & 0xFFu);
    uint8_t uAddr = static_cast<uint8_t>((origFilterBits >> 8u) & 0x0Fu);
    uint8_t vAddr = static_cast<uint8_t>((origFilterBits >> 12u) & 0x0Fu);
    if (uAddr < 1 || uAddr > 4) uAddr = 1;
    if (vAddr < 1 || vAddr > 4) vAddr = uAddr;
    const uint8_t safeFilter = (filterMode == 1) ? 1u : 2u;
    return static_cast<uint16_t>(safeFilter | (static_cast<uint16_t>(uAddr) << 8u) |
                                 (static_cast<uint16_t>(vAddr) << 12u));
}

void RetireOldRwTexture(void* oldTex) {
    if (!oldTex || !g_rw.destroyTexture) return;
    g_retiredRwTextures.push_back(oldTex);
    // Keep recently retired textures alive so GTA's GraphicsThread finishes draining RenderQueue safely.
    while (g_retiredRwTextures.size() > 64) {
        void* oldest = g_retiredRwTextures.front();
        g_retiredRwTextures.erase(g_retiredRwTextures.begin());
        if (oldest) {
            int& refs = Field<int>(oldest, 0x64);
            if (refs > 0x8000) refs = 1;
            g_rw.destroyTexture(oldest);
        }
    }
}

void* BuildRwRasterFromImage(const DxShader::Image& src) {
    if (!g_rw.RasterBuilderReady() || src.width == 0 || src.height == 0) return nullptr;
    if (src.width > 4096 || src.height > 4096) return nullptr;
    const size_t pixelCount = static_cast<size_t>(src.width) * static_cast<size_t>(src.height);
    if (src.pixels.size() < pixelCount) return nullptr;

    void* image = g_rw.createImage(static_cast<int>(src.width), static_cast<int>(src.height), 32);
    if (!image) return nullptr;
    if (!g_rw.allocateImagePixels(image)) {
        g_rw.destroyImage(image);
        return nullptr;
    }

    const int stride = Field<int>(image, kRwImageStrideOff);
    auto* dstPixels = Field<uint8_t*>(image, kRwImagePixelsOff);
    const size_t rowBytes = static_cast<size_t>(src.width) * 4u;
    if (!dstPixels || stride < static_cast<int>(rowBytes)) {
        g_rw.destroyImage(image);
        return nullptr;
    }

    for (unsigned y = 0; y < src.height; ++y) {
        uint8_t* dstRow = dstPixels + static_cast<size_t>(y) * static_cast<size_t>(stride);
        const size_t rowStart = static_cast<size_t>(y) * static_cast<size_t>(src.width);
        for (unsigned x = 0; x < src.width; ++x) {
            const uint32_t argb = src.pixels[rowStart + x];
            dstRow[x * 4 + 0] = static_cast<uint8_t>((argb >> 16) & 0xFFu);
            dstRow[x * 4 + 1] = static_cast<uint8_t>((argb >> 8) & 0xFFu);
            dstRow[x * 4 + 2] = static_cast<uint8_t>(argb & 0xFFu);
            dstRow[x * 4 + 3] = static_cast<uint8_t>((argb >> 24) & 0xFFu);
        }
    }

    void* raster = g_rw.createRaster(static_cast<int>(src.width), static_cast<int>(src.height), 32, kRwRasterTexture8888);
    if (!raster) {
        g_rw.destroyImage(image);
        return nullptr;
    }
    if (!g_rw.rasterSetFromImage(raster, image)) {
        g_rw.destroyImage(image);
        return nullptr;
    }
    g_rw.destroyImage(image);
    return raster;
}

void* BuildRwTextureFromImage(const DxShader::Image& src, const char* name, uint16_t origFilterBits) {
    if (!g_rw.Ready()) return nullptr;
    void* raster = BuildRwRasterFromImage(src);
    if (!raster) return nullptr;

    void* tex = g_rw.createTexture(raster);
    if (!tex) return nullptr;

    Field<uint16_t>(tex, kRwTextureFilterOff) = SafeNonMipFilter(origFilterBits);
    Field<int>(tex, 0x64) += 0x10000;
    g_rw.setTextureName(tex, name ? name : "mta_shader_tex");
    g_rw.setTextureMaskName(tex, "");
    return tex;
}

bool SelectShaderImage(uint32_t shaderId, DxShader::WorldShaderSnapshot& snap,
                       std::string& outKey, const DxShader::Image*& outImage) {
    outKey.clear();
    outImage = nullptr;
    if (!shaderId) return false;
    if (!DxShader::CopyWorldSnapshot(shaderId, snap) || !snap.effect) return false;
    // Shaders that sample the mesh's own base texture ("0,Texture") blend an auxiliary snow/dirt/envmap
    // texture over the original surface; never overwrite RpMaterial->texture with that auxiliary image.
    if (!snap.effect->objectSamplers.empty()) return false;
    if (snap.textures.empty()) return false;

    if (!snap.effect->samplers.empty()) {
        outKey = snap.effect->samplers[0].texture;
    }
    auto texIt = snap.textures.find(outKey);
    if (texIt == snap.textures.end()) {
        texIt = snap.textures.begin();
        outKey = texIt->first;
    }
    if (texIt == snap.textures.end() || texIt->second.width == 0 || texIt->second.height == 0) {
        return false;
    }
    outImage = &texIt->second;
    return true;
}

void* GetOrCreateReplacementRwRaster(uint32_t shaderId, const std::string& texName) {
    if (!g_rw.RasterBuilderReady() || !shaderId) return nullptr;

    DxShader::WorldShaderSnapshot snap;
    std::string texKey;
    const DxShader::Image* image = nullptr;
    if (!SelectShaderImage(shaderId, snap, texKey, image)) return nullptr;

    std::lock_guard<std::mutex> lock(g_rwCacheMutex);
    auto& entry = g_rwCache[shaderId];
    if (entry.rwRaster &&
        entry.revision == snap.revision &&
        entry.texKey == texKey &&
        entry.width == image->width &&
        entry.height == image->height) {
        return entry.rwRaster;
    }

    void* newRaster = BuildRwRasterFromImage(*image);
    if (!newRaster) return entry.rwRaster;

    if (entry.rwRaster) g_retiredRwRasters.push_back(entry.rwRaster);
    entry.rwRaster = newRaster;
    entry.revision = snap.revision;
    entry.texKey = texKey;
    entry.width = image->width;
    entry.height = image->height;
    WSH_LOGI("Built replacement RwRaster for shader=%u tex='%s' key='%s' (%ux%u) -> %p",
             shaderId, texName.c_str(), texKey.c_str(), entry.width, entry.height, newRaster);
    return newRaster;
}

uint32_t PickBestTextureShader(const std::string& texName, uint32_t entityId,
                               int entityType, bool allowAnyEntityFallback) {
    const std::vector<uint32_t> candidates =
        WorldShaders::ResolveBaseCandidates(texName, entityId, entityType, allowAnyEntityFallback);
    for (uint32_t shaderId : candidates) {
        DxShader::WorldShaderSnapshot snap;
        std::string texKey;
        const DxShader::Image* image = nullptr;
        if (SelectShaderImage(shaderId, snap, texKey, image)) {
            return shaderId;
        }
    }
    return 0;
}

void* GetOrCreateReplacementRwTexture(uint32_t shaderId, void* origTexture, const std::string& texName) {
    if (!g_rw.Ready() || !shaderId || !origTexture) return nullptr;

    DxShader::WorldShaderSnapshot snap;
    std::string texKey;
    const DxShader::Image* image = nullptr;
    if (!SelectShaderImage(shaderId, snap, texKey, image)) return nullptr;

    std::lock_guard<std::mutex> lock(g_rwCacheMutex);
    auto& entry = g_rwCache[shaderId];
    if (entry.rwTexture &&
        entry.revision == snap.revision &&
        entry.texKey == texKey &&
        entry.width == image->width &&
        entry.height == image->height) {
        return entry.rwTexture;
    }

    const uint16_t origFilterBits = Field<uint16_t>(origTexture, kRwTextureFilterOff);
    if (!entry.rwTexture) {
        void* newTex = BuildRwTextureFromImage(*image, texName.c_str(), origFilterBits);
        if (!newTex) return nullptr;
        g_ownedRwTextures.insert(newTex);
        entry.rwTexture = newTex;
        entry.rwRaster = Field<void*>(newTex, kRwTextureRasterOff);
        entry.revision = snap.revision;
        entry.texKey = texKey;
        entry.width = image->width;
        entry.height = image->height;
        WSH_LOGI("Built replacement RwTexture for shader=%u tex='%s' key='%s' (%ux%u) -> %p",
                 shaderId, texName.c_str(), texKey.c_str(), entry.width, entry.height, newTex);
        return newTex;
    }

    void* newRaster = BuildRwRasterFromImage(*image);
    if (!newRaster) return entry.rwTexture;
    void* oldRaster = Field<void*>(entry.rwTexture, kRwTextureRasterOff);
    Field<void*>(entry.rwTexture, kRwTextureRasterOff) = newRaster;
    Field<uint16_t>(entry.rwTexture, kRwTextureFilterOff) = SafeNonMipFilter(origFilterBits);
    if (oldRaster) g_retiredRwRasters.push_back(oldRaster);
    entry.rwRaster = newRaster;
    entry.revision = snap.revision;
    entry.texKey = texKey;
    entry.width = image->width;
    entry.height = image->height;
    WSH_LOGI("Updated owned RwTexture raster for shader=%u tex='%s' key='%s' (%ux%u) -> %p",
             shaderId, texName.c_str(), texKey.c_str(), entry.width, entry.height, entry.rwTexture);
    return entry.rwTexture;
}

void RefreshOwnedRwTextureRasters() {
    if (!g_rw.Ready()) return;
    struct EntryInfo { uint32_t shaderId; void* rwTexture; uint64_t revision; std::string texKey; unsigned width; unsigned height; };
    std::vector<EntryInfo> entries;
    {
        std::lock_guard<std::mutex> lock(g_rwCacheMutex);
        for (const auto& [id, e] : g_rwCache) {
            if (e.rwTexture) entries.push_back({id, e.rwTexture, e.revision, e.texKey, e.width, e.height});
        }
    }
    for (const auto& info : entries) {
        DxShader::WorldShaderSnapshot snap;
        std::string texKey;
        const DxShader::Image* image = nullptr;
        if (!SelectShaderImage(info.shaderId, snap, texKey, image)) continue;
        if (info.revision == snap.revision && info.texKey == texKey &&
            info.width == image->width && info.height == image->height) {
            continue;
        }
        void* newRaster = BuildRwRasterFromImage(*image);
        if (!newRaster) continue;
        std::lock_guard<std::mutex> lock(g_rwCacheMutex);
        auto it = g_rwCache.find(info.shaderId);
        if (it == g_rwCache.end() || it->second.rwTexture != info.rwTexture) {
            g_retiredRwRasters.push_back(newRaster);
            continue;
        }
        void* oldRaster = Field<void*>(it->second.rwTexture, kRwTextureRasterOff);
        Field<void*>(it->second.rwTexture, kRwTextureRasterOff) = newRaster;
        if (oldRaster) g_retiredRwRasters.push_back(oldRaster);
        it->second.rwRaster = newRaster;
        it->second.revision = snap.revision;
        it->second.texKey = texKey;
        it->second.width = image->width;
        it->second.height = image->height;
        WSH_LOGI("Refreshed owned RwTexture raster for shader=%u key='%s' (%ux%u)",
                 info.shaderId, texKey.c_str(), image->width, image->height);
    }
}

struct ScanContext {
    size_t newlyPatched = 0;
    size_t restored = 0;
    size_t totalSeen = 0;
};

void* ScanTextureCallback(void* texture, void* user) {
    if (!texture || !user) return texture;
    auto* ctx = static_cast<ScanContext*>(user);
    ++ctx->totalSeen;

    const std::string texName = TextureName(texture);
    if (texName.empty()) return texture;

    WorldShaderRuntime::RecordVisibleTexture(texName);
    void* curRaster = Field<void*>(texture, kRwTextureRasterOff);

    // Check if we previously patched this RwTexture*.
    auto it = g_patchedTextures.find(texture);
    if (it != g_patchedTextures.end()) {
        if (it->second.texName != texName || it->second.appliedRaster != curRaster) {
            // Slot was unloaded and reused by a brand-new texture; drop stale state.
            g_patchedTextures.erase(it);
            it = g_patchedTextures.end();
        }
    }

    // Match all-entities shaders first (snowmod), then per-entity shaders (vehicle license plates).
    WorldShaders::Layers layers = WorldShaders::Resolve(texName, 0, WorldShaders::kAll);
    if (layers.base == 0 && layers.layers.empty()) {
        layers = WorldShaders::ResolveAnyEntity(texName, WorldShaders::kAll);
    }

    if (layers.base == 0) {
        if (it != g_patchedTextures.end()) {
            Field<void*>(texture, kRwTextureRasterOff) = it->second.origRaster;
            Field<uint16_t>(texture, kRwTextureFilterOff) = it->second.origFilterBits;
            g_patchedTextures.erase(it);
            ++ctx->restored;
        }
        return texture;
    }

    void* replacement = GetOrCreateReplacementRwRaster(layers.base, texName);
    if (!replacement) return texture;

    if (it != g_patchedTextures.end()) {
        if (it->second.appliedRaster == replacement && it->second.shaderId == layers.base) {
            return texture;
        }
        Field<void*>(texture, kRwTextureRasterOff) = replacement;
        it->second.appliedRaster = replacement;
        it->second.shaderId = layers.base;
        ++ctx->newlyPatched;
        return texture;
    }

    PatchedTexState state;
    state.origRaster = curRaster;
    state.appliedRaster = replacement;
    state.origFilterBits = Field<uint16_t>(texture, kRwTextureFilterOff);
    state.shaderId = layers.base;
    state.texName = texName;

    Field<void*>(texture, kRwTextureRasterOff) = replacement;
    Field<uint16_t>(texture, kRwTextureFilterOff) = SafeNonMipFilter(state.origFilterBits);
    g_patchedTextures.emplace(texture, std::move(state));
    ++ctx->newlyPatched;

    const int logged = g_loggedPatchedCount.fetch_add(1, std::memory_order_relaxed);
    if (logged < 8) {
        WSH_LOGI("TXD replaced '%s' -> shader=%u raster=%p (rwTex=%p)",
                 texName.c_str(), layers.base, replacement, texture);
    }
    return texture;
}

void HookTextureSet(void* texture) {
    static thread_local bool g_inHookTextureSet = false;
    if (g_inHookTextureSet) {
        if (g_origTextureSet) g_origTextureSet(texture);
        return;
    }
    g_inHookTextureSet = true;
    struct ResetGuard {
        bool& flag;
        ~ResetGuard() { flag = false; }
    } guard{g_inHookTextureSet};

    g_currentTexture.store(texture, std::memory_order_relaxed);
    g_currentReplacedByRw.store(false, std::memory_order_relaxed);

    if (texture && WorldShaders::Active()) {
        const std::string texName = TextureName(texture);
        if (!texName.empty()) {
            WorldShaderRuntime::RecordVisibleTexture(texName);
            const uint32_t shaderId = PickBestTextureShader(texName, 0, WorldShaders::kAll, true);
            if (shaderId != 0) {
                if (void* replacement = GetOrCreateReplacementRwTexture(shaderId, texture, texName)) {
                    g_currentReplacedByRw.store(true, std::memory_order_relaxed);
                    if (g_origTextureSet) g_origTextureSet(replacement);
                    return;
                }
            }
        }
    }
    if (g_origTextureSet) g_origTextureSet(texture);
}

void HookDrawElements(unsigned mode, int count, unsigned type, const void* indices) {
    auto emit = [&]() {
        if (g_origDrawElements) g_origDrawElements(mode, count, type, indices);
    };
    if (!g_origDrawElements) return;
    if (!WorldShaders::Active() || g_currentReplacedByRw.load(std::memory_order_relaxed)) {
        emit();
        return;
    }
    const std::string name = TextureName(g_currentTexture.load(std::memory_order_relaxed));
    WorldShaders::Layers layers = WorldShaders::Resolve(name, 0, WorldShaders::kAll);
    if (layers.base == 0 && layers.layers.empty()) {
        layers = WorldShaders::ResolveAnyEntity(name, WorldShaders::kAll);
    }
    if (layers.base == 0 && layers.layers.empty()) {
        if (!name.empty()) WorldShaderRuntime::RecordVisibleTexture(name);
        emit();
        return;
    }
    WorldShaderRuntime::DrawWithWorldShaders(name, 0, WorldShaders::kAll, false, ShaderTimeSeconds(), 0,
                                             nullptr, emit);
}

struct ClumpShaderWalkCtx {
    uint32_t vehicleId = 0;
    bool prepareOnly = false;
    int entityType = WorldShaders::kVehicle;
};

bool IsOwnedRwTexture(void* tex) {
    if (!tex) return false;
    std::lock_guard<std::mutex> lock(g_rwCacheMutex);
    return g_ownedRwTextures.count(tex) != 0;
}

bool LookupSeenTextureName(void* tex, std::string& outName) {
    if (!tex) return false;
    std::lock_guard<std::mutex> lock(g_seenMutex);
    auto it = g_seenTextures.find(tex);
    if (it == g_seenTextures.end()) return false;
    outName = it->second;
    return true;
}

bool ExtractValidRwTextureName(void* tex, std::string& outName) {
    if (LookupSeenTextureName(tex, outName) && !outName.empty()) return true;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(tex);
    if (addr < 0x10000u || (addr & 0x7u) != 0) return false;
    void* raster = Field<void*>(tex, kRwTextureRasterOff);
    const uintptr_t rAddr = reinterpret_cast<uintptr_t>(raster);
    if (rAddr < 0x10000u || (rAddr & 0x7u) != 0) return false;
    const char* rawName = reinterpret_cast<const char*>(addr + kRwTextureNameOff);
    size_t len = 0;
    while (len < kRwTextureNameLen && rawName[len] != '\0') {
        const unsigned char ch = static_cast<unsigned char>(rawName[len]);
        if (ch < 0x20u || ch > 0x7Eu) return false;
        ++len;
    }
    if (len == 0 || len == kRwTextureNameLen) return false;
    outName.assign(rawName, len);
    return true;
}

void* GeomMaterialWalkCb(void* material, void* user) {
    if (!material || !user) return material;
    auto* ctx = static_cast<ClumpShaderWalkCtx*>(user);
    void* curTex = Field<void*>(material, kRpMaterialTextureOff);
    if (!curTex) return material;

    if (ctx->prepareOnly) {
        auto it = g_materialOrigTex.find(material);
        if (it != g_materialOrigTex.end()) {
            if (curTex == it->second.origTex) return material;
            if (IsOwnedRwTexture(curTex)) {
                Field<void*>(material, kRpMaterialTextureOff) = it->second.origTex;
                g_activeOverriddenMaterials.erase(material);
                return material;
            }
            std::string dummy;
            if (LookupSeenTextureName(it->second.origTex, dummy)) {
                Field<void*>(material, kRpMaterialTextureOff) = it->second.origTex;
                g_activeOverriddenMaterials.erase(material);
                return material;
            }
            g_activeOverriddenMaterials.erase(material);
            g_materialOrigTex.erase(it);
        }
        if (IsOwnedRwTexture(curTex)) return material;
        std::string texName;
        if (ExtractValidRwTextureName(curTex, texName)) {
            g_materialOrigTex.emplace(material, OrigMaterialInfo{curTex, std::move(texName)});
        }
        return material;
    }

    auto it = g_materialOrigTex.find(material);
    if (it != g_materialOrigTex.end()) {
        if (curTex != it->second.origTex && !IsOwnedRwTexture(curTex)) {
            // RpMaterial address was recycled after unload/reload with a fresh stock RwTexture*.
            g_activeOverriddenMaterials.erase(material);
            g_materialOrigTex.erase(it);
            it = g_materialOrigTex.end();
        }
    }

    if (it == g_materialOrigTex.end()) {
        if (IsOwnedRwTexture(curTex)) return material;
        std::string texName;
        if (!ExtractValidRwTextureName(curTex, texName)) {
            return material;
        }
        if (ctx->entityType != WorldShaders::kVehicle && ctx->vehicleId == 0) {
            if (IsOwnedRwTexture(curTex)) return material;
            WorldShaderRuntime::RecordVisibleTexture(texName);
            const uint32_t shaderId = PickBestTextureShader(texName, 0, ctx->entityType, false);
            if (shaderId == 0) return material;
            if (void* replacement = GetOrCreateReplacementRwTexture(shaderId, curTex, texName)) {
                // Pin stock RwTexture refCount so it stays valid while detached from RpMaterial->texture.
                ++Field<int>(curTex, 0x64);
                g_materialOrigTex.emplace(material, OrigMaterialInfo{curTex, texName});
                Field<void*>(material, kRpMaterialTextureOff) = replacement;
                g_activeOverriddenMaterials.insert(material);
                const int patched = g_loggedPatchedCount.fetch_add(1, std::memory_order_relaxed);
                if (patched < 16) {
                    WSH_LOGI("WorldModel replaced '%s' -> shader=%u rwTex=%p",
                             texName.c_str(), shaderId, replacement);
                }
            }
            return material;
        }
        it = g_materialOrigTex.emplace(material, OrigMaterialInfo{curTex, std::move(texName)}).first;
    }

    // Fast path for resident world models whose material is already overridden and shader revision hasn't changed.
    if (ctx->entityType != WorldShaders::kVehicle && ctx->vehicleId == 0 &&
        g_fastWorldScanPassesRemaining == 0 && IsOwnedRwTexture(curTex)) {
        return material;
    }

    void* const origTex = it->second.origTex;
    const std::string& origName = it->second.origName;
    const uint32_t shaderId = (ctx->vehicleId != 0)
        ? PickBestTextureShader(origName, ctx->vehicleId, ctx->entityType, false)
        : PickBestTextureShader(origName, 0, ctx->entityType, false);

    if (shaderId != 0) {
        if (void* replacement = GetOrCreateReplacementRwTexture(shaderId, origTex, origName)) {
            if (curTex != replacement) {
                Field<void*>(material, kRpMaterialTextureOff) = replacement;
                g_activeOverriddenMaterials.insert(material);
                if (ctx->entityType == WorldShaders::kVehicle) {
                    static int vehSwapLog = 0;
                    if (vehSwapLog < 24) {
                        ++vehSwapLog;
                        WSH_LOGI("VehicleClump entity=%u replaced '%s' -> shader=%u rwTex=%p",
                                 ctx->vehicleId, origName.c_str(), shaderId, replacement);
                    }
                }
            }
            return material;
        }
    }

    if (curTex != origTex && IsOwnedRwTexture(curTex)) {
        Field<void*>(material, kRpMaterialTextureOff) = origTex;
        g_activeOverriddenMaterials.erase(material);
    }
    return material;
}

void WalkGeometryMaterials(void* geom, ClumpShaderWalkCtx* ctx) {
    if (!geom || !ctx) return;
    if (g_rw.geomForAllMaterials) {
        g_rw.geomForAllMaterials(geom, &GeomMaterialWalkCb, ctx);
        return;
    }
    // Direct RpGeometry->matList fallback (+0x28 materials, +0x30 numMaterials, +0x34 space).
    void** mats = Field<void**>(geom, 0x28);
    const int32_t numMats = Field<int32_t>(geom, 0x30);
    const int32_t space = Field<int32_t>(geom, 0x34);
    if (mats && numMats > 0 && numMats <= space && numMats <= 256) {
        for (int32_t i = 0; i < numMats; ++i) {
            if (mats[i]) GeomMaterialWalkCb(mats[i], ctx);
        }
    }
}

void* AtomicMaterialWalkCb(void* atomic, void* user) {
    if (!atomic || !user) return atomic;
    void* geom = Field<void*>(atomic, kRpAtomicGeometryOff);
    if (geom) {
        WalkGeometryMaterials(geom, static_cast<ClumpShaderWalkCtx*>(user));
    }
    return atomic;
}

void WalkClumpMaterials(void* clump, ClumpShaderWalkCtx& ctx) {
    if (!clump) return;
    if (g_rw.clumpForAllAtomics) {
        g_rw.clumpForAllAtomics(clump, &AtomicMaterialWalkCb, &ctx);
        return;
    }
    // Direct RpClump->atomicList (RwLinkList at +0x10; RpAtomic inClumpLink at +0x60, clump at +0x58).
    auto* listHead = reinterpret_cast<uint8_t*>(clump) + 0x10;
    void* link = Field<void*>(listHead, 0x00);
    int walked = 0;
    for (int guard = 0; link && link != listHead && guard < 128; ++guard) {
        void* atomic = static_cast<uint8_t*>(link) - 0x60;
        if (Field<uint8_t>(atomic, 0x00) != 1 || Field<void*>(atomic, 0x58) != clump) break;
        AtomicMaterialWalkCb(atomic, &ctx);
        ++walked;
        link = Field<void*>(link, 0x00);
    }
    if (walked == 0 && g_rw.firstAtomic) {
        if (void* first = g_rw.firstAtomic(clump)) {
            AtomicMaterialWalkCb(first, &ctx);
        }
    }
}

// Walks resident world RpAtomic / RpClump models in CModelInfo::ms_modelInfoPtrs so map roads, sidewalks,
// and buildings that streamed in before snowmod/bilboards started also receive RwTextureCreate swaps.
static uint32_t s_scannedModelRev[20000] = {};

void ScanResidentWorldModels(uint32_t maxModels) {
    if (!g_rw.Ready() || !g_rw.modelInfoPtrs || !g_rw.streamingInfo) return;
    constexpr uint32_t kMinWorldId = 321;
    constexpr uint32_t kMaxWorldId = 20000;
    const uint32_t curRev = static_cast<uint32_t>(g_lastMatchRevision) + 1u;
    ClumpShaderWalkCtx ctx{0, false, WorldShaders::kWorld | WorldShaders::kObject};

    uint32_t id = g_worldModelScanCursor;
    if (id < kMinWorldId || id >= kMaxWorldId) id = kMinWorldId;

    for (uint32_t step = 0; step < maxModels; ++step) {
        const uint32_t cur = id++;
        if (id >= kMaxWorldId) id = kMinWorldId;

        if ((cur >= 384 && cur <= 397) || (cur >= 400 && cur <= 611)) continue;
        // CStreaming::ms_aInfoForModel stride 0x14, +0x10 == 1 means LOADSTATE_LOADED.
        if (g_rw.streamingInfo[0x14u * cur + 0x10u] != 1u) {
            s_scannedModelRev[cur] = 0;
            continue;
        }
        if (g_fastWorldScanPassesRemaining == 0 && s_scannedModelRev[cur] == curRev) continue;

        void* info = g_rw.modelInfoPtrs[cur];
        if (!info) continue;
        void* vtbl = *static_cast<void**>(info);
        if (!vtbl) continue;
        // Skip CVehicleModelInfo (6) and CPedModelInfo (7), including custom allocated vehicle/ped slots.
        const uint8_t modelType = Field<uint8_t (*)(void*)>(vtbl, 0x28)(info);
        if (modelType == 6 || modelType == 7) {
            s_scannedModelRev[cur] = curRev;
            continue;
        }

        void* rwObj = Field<void*>(info, 0x40);
        if (!rwObj) continue;
        const uint8_t rwType = Field<uint8_t>(rwObj, 0x00);
        if (rwType == 1) { // rpATOMIC
            void* geom = Field<void*>(rwObj, kRpAtomicGeometryOff);
            if (geom) WalkGeometryMaterials(geom, &ctx);
        } else if (rwType == 2) { // rpCLUMP
            WalkClumpMaterials(rwObj, ctx);
        }
        s_scannedModelRev[cur] = curRev;
    }
    g_worldModelScanCursor = id;
}

}  // namespace

void PrepareVehicleClumpShaders(void* clump) {
    if (!clump || !g_rw.Ready()) return;
    if (!WorldShaders::HasAnyEntityMatches() && g_activeOverriddenMaterials.empty()) return;
    ClumpShaderWalkCtx ctx{0, true, WorldShaders::kVehicle};
    WalkClumpMaterials(clump, ctx);
}

void ApplyVehicleClumpShaders(void* clump, uint32_t vehicleId) {
    if (!clump || !g_rw.Ready()) return;
    if (!WorldShaders::HasAnyEntityMatches() && g_activeOverriddenMaterials.empty()) return;
    ClumpShaderWalkCtx ctx{vehicleId, false, WorldShaders::kVehicle};
    WalkClumpMaterials(clump, ctx);
}

void* OnWorldTextureRead(void* rwTexture, const char* name) {
    if (!rwTexture || !name || !name[0]) return nullptr;
    std::string texName(name);
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        if (g_seenTextures.size() < 65536) {
            g_seenTextures[rwTexture] = texName;
        }
    }
    const int logged = g_loggedReadCount.fetch_add(1, std::memory_order_relaxed);
    if (logged < 8) {
        WSH_LOGI("RwTextureRead seen '%s' (%p)", texName.c_str(), rwTexture);
    } else {
        std::string lower = texName;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower.find("plate") != std::string::npos ||
            lower.find("nomer") != std::string::npos ||
            lower.find("carplate") != std::string::npos ||
            lower.find("sign") != std::string::npos) {
            static std::atomic<int> plateSeenLog{0};
            if (plateSeenLog.fetch_add(1, std::memory_order_relaxed) < 16) {
                WSH_LOGI("RwTextureRead plate-candidate '%s' (%p)", texName.c_str(), rwTexture);
            }
        }
    }
    WorldShaderRuntime::RecordVisibleTexture(texName);
    if (!g_rw.Ready() || !WorldShaders::Active()) return nullptr;

    static thread_local bool inReadPatch = false;
    if (inReadPatch) return nullptr;
    inReadPatch = true;
    struct ResetGuard {
        bool& flag;
        ~ResetGuard() { flag = false; }
    } guard{inReadPatch};

    // Apply all-entities texture shaders at read time (snowmod, billboards). Per-vehicle shaders
    // (license plates) are applied per-clump in ApplyVehicleClumpShaders so each car shows its own plate.
    const uint32_t shaderId = PickBestTextureShader(texName, 0, WorldShaders::kAll, false);
    if (shaderId == 0) return nullptr;

    void* replacement = GetOrCreateReplacementRwTexture(shaderId, rwTexture, texName);
    if (replacement) {
        const int patched = g_loggedPatchedCount.fetch_add(1, std::memory_order_relaxed);
        if (patched < 12) {
            WSH_LOGI("RwTextureRead replaced '%s' -> shader=%u rwTex=%p",
                     texName.c_str(), shaderId, replacement);
        }
    }
    return replacement;
}

void TickWorldShaderReplacements() {
    if (!g_txdScannerReady.load(std::memory_order_relaxed)) return;
    if (!WorldShaders::Active()) return;

    const auto now = std::chrono::steady_clock::now();
    const uint64_t rev = WorldShaders::Revision();
    const bool revChanged = (rev != g_lastMatchRevision);
    if (revChanged) {
        g_worldModelScanCursor = 321;
        g_fastWorldScanPassesRemaining = 5;
    }

    if (g_fastWorldScanPassesRemaining > 0) {
        --g_fastWorldScanPassesRemaining;
        ScanResidentWorldModels(4000);
    }

    const bool intervalElapsed =
        g_lastScanTime.time_since_epoch().count() == 0 ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastScanTime).count() >= 250;
    if (!revChanged && !intervalElapsed) return;

    g_lastMatchRevision = rev;
    g_lastScanTime = now;

    // Poll any pending or updated rt:/tx: render targets (e.g. dynamic license plates).
    DxShader::RefreshDynamicWorldTextures();
    // Update our own RwTextureCreate-backed textures when a shader receives or updates its image.
    RefreshOwnedRwTextureRasters();
    // Sweep resident world models so newly streamed roads/buildings turn snowy within 250ms.
    if (g_fastWorldScanPassesRemaining == 0) {
        ScanResidentWorldModels(19700);
    }

    if (!g_loggedScannerActive) {
        g_loggedScannerActive = true;
        WSH_LOGI("RwTextureRead + WorldModel material override active (safe RwTextureCreate path)");
    }

    size_t captured = 0;
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        captured = g_seenTextures.size();
    }
    static size_t lastCapturedLogged = 0;
    static int revSummaryLogs = 0;
    if (captured >= lastCapturedLogged + 50 || lastCapturedLogged == 0) {
        lastCapturedLogged = captured;
        WSH_LOGI("Status: captured=%zu replaced=%d active=%d",
                 captured, g_loggedPatchedCount.load(std::memory_order_relaxed),
                 WorldShaders::Active() ? 1 : 0);
        if (captured >= 100 && captured <= 2000) {
            const std::string summary = WorldShaders::DebugSummary();
            WSH_LOGI("MatchSummary: %s", summary.c_str());
        }
    } else if (revChanged && revSummaryLogs < 20) {
        ++revSummaryLogs;
        const std::string summary = WorldShaders::DebugSummary();
        WSH_LOGI("MatchSummary(rev): %s", summary.c_str());
    }
}

void InstallWorldShaderHook(void* gtasaHandle) {
    if (!gtasaHandle) {
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }
    if (g_hookInstalled.load(std::memory_order_relaxed)) {
        WorldShaderRuntime::SetNativeDrawHookInstalled(true);
        return;
    }

    // Verified RenderWare symbols present in libGTASA.so 2.10 arm64 (EngineModelLoader.cpp / RenderGuard.cpp).
    g_rw.txdPoolSlot = static_cast<void**>(dlsym(gtasaHandle, "_ZN9CTxdStore11ms_pTxdPoolE"));
    g_rw.modelInfoPtrs = static_cast<void**>(dlsym(gtasaHandle, "_ZN10CModelInfo16ms_modelInfoPtrsE"));
    g_rw.streamingInfo = static_cast<const uint8_t*>(dlsym(gtasaHandle, "_ZN10CStreaming16ms_aInfoForModelE"));
    g_rw.forEachTexture = reinterpret_cast<RwTexDictForAllFn>(
        dlsym(gtasaHandle, "_Z29RwTexDictionaryForAllTexturesPK15RwTexDictionaryPFP9RwTextureS3_PvES4_"));
    g_rw.clumpForAllAtomics = reinterpret_cast<RpClumpForAllAtomicsFn>(
        dlsym(gtasaHandle, "_Z20RpClumpForAllAtomicsP7RpClumpPFP8RpAtomicS2_PvES3_"));
    if (!g_rw.clumpForAllAtomics) {
        g_rw.clumpForAllAtomics = reinterpret_cast<RpClumpForAllAtomicsFn>(
            dlsym(gtasaHandle, "_Z20RpClumpForAllAtomicsPK7RpClumpPFP8RpAtomicS2_PvES4_"));
    }
    if (!g_rw.clumpForAllAtomics) {
        g_rw.clumpForAllAtomics = reinterpret_cast<RpClumpForAllAtomicsFn>(
            dlsym(gtasaHandle, "RpClumpForAllAtomics"));
    }
    g_rw.geomForAllMaterials = reinterpret_cast<RpGeomForAllMaterialsFn>(
        dlsym(gtasaHandle, "_Z25RpGeometryForAllMaterialsP10RpGeometryPFP10RpMaterialS2_PvES3_"));
    if (!g_rw.geomForAllMaterials) {
        g_rw.geomForAllMaterials = reinterpret_cast<RpGeomForAllMaterialsFn>(
            dlsym(gtasaHandle, "_Z25RpGeometryForAllMaterialsPK10RpGeometryPFP10RpMaterialS2_PvES4_"));
    }
    if (!g_rw.geomForAllMaterials) {
        g_rw.geomForAllMaterials = reinterpret_cast<RpGeomForAllMaterialsFn>(
            dlsym(gtasaHandle, "RpGeometryForAllMaterials"));
    }
    g_rw.firstAtomic = reinterpret_cast<decltype(g_rw.firstAtomic)>(
        dlsym(gtasaHandle, "_Z14GetFirstAtomicP7RpClump"));
    g_rw.createImage = reinterpret_cast<decltype(g_rw.createImage)>(dlsym(gtasaHandle, "_Z13RwImageCreateiii"));
    g_rw.allocateImagePixels = reinterpret_cast<decltype(g_rw.allocateImagePixels)>(dlsym(gtasaHandle, "_Z21RwImageAllocatePixelsP7RwImage"));
    g_rw.destroyImage = reinterpret_cast<decltype(g_rw.destroyImage)>(dlsym(gtasaHandle, "_Z14RwImageDestroyP7RwImage"));
    g_rw.createRaster = reinterpret_cast<decltype(g_rw.createRaster)>(dlsym(gtasaHandle, "_Z14RwRasterCreateiiii"));
    g_rw.rasterSetFromImage = reinterpret_cast<decltype(g_rw.rasterSetFromImage)>(dlsym(gtasaHandle, "_Z20RwRasterSetFromImageP8RwRasterP7RwImage"));
    g_rw.createTexture = reinterpret_cast<decltype(g_rw.createTexture)>(dlsym(gtasaHandle, "_Z15RwTextureCreateP8RwRaster"));
    g_rw.destroyTexture = reinterpret_cast<decltype(g_rw.destroyTexture)>(dlsym(gtasaHandle, "_Z16RwTextureDestroyP9RwTexture"));
    g_rw.setTextureName = reinterpret_cast<decltype(g_rw.setTextureName)>(dlsym(gtasaHandle, "_Z16RwTextureSetNameP9RwTexturePKc"));
    g_rw.setTextureMaskName = reinterpret_cast<decltype(g_rw.setTextureMaskName)>(dlsym(gtasaHandle, "_Z20RwTextureSetMaskNameP9RwTexturePKc"));

    const bool txdReady = g_rw.TxdScannerReady();
    g_txdScannerReady.store(txdReady, std::memory_order_relaxed);
    WSH_LOGI("Init: txdScannerReady=%d rwBuilderReady=%d clumpAtomics=%p geomMaterials=%p",
             txdReady ? 1 : 0, g_rw.RasterBuilderReady() ? 1 : 0,
             reinterpret_cast<void*>(g_rw.clumpForAllAtomics),
             reinterpret_cast<void*>(g_rw.geomForAllMaterials));

    // Optional emu_TextureSet / emu_glDrawElements hooks when exported.
    void* drawElements = dlsym(gtasaHandle, "_Z17emu_glDrawElementsjijPKv");
    if (!drawElements) drawElements = dlsym(gtasaHandle, "emu_glDrawElements");
    void* texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetP9RwTexture");
    if (!texSet) texSet = dlsym(gtasaHandle, "emu_TextureSet");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetPv");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetP9RwTexturei");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z15RQSetTextureSetP9RwTexture");

    bool texHooked = false;
    bool drawHooked = false;
#if defined(__ANDROID__) && defined(__aarch64__)
    static Hook::MemoryPatcher drawPatcher;
    static Hook::MemoryPatcher texPatcher;
    if (texSet) {
        const auto texHook = texPatcher.installHook(reinterpret_cast<uintptr_t>(texSet),
                                                    reinterpret_cast<uintptr_t>(&HookTextureSet));
        if (texHook.success && texHook.trampolineAddress != 0) {
            g_origTextureSet = reinterpret_cast<TextureSetFn>(texHook.trampolineAddress);
            texHooked = true;
            WSH_LOGI("emu_TextureSet hooked at %p", texSet);
        } else {
            WSH_LOGE("emu_TextureSet hook failed: %s", texHook.errorMessage.c_str());
        }
    }
    if (drawElements) {
        const auto drawHook = drawPatcher.installHook(reinterpret_cast<uintptr_t>(drawElements),
                                                      reinterpret_cast<uintptr_t>(&HookDrawElements));
        if (drawHook.success && drawHook.trampolineAddress != 0) {
            g_origDrawElements = reinterpret_cast<DrawElementsFn>(drawHook.trampolineAddress);
            drawHooked = true;
            WSH_LOGI("emu_glDrawElements hooked at %p", drawElements);
        }
    }
#endif
    g_texHookInstalled.store(texHooked, std::memory_order_relaxed);
    const bool ready = txdReady || texHooked;
    g_hookInstalled.store(ready, std::memory_order_relaxed);
    WorldShaderRuntime::SetNativeDrawHookInstalled(ready);
    WSH_LOGI("WorldShaderHook result: ready=%d txdScanner=%d texHook=%d drawHook=%d",
             ready ? 1 : 0, txdReady ? 1 : 0, texHooked ? 1 : 0, drawHooked ? 1 : 0);
}

}  // namespace WorldRPG::Gta
