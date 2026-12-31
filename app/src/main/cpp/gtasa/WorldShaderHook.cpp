#include "WorldShaderHook.h"

#include "../hook/MemoryPatcher.h"
#include "../shared/DxShader.h"
#include "../shared/FxWorld.h"
#include "../shared/WorldShaderMatches.h"
#include "../shared/WorldShaderRuntime.h"

#include <android/log.h>
#include <atomic>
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
//   RwTexture +0x20: 32-byte C string name
//   RwTexture +0x60: uint16 filter/addressing (bits 0..7 filter, 8..11 uAddr, 12..15 vAddr)
//   RwImage   +0x10: int32 stride
//   RwImage   +0x18: uint8_t* cpPixels
constexpr size_t kRwTextureNameOff = 0x20;
constexpr size_t kRwTextureNameLen = 32;
constexpr size_t kRwTextureFilterOff = 0x60;
constexpr size_t kRwImageStrideOff = 0x10;
constexpr size_t kRwImagePixelsOff = 0x18;

// rwRASTERTYPETEXTURE (0x04) | rwRASTERFORMAT8888 (0x0500), no mipmaps.
constexpr int kRwRasterTexture8888 = 0x0504;

using TextureSetFn = void (*)(void* texture);
using DrawElementsFn = void (*)(unsigned mode, int count, unsigned type, const void* indices);

struct RwApi {
    void* (*createImage)(int w, int h, int depth) = nullptr;
    void* (*allocateImagePixels)(void* image) = nullptr;
    int (*destroyImage)(void* image) = nullptr;
    void* (*createRaster)(int w, int h, int depth, int flags) = nullptr;
    void* (*rasterSetFromImage)(void* raster, void* image) = nullptr;
    void* (*createTexture)(void* raster) = nullptr;
    int (*destroyTexture)(void* texture) = nullptr;
    void* (*setTextureName)(void* texture, const char* name) = nullptr;
    void* (*setTextureMaskName)(void* texture, const char* name) = nullptr;

    bool Ready() const {
        return createImage && allocateImagePixels && destroyImage && createRaster &&
               rasterSetFromImage && createTexture && setTextureName && setTextureMaskName;
    }
};

struct CachedRwReplacement {
    void* rwTexture = nullptr;
    uint64_t revision = 0;
    unsigned width = 0;
    unsigned height = 0;
    std::string texKey;
};

TextureSetFn g_origTextureSet = nullptr;
DrawElementsFn g_origDrawElements = nullptr;
RwApi g_rw;
std::atomic<void*> g_currentTexture{nullptr};
std::atomic<bool> g_currentReplacedByRw{false};
bool g_hookInstalled = false;

std::mutex g_rwCacheMutex;
std::unordered_map<uint32_t, CachedRwReplacement> g_rwCache;
std::vector<void*> g_retiredRwTextures;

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

void* BuildRwTextureFromImage(const DxShader::Image& src, const char* name, uint16_t origFilterBits) {
    if (!g_rw.Ready() || src.width == 0 || src.height == 0) return nullptr;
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

    void* tex = g_rw.createTexture(raster);
    if (!tex) return nullptr;

    // Copy original texture addressing (wrap/clamp/mirror) and force safe non-mipmapped filtering (1=NEAREST, 2=LINEAR).
    uint8_t filterMode = static_cast<uint8_t>(origFilterBits & 0xFFu);
    uint8_t uAddr = static_cast<uint8_t>((origFilterBits >> 8u) & 0x0Fu);
    uint8_t vAddr = static_cast<uint8_t>((origFilterBits >> 12u) & 0x0Fu);
    if (uAddr < 1 || uAddr > 4) uAddr = 1;
    if (vAddr < 1 || vAddr > 4) vAddr = uAddr;
    const uint8_t safeFilter = (filterMode == 1) ? 1u : 2u;
    Field<uint16_t>(tex, kRwTextureFilterOff) =
        static_cast<uint16_t>(safeFilter | (static_cast<uint16_t>(uAddr) << 8u) |
                              (static_cast<uint16_t>(vAddr) << 12u));

    g_rw.setTextureName(tex, name ? name : "mta_shader_tex");
    g_rw.setTextureMaskName(tex, "");
    return tex;
}

