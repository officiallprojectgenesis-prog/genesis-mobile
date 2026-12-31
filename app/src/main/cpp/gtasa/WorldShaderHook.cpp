#include "WorldShaderHook.h"

#include "../hook/MemoryPatcher.h"
#include "../shared/WorldShaderMatches.h"
#include "../shared/WorldShaderRuntime.h"

#include <android/log.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <string>

#define WSH_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WorldRPG_WorldShader", __VA_ARGS__)
#define WSH_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WorldRPG_WorldShader", __VA_ARGS__)

namespace WorldRPG::Gta {
namespace {

// RwTexture name is a 32-byte C string at +0x20 (EngineModelLoader.cpp / RwTextureSetName).
constexpr size_t kRwTextureNameOff = 0x20;
constexpr size_t kRwTextureNameLen = 32;

using TextureSetFn = void (*)(void* texture);
using DrawElementsFn = void (*)(unsigned mode, int count, unsigned type, const void* indices);

TextureSetFn g_origTextureSet = nullptr;
DrawElementsFn g_origDrawElements = nullptr;
std::atomic<void*> g_currentTexture{nullptr};
bool g_hookInstalled = false;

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

void HookTextureSet(void* texture) {
    g_currentTexture.store(texture, std::memory_order_relaxed);
    if (texture) {
        static std::atomic<int> g_loggedTextures{0};
        if (g_loggedTextures.fetch_add(1, std::memory_order_relaxed) < 5) {
            const std::string texName = TextureName(texture);
            WSH_LOGI("HookTextureSet seen tex='%s'", texName.c_str());
        }
    }
    if (g_origTextureSet) g_origTextureSet(texture);
}

void HookDrawElements(unsigned mode, int count, unsigned type, const void* indices) {
    auto emit = [&]() {
        if (g_origDrawElements) g_origDrawElements(mode, count, type, indices);
    };
    if (!g_origDrawElements) return;
    if (!WorldShaders::Active()) {
        emit();
        return;
    }
    const std::string name = TextureName(g_currentTexture.load(std::memory_order_relaxed));
    // entityId 0 = all-entities matches first; fall back to per-entity matches (e.g. vehicle license plates)
    // because the raw GLES draw hook does not carry an ElementID yet.
    WorldShaders::Layers layers = WorldShaders::Resolve(name, 0, WorldShaders::kAll);
    if (layers.base == 0 && layers.layers.empty()) {
        layers = WorldShaders::ResolveAnyEntity(name, WorldShaders::kAll);
    }
    if (layers.base == 0 && layers.layers.empty()) {
        if (!name.empty()) WorldShaderRuntime::RecordVisibleTexture(name);
        emit();
        return;
    }
    static std::atomic<int> g_loggedMatches{0};
    if (g_loggedMatches.fetch_add(1, std::memory_order_relaxed) < 8) {
        WSH_LOGI("Matched shader for tex='%s' base=%u layers=%zu", name.c_str(), layers.base, layers.layers.size());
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

    void* drawElements = dlsym(gtasaHandle, "_Z17emu_glDrawElementsjijPKv");
    if (!drawElements) drawElements = dlsym(gtasaHandle, "emu_glDrawElements");
    void* texSet = dlsym(gtasaHandle, "_Z14emu_TextureSetP9RwTexture");
    if (!texSet) texSet = dlsym(gtasaHandle, "emu_TextureSet");
    if (!drawElements || !texSet) {
        WSH_LOGE("DIAG WorldShaderHook: missing symbols emu_glDrawElements=%p emu_TextureSet=%p",
                 drawElements, texSet);
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }

#if defined(__ANDROID__) && defined(__aarch64__)
    static Hook::MemoryPatcher drawPatcher;
    static Hook::MemoryPatcher texPatcher;
    const auto drawHook = drawPatcher.installHook(reinterpret_cast<uintptr_t>(drawElements),
                                                  reinterpret_cast<uintptr_t>(&HookDrawElements));
    if (!drawHook.success) {
        WSH_LOGE("DIAG WorldShaderHook: emu_glDrawElements hook failed: %s", drawHook.errorMessage.c_str());
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }
    const auto texHook = texPatcher.installHook(reinterpret_cast<uintptr_t>(texSet),
                                                reinterpret_cast<uintptr_t>(&HookTextureSet));
    if (!texHook.success) {
        WSH_LOGE("DIAG WorldShaderHook: emu_TextureSet hook failed: %s", texHook.errorMessage.c_str());
        WorldShaderRuntime::SetNativeDrawHookInstalled(false);
        return;
    }
    g_origDrawElements = reinterpret_cast<DrawElementsFn>(drawHook.trampolineAddress);
    g_origTextureSet = reinterpret_cast<TextureSetFn>(texHook.trampolineAddress);
    g_hookInstalled = true;
    WorldShaderRuntime::SetNativeDrawHookInstalled(true);
    WSH_LOGI("WorldShaderHook installed: emu_glDrawElements=%p emu_TextureSet=%p", drawElements, texSet);
#else
    WSH_LOGI("DIAG WorldShaderHook: host build probes only (draw=%p tex=%p)", drawElements, texSet);
    WorldShaderRuntime::SetNativeDrawHookInstalled(false);
#endif
}

}  // namespace WorldRPG::Gta
