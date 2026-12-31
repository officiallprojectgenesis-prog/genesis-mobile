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
#include <vector>

#define WSH_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WorldRPGNeon", "WorldShader: " __VA_ARGS__)
#define WSH_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WorldRPGNeon", "WorldShader: " __VA_ARGS__)

namespace WorldRPG::Gta {
namespace {

// Verified libGTASA.so 2.10 arm64 offsets (EngineModelLoader.cpp):
//   CTxdStore::ms_pTxdPool = CPool<TxdDef>* (m_pObjects +0x00, m_byteMap +0x08, m_nSize +0x10)
//   TxdDef stride 0x40, TxdDef +0x00 = RwTexDictionary*
//   RwTexture +0x00: RwRaster* raster
//   RwTexture +0x20: 32-byte C string name
//   RwTexture +0x60: uint16 filter/addressing (bits 0..7 filter, 8..11 uAddr, 12..15 vAddr)
//   RwImage   +0x10: int32 stride
//   RwImage   +0x18: uint8_t* cpPixels
constexpr size_t kTxdDefStride = 0x40;
constexpr size_t kRwTextureRasterOff = 0x00;
constexpr size_t kRwTextureNameOff = 0x20;
constexpr size_t kRwTextureNameLen = 32;
constexpr size_t kRwTextureFilterOff = 0x60;
constexpr size_t kRwImageStrideOff = 0x10;
constexpr size_t kRwImagePixelsOff = 0x18;

// rwRASTERTYPETEXTURE (0x04) | rwRASTERFORMAT8888 (0x0500), no mipmaps.
constexpr int kRwRasterTexture8888 = 0x0504;

using RwTexDictForAllFn = void* (*)(const void* dict, void* (*cb)(void*, void*), void* data);
using TextureSetFn = void (*)(void* texture);
using DrawElementsFn = void (*)(unsigned mode, int count, unsigned type, const void* indices);

struct RwApi {
    void** txdPoolSlot = nullptr;
    RwTexDictForAllFn forEachTexture = nullptr;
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
std::vector<void*> g_retiredRwTextures;
std::vector<void*> g_retiredRwRasters;

// Only accessed on the game thread inside TickWorldShaderReplacements().
std::unordered_map<void*, PatchedTexState> g_patchedTextures;
// Populated from EngineModelLoader's verified RwTextureRead hook (catches mobile .texdb textures).
std::mutex g_seenMutex;
std::unordered_map<void*, std::string> g_seenTextures;
std::atomic<int> g_loggedReadCount{0};
uint64_t g_lastMatchRevision = 0;
std::chrono::steady_clock::time_point g_lastScanTime{};
std::atomic<int> g_loggedPatchedCount{0};
bool g_loggedScannerActive = false;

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
        if (oldest) g_rw.destroyTexture(oldest);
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

void* GetOrCreateReplacementRwTexture(uint32_t shaderId, void* origTexture, const std::string& texName) {
    if (!g_rw.Ready() || !shaderId || !origTexture) return nullptr;

    DxShader::WorldShaderSnapshot snap;
    std::string texKey;
    const DxShader::Image* image = nullptr;
    const bool hasImage = SelectShaderImage(shaderId, snap, texKey, image);

    DxShader::Image placeholder;
    if (!hasImage) {
        if (!snap.effect) return nullptr;
        std::string lower = texName;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool isPlate = lower.find("plate") != std::string::npos ||
                             lower.find("nomer") != std::string::npos ||
                             lower.find("license") != std::string::npos;
        if (!isPlate) return nullptr;
        placeholder.width = 1;
        placeholder.height = 1;
        placeholder.pixels = {0xFFFFFFFFu};
        image = &placeholder;
        texKey = "__pending__";
        static int pendingDiag = 0;
        if (pendingDiag++ < 16) {
            WSH_LOGI("Plate pending shader=%u tex='%s' texCount=%zu rev=%llu",
                     shaderId, texName.c_str(), snap.textures.size(),
                     static_cast<unsigned long long>(snap.revision));
        }
    }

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

    // Update the raster on our OWN RwTextureCreate-backed RwTexture* so vehicles/models
    // that already received it (e.g. plate1 loaded before onClientRender) show the real texture.
    if (!hasImage) return entry.rwTexture;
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
            WorldShaders::Layers layers = WorldShaders::Resolve(texName, 0, WorldShaders::kAll);
            if (layers.base == 0 && layers.layers.empty()) {
                layers = WorldShaders::ResolveAnyEntity(texName, WorldShaders::kAll);
            }
            if (layers.base != 0) {
                if (void* replacement = GetOrCreateReplacementRwTexture(layers.base, texture, texName)) {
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

}  // namespace

void* OnWorldTextureRead(void* rwTexture, const char* name) {
    if (!rwTexture || !name || !name[0]) return nullptr;
    std::string texName(name);
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        if (g_seenTextures.size() < 16384) {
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

    // Match all-entities shaders first (snowmod), then per-entity shaders (vehicle license plates).
    WorldShaders::Layers layers = WorldShaders::Resolve(texName, 0, WorldShaders::kAll);
    if (layers.base == 0 && layers.layers.empty()) {
        layers = WorldShaders::ResolveAnyEntity(texName, WorldShaders::kAll);
    }
    if (layers.base == 0) return nullptr;

    void* replacement = GetOrCreateReplacementRwTexture(layers.base, rwTexture, texName);
    if (replacement) {
        const int patched = g_loggedPatchedCount.fetch_add(1, std::memory_order_relaxed);
        if (patched < 12) {
            WSH_LOGI("RwTextureRead replaced '%s' -> shader=%u rwTex=%p",
                     texName.c_str(), layers.base, replacement);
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
    const bool intervalElapsed =
        g_lastScanTime.time_since_epoch().count() == 0 ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastScanTime).count() >= 500;
    if (!revChanged && !intervalElapsed) return;

    g_lastMatchRevision = rev;
    g_lastScanTime = now;

    // Poll any pending or updated rt:/tx: render targets (e.g. dynamic license plates).
    DxShader::RefreshDynamicWorldTextures();
    // Update our own RwTextureCreate-backed textures when a shader receives or updates its image.
    RefreshOwnedRwTextureRasters();

    if (!g_loggedScannerActive) {
        g_loggedScannerActive = true;
        WSH_LOGI("RwTextureRead override active (safe RwTextureCreate path)");
    }

    size_t captured = 0;
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        captured = g_seenTextures.size();
    }
    static size_t lastCapturedLogged = 0;
    if (captured >= lastCapturedLogged + 50 || lastCapturedLogged == 0) {
        lastCapturedLogged = captured;
        WSH_LOGI("Status: captured=%zu replaced=%d active=%d",
                 captured, g_loggedPatchedCount.load(std::memory_order_relaxed),
                 WorldShaders::Active() ? 1 : 0);
        if (captured >= 100 && captured <= 2000) {
            const std::string summary = WorldShaders::DebugSummary();
            WSH_LOGI("MatchSummary: %s", summary.c_str());
        }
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
    g_rw.forEachTexture = reinterpret_cast<RwTexDictForAllFn>(
        dlsym(gtasaHandle, "_Z29RwTexDictionaryForAllTexturesPK15RwTexDictionaryPFP9RwTextureS3_PvES4_"));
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
    WSH_LOGI("Init: txdScannerReady=%d rwBuilderReady=%d txdPool=%p forEachTex=%p",
             txdReady ? 1 : 0, g_rw.RasterBuilderReady() ? 1 : 0,
             static_cast<void*>(g_rw.txdPoolSlot), reinterpret_cast<void*>(g_rw.forEachTexture));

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