void* GetOrCreateReplacementRwTexture(uint32_t shaderId, void* origTexture, const std::string& texName) {
    if (!g_rw.Ready() || !shaderId || !origTexture) return nullptr;

    DxShader::WorldShaderSnapshot snap;
    if (!DxShader::CopyWorldSnapshot(shaderId, snap) || !snap.effect) return nullptr;
    if (snap.textures.empty()) return nullptr;

    // Pick the shader's first sampler texture (e.g. gTexture) when available, else first assigned texture.
    std::string texKey;
    if (!snap.effect->samplers.empty()) {
        texKey = snap.effect->samplers[0].texture;
    }
    auto texIt = snap.textures.find(texKey);
    if (texIt == snap.textures.end()) {
        texIt = snap.textures.begin();
        texKey = texIt->first;
    }
    if (texIt == snap.textures.end() || texIt->second.width == 0 || texIt->second.height == 0) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_rwCacheMutex);
    auto& entry = g_rwCache[shaderId];
    if (entry.rwTexture &&
        entry.revision == snap.revision &&
        entry.texKey == texKey &&
        entry.width == texIt->second.width &&
        entry.height == texIt->second.height) {
        return entry.rwTexture;
    }

    const uint16_t origFilterBits = Field<uint16_t>(origTexture, kRwTextureFilterOff);
    void* newTex = BuildRwTextureFromImage(texIt->second, texName.c_str(), origFilterBits);
    if (!newTex) return entry.rwTexture;

    if (entry.rwTexture) RetireOldRwTexture(entry.rwTexture);
    entry.rwTexture = newTex;
    entry.revision = snap.revision;
    entry.texKey = texKey;
    entry.width = texIt->second.width;
    entry.height = texIt->second.height;
    WSH_LOGI("Built replacement RwTexture for shader=%u tex='%s' key='%s' (%ux%u) -> %p",
             shaderId, texName.c_str(), texKey.c_str(), entry.width, entry.height, newTex);
    return newTex;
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
            static std::atomic<int> g_loggedTextures{0};
            if (g_loggedTextures.fetch_add(1, std::memory_order_relaxed) < 5) {
                WSH_LOGI("HookTextureSet seen tex='%s'", texName.c_str());
            }
            // Match all-entities shaders first (snowmod), then per-entity shaders (vehicle license plates).
            WorldShaders::Layers layers = WorldShaders::Resolve(texName, 0, WorldShaders::kAll);
            if (layers.base == 0 && layers.layers.empty()) {
                layers = WorldShaders::ResolveAnyEntity(texName, WorldShaders::kAll);
            }
            if (layers.base != 0) {
                if (void* replacement = GetOrCreateReplacementRwTexture(layers.base, texture, texName)) {
                    static std::atomic<int> g_loggedMatches{0};
                    if (g_loggedMatches.fetch_add(1, std::memory_order_relaxed) < 10) {
                        WSH_LOGI("Replaced RwTexture '%s' -> shader=%u rwTex=%p",
                                 texName.c_str(), layers.base, replacement);
                    }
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

void InstallWorldShaderHook(void* gtasaHandle) {
    if (!gtasaHandle) {
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }
    if (g_hookInstalled) {
        WorldShaderRuntime::SetNativeDrawHookInstalled(true);
        return;
    }

    // Resolve RenderWare texture builder symbols (same symbols EngineModelLoader.cpp uses).
    g_rw.createImage = reinterpret_cast<decltype(g_rw.createImage)>(dlsym(gtasaHandle, "_Z13RwImageCreateiii"));
    g_rw.allocateImagePixels = reinterpret_cast<decltype(g_rw.allocateImagePixels)>(dlsym(gtasaHandle, "_Z21RwImageAllocatePixelsP7RwImage"));
    g_rw.destroyImage = reinterpret_cast<decltype(g_rw.destroyImage)>(dlsym(gtasaHandle, "_Z14RwImageDestroyP7RwImage"));
    g_rw.createRaster = reinterpret_cast<decltype(g_rw.createRaster)>(dlsym(gtasaHandle, "_Z14RwRasterCreateiiii"));
    g_rw.rasterSetFromImage = reinterpret_cast<decltype(g_rw.rasterSetFromImage)>(dlsym(gtasaHandle, "_Z20RwRasterSetFromImageP8RwRasterP7RwImage"));
    g_rw.createTexture = reinterpret_cast<decltype(g_rw.createTexture)>(dlsym(gtasaHandle, "_Z15RwTextureCreateP8RwRaster"));
    g_rw.destroyTexture = reinterpret_cast<decltype(g_rw.destroyTexture)>(dlsym(gtasaHandle, "_Z16RwTextureDestroyP9RwTexture"));
    g_rw.setTextureName = reinterpret_cast<decltype(g_rw.setTextureName)>(dlsym(gtasaHandle, "_Z16RwTextureSetNameP9RwTexturePKc"));
    g_rw.setTextureMaskName = reinterpret_cast<decltype(g_rw.setTextureMaskName)>(dlsym(gtasaHandle, "_Z20RwTextureSetMaskNameP9RwTexturePKc"));
    WSH_LOGI("RenderWare builder ready=%d", g_rw.Ready() ? 1 : 0);

    void* drawElements = dlsym(gtasaHandle, "_Z17emu_glDrawElementsjijPKv");
    if (!drawElements) drawElements = dlsym(gtasaHandle, "emu_glDrawElements");
    void* texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetP9RwTexture");
    if (!texSet) texSet = dlsym(gtasaHandle, "emu_TextureSet");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetPv");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetP9RwTexturei");
    if (!texSet) texSet = dlsym(gtasaHandle, "_Z15RQSetTextureSetP9RwTexture");
    WSH_LOGI("Probed symbols: emu_glDrawElements=%p emu_TextureSet=%p rwReady=%d",
             drawElements, texSet, g_rw.Ready() ? 1 : 0);
    if (!texSet && !drawElements) {
        WSH_LOGE("DIAG missing both emu_glDrawElements and emu_TextureSet");
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }

#if defined(__ANDROID__) && defined(__aarch64__)
    static Hook::MemoryPatcher drawPatcher;
    static Hook::MemoryPatcher texPatcher;
    bool texHooked = false;
    bool drawHooked = false;
    if (texSet) {
        const auto texHook = texPatcher.installHook(reinterpret_cast<uintptr_t>(texSet),
                                                    reinterpret_cast<uintptr_t>(&HookTextureSet));
        if (texHook.success && texHook.trampolineAddress != 0) {
            g_origTextureSet = reinterpret_cast<TextureSetFn>(texHook.trampolineAddress);
            texHooked = true;
            WSH_LOGI("emu_TextureSet hooked at %p", texSet);
        } else {
            WSH_LOGE("DIAG emu_TextureSet hook failed: %s", texHook.errorMessage.c_str());
        }
    }
    if (drawElements) {
        const auto drawHook = drawPatcher.installHook(reinterpret_cast<uintptr_t>(drawElements),
                                                      reinterpret_cast<uintptr_t>(&HookDrawElements));
        if (drawHook.success && drawHook.trampolineAddress != 0) {
            g_origDrawElements = reinterpret_cast<DrawElementsFn>(drawHook.trampolineAddress);
            drawHooked = true;
            WSH_LOGI("emu_glDrawElements hooked at %p", drawElements);
        } else {
            WSH_LOGE("DIAG emu_glDrawElements hook failed: %s", drawHook.errorMessage.c_str());
        }
    }
    g_hookInstalled = texHooked;
    WorldShaderRuntime::SetNativeDrawHookInstalled(texHooked);
    WSH_LOGI("WorldShaderHook result: texHooked=%d drawHooked=%d rwReady=%d",
             texHooked ? 1 : 0, drawHooked ? 1 : 0, g_rw.Ready() ? 1 : 0);
#else
    WSH_LOGI("DIAG host build probes only (draw=%p tex=%p)", drawElements, texSet);
    WorldShaderRuntime::SetNativeDrawHookInstalled(false);
#endif
}

}  // namespace WorldRPG::Gta
