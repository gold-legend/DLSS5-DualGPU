// ---------------------------------------------------------------------------
// ngx_loader.cpp - R400. OptiScaler-style generic NGX load proxy.
//
// WHAT THIS IS. A game or Streamline resolves DLSS through
// LoadLibraryW("nvngx.dll" / "_nvngx.dll" / "nvngx_dlss.dll") and then
// GetProcAddress("NVSDK_NGX_D3D12_*"). Those loaders live in kernel32.dll and
// kernelbase.dll. We hook the loader exports at the kernel32/kernelbase export
// boundary (MinHook, rung 0), and when the requested module is one of the
// three NGX providers we:
//   1. load the real provider through the ORIGINAL loader (bypass flag),
//   2. register it with calibrator as provider 1 (system) or 2 (local dlss),
//   3. return THIS add-on's HMODULE.
// The game then resolves NVSDK_NGX_D3D12_* to the exports defined at the
// bottom of this file. Every export routes to the recorded real provider and
// re-enters calibrator's existing hook_create / hook_evaluate / hook_release,
// so captures, PreSR skip, MVEC/PreColor hooks and D2.0 fgmap are unchanged.
//
// WHY NOT THE OLD ROUTE ALONE. calibrator's IAT swap + data scan can only
// patch a caller that resolves through GetProcAddress AFTER install, or a
// cached pointer the data scan happens to find. Returning our module at load
// time intercepts the resolution itself, independent of the caller - the
// same property that makes OptiScaler's NGX proxy work across titles.
//
// LIFECYCLE. Installed in on_init_device (D3D12 only) for each D3D12 device,
// uninstalled when the last D3D12 device is destroyed and as a DllMain DETACH
// fallback. MinHook is only initialized, never uninitialized; only our own
// targets are disabled/removed. The add-on's own LoadLibrary/GetModuleHandle
// calls are skipped by return-address self check so our DLSS-NR provider
// loader is not hijacked by our own proxy.
// ---------------------------------------------------------------------------

#include "calibrator.hpp"
#include "diag.hpp"

#include <d3d12.h>
#include <dxgi.h>
#include <intrin.h>

// Pinned NGX type/enum/parameter-name headers, WITHOUT nvsdk_ngx.h (whose
// prototypes would conflict with our raw-slot Init forwarding) and without
// NGX_CORE_BUILD (which would turn every declaration into dllexport).
#include "../ext/ngx/nvsdk_ngx_defs.h"
#include "../ext/ngx/nvsdk_ngx_params.h"

#include <MinHook.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

namespace mgpu
{
namespace ngx_loader
{
namespace
{

// ---- loader typedefs ----
typedef HMODULE(WINAPI *pf_LoadLibraryW)(LPCWSTR);
typedef HMODULE(WINAPI *pf_LoadLibraryA)(LPCSTR);
typedef HMODULE(WINAPI *pf_LoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
typedef HMODULE(WINAPI *pf_LoadLibraryExA)(LPCSTR, HANDLE, DWORD);
typedef HMODULE(WINAPI *pf_GetModuleHandleW)(LPCWSTR);
typedef HMODULE(WINAPI *pf_GetModuleHandleA)(LPCSTR);

// [0] = kernel32 export, [1] = kernelbase export. If both resolve to the same
// target only the first is hooked; the second slot is simply never entered.
pf_LoadLibraryW    g_orig_LLW[2]   = {nullptr, nullptr};
pf_LoadLibraryA    g_orig_LLA[2]   = {nullptr, nullptr};
pf_LoadLibraryExW  g_orig_LLExW[2] = {nullptr, nullptr};
pf_LoadLibraryExA  g_orig_LLExA[2] = {nullptr, nullptr};
pf_GetModuleHandleW g_orig_GMHW[2] = {nullptr, nullptr};
pf_GetModuleHandleA g_orig_GMHA[2] = {nullptr, nullptr};

HMODULE g_self = nullptr;
std::atomic<bool> g_active{false};
std::atomic<bool> g_hooks_installed{false};
std::mutex g_install_cs;
thread_local int tl_bypass = 0;

constexpr int MAX_HOOKS = 32;
struct hook_rec
{
    void *target;
    const char *name;
};
hook_rec g_hooks[MAX_HOOKS] = {};
int g_hook_count = 0;

struct bypass_guard
{
    bypass_guard() { ++tl_bypass; }
    ~bypass_guard() { --tl_bypass; }
};

void log_line(const char *s)
{
    mgpu::diag::info(s);
}

void to_ansi(const wchar_t *w, char *out, size_t cap)
{
    if (out == nullptr || cap == 0) return;
    out[0] = 0;
    if (w == nullptr) return;
    WideCharToMultiByte(CP_ACP, 0, w, -1, out, (int)cap, nullptr, nullptr);
    out[cap - 1] = 0;
}

void base_name_w(const wchar_t *path, wchar_t *out, size_t cap)
{
    if (out == nullptr || cap == 0) return;
    out[0] = 0;
    if (path == nullptr) return;
    const wchar_t *b = path;
    for (const wchar_t *p = path; *p != 0; ++p)
        if (*p == L'\\' || *p == L'/') b = p + 1;
    std::wcsncpy(out, b, cap - 1);
    out[cap - 1] = 0;
}

bool match_target_w(const wchar_t *name, int *provider)
{
    if (name == nullptr || name[0] == 0) return false;
    wchar_t b[128];
    base_name_w(name, b, sizeof b / sizeof b[0]);
    // Only the NGX core module names are proxied. nvngx_dlss.dll is the
    // title-local provider/model DLL that the real system _nvngx.dll itself
    // loads from the game's plugin directory: returning our add-on for that
    // load breaks the real provider's own initialization (game DLSS falls back
    // native, so CreateFeature/EvaluateFeature never arrive). OptiScaler also
    // serves nvngx_dlss.dll with the REAL module, not itself. The existing
    // calibrator scan/hook for the local provider stays in charge of it.
    if (_wcsicmp(b, L"nvngx.dll") == 0 || _wcsicmp(b, L"_nvngx.dll") == 0)
    {
        if (provider) *provider = 1;
        return true;
    }
    return false;
}

bool match_target_a(const char *name, int *provider)
{
    if (name == nullptr || name[0] == 0) return false;
    wchar_t w[512];
    if (MultiByteToWideChar(CP_ACP, 0, name, -1, w, 512) <= 0) return false;
    return match_target_w(w, provider);
}

bool is_local_dlss_name_w(const wchar_t *name)
{
    if (name == nullptr || name[0] == 0) return false;
    wchar_t b[128];
    base_name_w(name, b, sizeof b / sizeof b[0]);
    return _wcsicmp(b, L"nvngx_dlss.dll") == 0;
}

bool is_local_dlss_name_a(const char *name)
{
    if (name == nullptr || name[0] == 0) return false;
    wchar_t w[512];
    if (MultiByteToWideChar(CP_ACP, 0, name, -1, w, 512) <= 0) return false;
    return is_local_dlss_name_w(w);
}

void ensure_local_dlss_hooks(HMODULE dlss);

void caller_module_name(void *ret, char *out, size_t cap)
{
    out[0] = 0;
    if (ret == nullptr) return;
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)ret, &m) || m == nullptr)
        return;
    wchar_t path[MAX_PATH];
    if (GetModuleFileNameW(m, path, MAX_PATH) == 0) return;
    wchar_t b[128];
    base_name_w(path, b, sizeof b / sizeof b[0]);
    to_ansi(b, out, cap);
}

bool caller_is_self(void *ret)
{
    if (ret == nullptr || g_self == nullptr) return false;
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)ret, &m))
        return false;
    return m == g_self;
}

// Balances the module reference a successful LoadLibrary would have taken.
// We cannot pin this add-on (ReShade unloads/reloads it for probe devices),
// so each intercepted load bumps the refcount once; the caller's matching
// FreeLibrary decrements it.
void bump_self_ref()
{
    HMODULE h = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       (LPCWSTR)&g_self, &h);
}

void log_intercept(int prov, const wchar_t *name, void *caller_ret, HMODULE real)
{
    char n[260], c[128];
    to_ansi(name, n, sizeof n);
    caller_module_name(caller_ret, c, sizeof c);
    char line[700];
    std::snprintf(line, sizeof line,
        "[MGPU][R400] NGX PROXY intercept '%s' caller=%s provider=%d real=%p "
        "-> returning self=%p (NVSDK_NGX_D3D12_* exports).",
        n, c[0] ? c : "?", prov, (void *)real, (void *)g_self);
    log_line(line);
}

HMODULE finish_intercept(int prov, const wchar_t *name, HMODULE real, void *caller_ret)
{
    if (real != nullptr && real != g_self)
    {
        mgpu::calibrator::proxy_register_provider(prov, real);
        mgpu::calibrator::proxy_note_load_provider(prov);
        bump_self_ref();
        log_intercept(prov, name, caller_ret, real);
        SetLastError(ERROR_SUCCESS);
        return g_self;
    }
    if (real == nullptr)
    {
        // Real provider missing: preserve the original loader's failure and
        // do NOT hand back our module; a title with no NGX must see the same
        // failure it would see without the proxy.
        char n[260];
        to_ansi(name, n, sizeof n);
        char line[520];
        std::snprintf(line, sizeof line,
            "[MGPU][R400] NGX PROXY intercept '%s' FAILED to load real provider; forwarding NULL.",
            n);
        log_line(line);
        return nullptr;
    }
    return real;
}

// ---- detours: LoadLibrary* ----
HMODULE load_ex_w_impl(LPCWSTR name, HANDLE file, DWORD flags,
                       pf_LoadLibraryExW orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_w(name, &prov))
    {
        HMODULE real = nullptr;
        {
            bypass_guard bg;
            real = orig(name, file, flags);
        }
        return finish_intercept(prov, name, real, caller_ret);
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name, file, flags) : nullptr;
    if (is_local_dlss_name_w(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

HMODULE load_ex_a_impl(LPCSTR name, HANDLE file, DWORD flags,
                       pf_LoadLibraryExA orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_a(name, &prov))
    {
        HMODULE real = nullptr;
        {
            bypass_guard bg;
            real = orig(name, file, flags);
        }
        wchar_t w[512];
        if (MultiByteToWideChar(CP_ACP, 0, name, -1, w, 512) <= 0) w[0] = 0;
        return finish_intercept(prov, w, real, caller_ret);
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name, file, flags) : nullptr;
    if (is_local_dlss_name_a(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

HMODULE load_w_impl(LPCWSTR name, pf_LoadLibraryW orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_w(name, &prov))
    {
        HMODULE real = nullptr;
        {
            bypass_guard bg;
            real = orig(name);
        }
        return finish_intercept(prov, name, real, caller_ret);
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name) : nullptr;
    if (is_local_dlss_name_w(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

HMODULE load_a_impl(LPCSTR name, pf_LoadLibraryA orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_a(name, &prov))
    {
        HMODULE real = nullptr;
        {
            bypass_guard bg;
            real = orig(name);
        }
        wchar_t w[512];
        if (MultiByteToWideChar(CP_ACP, 0, name, -1, w, 512) <= 0) w[0] = 0;
        return finish_intercept(prov, w, real, caller_ret);
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name) : nullptr;
    if (is_local_dlss_name_a(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

// ---- detours: GetModuleHandle* ----
// Only answer with our module when the real provider is already registered,
// so a title that uses GetModuleHandle to probe presence still sees NULL when
// no NGX exists. Once our provider is live, this catches the
// LoadLibrary -> GetModuleHandleW("nvngx.dll") -> GetProcAddress pattern too.
HMODULE get_module_handle_w_impl(LPCWSTR name, pf_GetModuleHandleW orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && g_self != nullptr &&
        !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_w(name, &prov))
    {
        int pout = 0;
        if (mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_Init", caller_ret,
                                                 &pout, prov) != nullptr)
        {
            static std::atomic<unsigned> seen{0};
            if (seen.fetch_add(1, std::memory_order_relaxed) == 0)
            {
                char n[260], c[128];
                to_ansi(name, n, sizeof n);
                caller_module_name(caller_ret, c, sizeof c);
                char line[520];
                std::snprintf(line, sizeof line,
                    "[MGPU][R400] NGX PROXY GetModuleHandle('%s') caller=%s provider=%d -> self=%p.",
                    n, c[0] ? c : "?", prov, (void *)g_self);
                log_line(line);
            }
            return g_self;
        }
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name) : nullptr;
    if (is_local_dlss_name_w(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

HMODULE get_module_handle_a_impl(LPCSTR name, pf_GetModuleHandleA orig, void *caller_ret)
{
    int prov = 0;
    if (orig != nullptr && tl_bypass == 0 && g_self != nullptr &&
        !caller_is_self(caller_ret) &&
        !mgpu::calibrator::proxy_caller_is_provider(caller_ret) &&
        match_target_a(name, &prov))
    {
        int pout = 0;
        if (mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_Init", caller_ret,
                                                 &pout, prov) != nullptr)
            return g_self;
    }
    bypass_guard bg;
    HMODULE r = orig != nullptr ? orig(name) : nullptr;
    if (is_local_dlss_name_a(name) && r != nullptr) ensure_local_dlss_hooks(r);
    return r;
}

template <int I>
HMODULE WINAPI det_LLW(LPCWSTR name)
{
    return load_w_impl(name, g_orig_LLW[I], _ReturnAddress());
}

template <int I>
HMODULE WINAPI det_LLA(LPCSTR name)
{
    return load_a_impl(name, g_orig_LLA[I], _ReturnAddress());
}

template <int I>
HMODULE WINAPI det_LLExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    return load_ex_w_impl(name, file, flags, g_orig_LLExW[I], _ReturnAddress());
}

template <int I>
HMODULE WINAPI det_LLExA(LPCSTR name, HANDLE file, DWORD flags)
{
    return load_ex_a_impl(name, file, flags, g_orig_LLExA[I], _ReturnAddress());
}

template <int I>
HMODULE WINAPI det_GMHW(LPCWSTR name)
{
    return get_module_handle_w_impl(name, g_orig_GMHW[I], _ReturnAddress());
}

template <int I>
HMODULE WINAPI det_GMHA(LPCSTR name)
{
    return get_module_handle_a_impl(name, g_orig_GMHA[I], _ReturnAddress());
}

bool hook_api(HMODULE mod, const char *name, void *detour, void **orig)
{
    if (mod == nullptr) return false;
    void *target = (void *)GetProcAddress(mod, name);
    if (target == nullptr) return false;

    for (int i = 0; i < g_hook_count; ++i)
        if (g_hooks[i].target == target)
            return true;   // same address already hooked (kernel32/kernelbase alias)

    MH_STATUS st = MH_CreateHook(target, detour, orig);
    if (st != MH_OK)
    {
        char line[320];
        std::snprintf(line, sizeof line,
            "[MGPU][R400] NGX PROXY hook %s FAILED MH_CreateHook status=%d target=%p",
            name, (int)st, target);
        log_line(line);
        return false;
    }
    st = MH_EnableHook(target);
    if (st != MH_OK)
    {
        MH_RemoveHook(target);
        *orig = nullptr;
        char line[320];
        std::snprintf(line, sizeof line,
            "[MGPU][R400] NGX PROXY hook %s FAILED MH_EnableHook status=%d target=%p",
            name, (int)st, target);
        log_line(line);
        return false;
    }
    if (g_hook_count < MAX_HOOKS)
    {
        g_hooks[g_hook_count].target = target;
        g_hooks[g_hook_count].name = name;
        ++g_hook_count;
    }
    return true;
}

// ---- R401: hook title-local nvngx_dlss.dll exports ----
// The game ships and loads Engine\Plugins\Runtime\Nvidia\DLSS\...\nvngx_dlss.dll
// itself. It is resident before ReShade arms its proxy, so LoadLibrary* sees
// nothing and the calibrator's import/data scans find no pointer. Patch the
// module's D3D12 Create/Evaluate/Release entry bodies with MinHook and route
// them through the same calibrator hooks as the system provider.
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_local_create)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature,
                                                      NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_local_evaluate)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                        const NVSDK_NGX_Parameter *, void *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_local_release)(NVSDK_NGX_Handle *);
pf_local_create   g_orig_dlss_create = nullptr;
pf_local_evaluate g_orig_dlss_evaluate = nullptr;
pf_local_release  g_orig_dlss_release = nullptr;
std::atomic<bool> g_local_dlss_hooked{false};
std::mutex g_local_dlss_cs;

NVSDK_NGX_Result NVSDK_CONV det_local_dlss_create(ID3D12GraphicsCommandList *cl, NVSDK_NGX_Feature id,
                                                  NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **out)
{
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1, std::memory_order_relaxed) == 0)
        log_line("[MGPU][R401] LOCAL nvngx_dlss.dll CreateFeature hit - routing through calibrator hooks.");
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_create_dlss_d3d12(cl, (int)id, p, (void **)out, _ReturnAddress());
}

NVSDK_NGX_Result NVSDK_CONV det_local_dlss_evaluate(ID3D12GraphicsCommandList *cl, const NVSDK_NGX_Handle *h,
                                                    const NVSDK_NGX_Parameter *p, void *cb)
{
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_evaluate_d3d12(cl, h, p, cb, _ReturnAddress());
}

NVSDK_NGX_Result NVSDK_CONV det_local_dlss_release(NVSDK_NGX_Handle *h)
{
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_release_d3d12(h, _ReturnAddress());
}

void ensure_local_dlss_hooks(HMODULE dlss)
{
    // R407 (Silver Palace): local nvngx_dlss.dll detours belong to the PBZ
    // R406 local-NR experiment; Silver Palace crashes in its own startup when
    // they are installed. Keep this as a no-op for the Silver deployment.
    (void)dlss;
    return;
    // R406: re-enabled. The title ships Engine\Plugins\Runtime\Nvidia\DLSS\...
    // nvngx_dlss.dll and it is resident before the proxy arms, so LoadLibrary*
    // never sees it. Without these hooks the calibrator reports creates=0 and
    // PreSR=1 never receives the game's DLSS colour contract. The earlier
    // "black screen" was the title's unlit start screen (it needs a key),
    // not this hook; R403's vtable probe stays disabled.
    if (dlss == nullptr || dlss == g_self) return;
    std::lock_guard<std::mutex> lk(g_local_dlss_cs);
    if (g_local_dlss_hooked.load(std::memory_order_acquire)) return;
    void *cr = (void *)GetProcAddress(dlss, "NVSDK_NGX_D3D12_CreateFeature");
    void *ev = (void *)GetProcAddress(dlss, "NVSDK_NGX_D3D12_EvaluateFeature");
    void *rl = (void *)GetProcAddress(dlss, "NVSDK_NGX_D3D12_ReleaseFeature");
    if (cr == nullptr || ev == nullptr || rl == nullptr)
    {
        log_line("[MGPU][R401] LOCAL nvngx_dlss.dll found but Create/Evaluate/Release export missing.");
        return;
    }
    MH_STATUS s1 = MH_CreateHook(cr, (void *)&det_local_dlss_create, (void **)&g_orig_dlss_create);
    MH_STATUS s2 = MH_CreateHook(ev, (void *)&det_local_dlss_evaluate, (void **)&g_orig_dlss_evaluate);
    MH_STATUS s3 = MH_CreateHook(rl, (void *)&det_local_dlss_release, (void **)&g_orig_dlss_release);
    if (s1 != MH_OK || s2 != MH_OK || s3 != MH_OK)
    {
        char line[320];
        std::snprintf(line, sizeof line,
            "[MGPU][R401] LOCAL nvngx_dlss.dll MH_CreateHook FAILED: create=%d eval=%d release=%d", (int)s1, (int)s2, (int)s3);
        log_line(line);
        if (s1 == MH_OK) MH_RemoveHook(cr);
        if (s2 == MH_OK) MH_RemoveHook(ev);
        if (s3 == MH_OK) MH_RemoveHook(rl);
        return;
    }
    mgpu::calibrator::proxy_set_dlss_provider_reals((void *)g_orig_dlss_create, (void *)g_orig_dlss_evaluate, (void *)g_orig_dlss_release);
    MH_STATUS e1 = MH_EnableHook(cr), e2 = MH_EnableHook(ev), e3 = MH_EnableHook(rl);
    if (e1 != MH_OK || e2 != MH_OK || e3 != MH_OK)
    {
        char line[320];
        std::snprintf(line, sizeof line,
            "[MGPU][R401] LOCAL nvngx_dlss.dll MH_EnableHook FAILED: create=%d eval=%d release=%d", (int)e1, (int)e2, (int)e3);
        log_line(line);
        return;
    }
    if (g_hook_count + 3 <= MAX_HOOKS)
    {
        g_hooks[g_hook_count].target = cr; g_hooks[g_hook_count].name = "local_dlss_create"; ++g_hook_count;
        g_hooks[g_hook_count].target = ev; g_hooks[g_hook_count].name = "local_dlss_evaluate"; ++g_hook_count;
        g_hooks[g_hook_count].target = rl; g_hooks[g_hook_count].name = "local_dlss_release"; ++g_hook_count;
    }
    g_local_dlss_hooked.store(true, std::memory_order_release);
    char line[360];
    std::snprintf(line, sizeof line,
        "[MGPU][R401] LOCAL nvngx_dlss.dll hooks LIVE: module=%p create=%p eval=%p release=%p", (void *)dlss, cr, ev, rl);
    log_line(line);
}

HMODULE load_system_provider_eager()
{
    wchar_t sysdir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return nullptr;
    const wchar_t *names[2] = {L"_nvngx.dll", L"nvngx.dll"};
    for (int i = 0; i < 2; ++i)
    {
        wchar_t path[MAX_PATH * 2];
        _snwprintf(path, sizeof path / sizeof path[0] - 1, L"%s\\%s", sysdir, names[i]);
        path[(sizeof path / sizeof path[0]) - 1] = 0;
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) continue;
        HMODULE m = LoadLibraryExW(path, nullptr, 0);
        if (m != nullptr && m != g_self) return m;
    }
    return nullptr;
}

} // namespace

bool install(HMODULE self)
{
    std::lock_guard<std::mutex> lk(g_install_cs);
    g_self = self;
    if (g_hooks_installed.load(std::memory_order_acquire)) return true;

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED)
    {
        char line[240];
        std::snprintf(line, sizeof line,
            "[MGPU][R400] NGX PROXY OFF: MH_Initialize status=%d", (int)st);
        log_line(line);
        return false;
    }

    // Load the system NGX provider once through the original loader BEFORE
    // hooks are enabled. This both registers provider 1 for GetModuleHandle
    // interception and gives proxy imports a real target even if no NGX
    // LoadLibrary is ever seen after this point.
    HMODULE sysreal = load_system_provider_eager();
    if (sysreal != nullptr)
        mgpu::calibrator::proxy_register_provider(1, sysreal);

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE kb  = GetModuleHandleW(L"kernelbase.dll");

    int ok = 0, fail = 0;
    struct api_desc
    {
        HMODULE mod;
        const char *name;
        void *detour;
        void **orig;
    };
    const api_desc k32_apis[] = {
        {k32, "LoadLibraryW",   (void *)&det_LLW<0>,   (void **)&g_orig_LLW[0]},
        {k32, "LoadLibraryA",   (void *)&det_LLA<0>,   (void **)&g_orig_LLA[0]},
        {k32, "LoadLibraryExW", (void *)&det_LLExW<0>, (void **)&g_orig_LLExW[0]},
        {k32, "LoadLibraryExA", (void *)&det_LLExA<0>, (void **)&g_orig_LLExA[0]},
        {k32, "GetModuleHandleW", (void *)&det_GMHW<0>, (void **)&g_orig_GMHW[0]},
        {k32, "GetModuleHandleA", (void *)&det_GMHA<0>, (void **)&g_orig_GMHA[0]},
    };
    const api_desc kb_apis[] = {
        {kb, "LoadLibraryW",   (void *)&det_LLW<1>,   (void **)&g_orig_LLW[1]},
        {kb, "LoadLibraryA",   (void *)&det_LLA<1>,   (void **)&g_orig_LLA[1]},
        {kb, "LoadLibraryExW", (void *)&det_LLExW<1>, (void **)&g_orig_LLExW[1]},
        {kb, "LoadLibraryExA", (void *)&det_LLExA<1>, (void **)&g_orig_LLExA[1]},
        {kb, "GetModuleHandleW", (void *)&det_GMHW<1>, (void **)&g_orig_GMHW[1]},
        {kb, "GetModuleHandleA", (void *)&det_GMHA<1>, (void **)&g_orig_GMHA[1]},
    };
    for (const api_desc &a : k32_apis)
    {
        if (a.mod == nullptr) continue;
        if (hook_api(a.mod, a.name, a.detour, a.orig)) ++ok; else ++fail;
    }
    for (const api_desc &a : kb_apis)
    {
        if (a.mod == nullptr) continue;
        if (hook_api(a.mod, a.name, a.detour, a.orig)) ++ok; else ++fail;
    }

    ensure_local_dlss_hooks(GetModuleHandleW(L"nvngx_dlss.dll"));

    g_hooks_installed.store(true, std::memory_order_release);
    g_active.store(ok > 0, std::memory_order_release);

    char line[520];
    std::snprintf(line, sizeof line,
        "[MGPU][R400] NGX PROXY ACTIVE (OptiScaler-style): self=%p systemReal=%p "
        "targets_ok=%d fail=%d hooks=%d. LoadLibrary*/GetModuleHandle* for "
        "nvngx.dll/_nvngx.dll/nvngx_dlss.dll now resolve to this add-on; real "
        "providers are loaded through the bypassed original loader and routed "
        "through the existing calibrator hooks.",
        (void *)g_self, (void *)sysreal, ok, fail, g_hook_count);
    log_line(line);
    return ok > 0;
}

void uninstall()
{
    std::lock_guard<std::mutex> lk(g_install_cs);
    if (!g_hooks_installed.exchange(false, std::memory_order_acq_rel))
    {
        g_active.store(false, std::memory_order_release);
        return;
    }
    for (int i = g_hook_count - 1; i >= 0; --i)
    {
        MH_DisableHook(g_hooks[i].target);
        MH_RemoveHook(g_hooks[i].target);
    }
    g_hook_count = 0;
    for (int i = 0; i < 2; ++i)
    {
        g_orig_LLW[i] = nullptr; g_orig_LLA[i] = nullptr;
        g_orig_LLExW[i] = nullptr; g_orig_LLExA[i] = nullptr;
        g_orig_GMHW[i] = nullptr; g_orig_GMHA[i] = nullptr;
    }
    mgpu::calibrator::proxy_forget_providers();
    g_active.store(false, std::memory_order_release);
    log_line("[MGPU][R400] NGX PROXY OFF: loader hooks removed, provider table cleared.");
}

bool active()
{
    return g_active.load(std::memory_order_acquire);
}

void set_self_for_test(HMODULE self)
{
    if (g_self == nullptr) g_self = self;
}

} // namespace ngx_loader
} // namespace mgpu

// ===========================================================================
// Exported NGX API (D3D12). Names are exactly what nvngx.dll/_nvngx.dll and
// nvngx_dlss.dll export; the game/Streamline resolves them by name from the
// HMODULE our loader hook returned.
// ===========================================================================
#define MGPU_NGX_EXPORT extern "C" __declspec(dllexport)

namespace
{
bool export_caller_is_self(void *ret)
{
    if (ret == nullptr) return false;
    HMODULE self = nullptr, owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&export_caller_is_self, &self) || self == nullptr)
        return false;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)ret, &owner) || owner == nullptr)
        return false;
    return owner == self;
}

void *proxy_sym(void *caller, const char *name, int *out_prov)
{
    return mgpu::calibrator::proxy_real_symbol(name, caller, out_prov, 0);
}

void log_export_first(const char *symbol, int prov, void *real, void *caller,
                      std::atomic<unsigned> &seen)
{
    if (seen.fetch_add(1, std::memory_order_relaxed) != 0) return;
    char c[128];
    c[0] = 0;
    if (caller != nullptr)
    {
        HMODULE m = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)caller, &m) && m != nullptr)
        {
            wchar_t path[MAX_PATH];
            if (GetModuleFileNameW(m, path, MAX_PATH) != 0)
            {
                const wchar_t *b = wcsrchr(path, L'\\');
                b = b ? b + 1 : path;
                WideCharToMultiByte(CP_ACP, 0, b, -1, c, (int)sizeof c, nullptr, nullptr);
                c[sizeof c - 1] = 0;
            }
        }
    }
    char line[520];
    std::snprintf(line, sizeof line,
        "[MGPU][R400] NGX PROXY export %s -> provider=%d real=%p caller=%s",
        symbol, prov, real, c[0] ? c : "?");
    mgpu::diag::info(line);
}

// R402: first-call logging hides the game's later NGX sequence once another
// module (NVIDIA overlay 1B0_E658703.dll) has already touched the same export.
// Log every call from a non-overlay/non-self caller (capped per symbol) with
// its return value, so a rejected Init/GetCapabilityParameters can be seen.
void log_export_call(const char *symbol, int prov, void *real, void *caller,
                     long long result, std::atomic<unsigned> &seen)
{
    char c[128];
    c[0] = 0;
    if (caller != nullptr)
    {
        HMODULE m = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)caller, &m) && m != nullptr)
        {
            wchar_t path[MAX_PATH];
            if (GetModuleFileNameW(m, path, MAX_PATH) != 0)
            {
                const wchar_t *b = wcsrchr(path, L'\\');
                b = b ? b + 1 : path;
                WideCharToMultiByte(CP_ACP, 0, b, -1, c, (int)sizeof c, nullptr, nullptr);
                c[sizeof c - 1] = 0;
            }
        }
    }
    if (_stricmp(c, "1B0_E658703.dll") == 0 || _stricmp(c, "nvngx.dll_mgpu_bridge.addon64") == 0) return;
    if (seen.fetch_add(1, std::memory_order_relaxed) >= 12) return;
    char line[520];
    std::snprintf(line, sizeof line,
        "[MGPU][R402] NGX PROXY call %s -> provider=%d real=%p caller=%s ret=0x%llX",
        symbol, prov, real, c[0] ? c : "?", (unsigned long long)result);
    mgpu::diag::info(line);
}

// R403: NGX capability parameters are read through the NVSDK_NGX_Parameter
// vtable, not exported functions. Clone the vtable and wrap all eight Get
// overloads so we can see exactly which capability key the game rejects.
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_param_get)(void *self, const char *name, void *out);
void *g_param_orig[17] = {};
void *g_param_vt[17] = {};
std::atomic<bool> g_param_patched{false};
std::atomic<unsigned> g_param_logs{0};

NVSDK_NGX_Result NVSDK_CONV param_probe_get(void *self, const char *name, void *out, int slot)
{
    pf_param_get orig = (pf_param_get)g_param_orig[slot];
    const NVSDK_NGX_Result r = orig ? orig(self, name, out) : NVSDK_NGX_Result_Fail;
    if (g_param_logs.fetch_add(1) < 120)
    {
        unsigned long long raw = 0;
        if (out) std::memcpy(&raw, out, sizeof raw < sizeof(void *) ? sizeof raw : sizeof(void *));
        char line[420];
        std::snprintf(line, sizeof line,
            "[MGPU][R403] NGX CAP GET slot=%d %s ret=0x%X raw=0x%llX",
            slot, name ? name : "?", (unsigned)r, raw);
        mgpu::diag::info(line);
    }
    return r;
}
NVSDK_NGX_Result NVSDK_CONV param_get8(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 8); }
NVSDK_NGX_Result NVSDK_CONV param_get9(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 9); }
NVSDK_NGX_Result NVSDK_CONV param_get10(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 10); }
NVSDK_NGX_Result NVSDK_CONV param_get11(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 11); }
NVSDK_NGX_Result NVSDK_CONV param_get12(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 12); }
NVSDK_NGX_Result NVSDK_CONV param_get13(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 13); }
NVSDK_NGX_Result NVSDK_CONV param_get14(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 14); }
NVSDK_NGX_Result NVSDK_CONV param_get15(void *s, const char *n, void *o) { return param_probe_get(s, n, o, 15); }

void install_param_probe(void *param)
{
    if (param == nullptr) return;
    void **vt = *(void ***)param;
    if (vt == nullptr || vt == g_param_vt) return;
    std::memcpy(g_param_orig, vt, 17 * sizeof(void *));
    std::memcpy(g_param_vt, vt, 17 * sizeof(void *));
    g_param_vt[8] = (void *)&param_get8;
    g_param_vt[9] = (void *)&param_get9;
    g_param_vt[10] = (void *)&param_get10;
    g_param_vt[11] = (void *)&param_get11;
    g_param_vt[12] = (void *)&param_get12;
    g_param_vt[13] = (void *)&param_get13;
    g_param_vt[14] = (void *)&param_get14;
    g_param_vt[15] = (void *)&param_get15;
    *(void ***)param = g_param_vt;
    g_param_patched.store(true, std::memory_order_relaxed);
    char line[200];
    std::snprintf(line, sizeof line, "[MGPU][R403] NGX CAP vtable patched param=%p vt=%p", param, (void *)vt);
    mgpu::diag::info(line);
}

typedef NVSDK_NGX_Result(NVSDK_CONV *pf_create)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature,
                                                NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_evaluate)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                  const NVSDK_NGX_Parameter *, void *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_release)(NVSDK_NGX_Handle *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_out_params)(NVSDK_NGX_Parameter **);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_one_param)(NVSDK_NGX_Parameter *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_scratch)(NVSDK_NGX_Feature, const NVSDK_NGX_Parameter *, size_t *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_reqs)(IDXGIAdapter *, const NVSDK_NGX_FeatureDiscoveryInfo *,
                                              NVSDK_NGX_FeatureRequirement *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_shutdown0)();
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_shutdown1)(ID3D12Device *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_any4)(void *, void *, void *, void *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_any5)(void *, void *, void *, void *, void *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_any7)(void *, void *, void *, void *, void *, void *, void *);
} // namespace

// ---- Create / Evaluate / Release: route through calibrator hooks ----
MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_CreateFeature(
    ID3D12GraphicsCommandList *InCmdList, NVSDK_NGX_Feature InFeatureID,
    NVSDK_NGX_Parameter *InParameters, NVSDK_NGX_Handle **OutHandle)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    (void)mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_CreateFeature", caller, &prov, 0);
    static std::atomic<unsigned> seen{0};
    log_export_first("CreateFeature", prov, nullptr, caller, seen);
    // R401: our own add-on calling this export must go straight to the real
    // provider; re-entering proxy_create_d3d12 -> hook_create -> proxy export
    // would recurse until stack overflow.
    if (export_caller_is_self(caller))
    {
        void *raw = mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_CreateFeature", caller, &prov, 1);
        if (raw != nullptr)
            return ((pf_create)raw)(InCmdList, InFeatureID, InParameters, OutHandle);
    }
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_create_d3d12(
        InCmdList, (int)InFeatureID, InParameters, (void **)OutHandle, caller);
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature(
    ID3D12GraphicsCommandList *InCmdList, const NVSDK_NGX_Handle *InFeatureHandle,
    const NVSDK_NGX_Parameter *InParameters, void *InCallback)
{
    void *caller = _ReturnAddress();
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1, std::memory_order_relaxed) == 0)
    {
        int prov = 0;
        (void)mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_EvaluateFeature", caller, &prov, 0);
        log_export_first("EvaluateFeature", prov, nullptr, caller, seen);
    }
    if (export_caller_is_self(caller))
    {
        int prov = 0;
        void *raw = mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_EvaluateFeature", caller, &prov, 1);
        if (raw != nullptr)
        {
            typedef NVSDK_NGX_Result(NVSDK_CONV *fn_eval)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                          const NVSDK_NGX_Parameter *, void *);
            return ((fn_eval)raw)(InCmdList, InFeatureHandle, InParameters, InCallback);
        }
    }
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_evaluate_d3d12(
        InCmdList, InFeatureHandle, InParameters, InCallback, caller);
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature_C(
    ID3D12GraphicsCommandList *InCmdList, const NVSDK_NGX_Handle *InFeatureHandle,
    const NVSDK_NGX_Parameter *InParameters, void *InCallback)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    void *real = mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_EvaluateFeature_C", caller, &prov, 0);
    if (real == nullptr)
        return NVSDK_NGX_Result_Fail;
    typedef NVSDK_NGX_Result(NVSDK_CONV *fn)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                             const NVSDK_NGX_Parameter *, void *);
    return ((fn)real)(InCmdList, InFeatureHandle, InParameters, InCallback);
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_ReleaseFeature(
    NVSDK_NGX_Handle *InHandle)
{
    void *caller = _ReturnAddress();
    if (export_caller_is_self(caller))
    {
        int prov = 0;
        void *raw = mgpu::calibrator::proxy_real_symbol("NVSDK_NGX_D3D12_ReleaseFeature", caller, &prov, 1);
        if (raw != nullptr)
            return ((pf_release)raw)(InHandle);
    }
    return (NVSDK_NGX_Result)mgpu::calibrator::proxy_release_d3d12(InHandle, caller);
}

// ---- Init / Shutdown: raw-slot forwarding preserves every caller ABI ----
MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init(
    void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_any7 real = (pf_any7)proxy_sym(caller, "NVSDK_NGX_D3D12_Init", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("Init", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    const NVSDK_NGX_Result r = real(a1, a2, a3, a4, a5, a6, a7);
    static std::atomic<unsigned> dbg{0};
    log_export_call("Init", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_Ext(
    void *a1, void *a2, void *a3, void *a4, void *a5)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_any5 real = (pf_any5)proxy_sym(caller, "NVSDK_NGX_D3D12_Init_Ext", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("Init_Ext", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    const NVSDK_NGX_Result r = real(a1, a2, a3, a4, a5);
    static std::atomic<unsigned> dbg{0};
    log_export_call("Init_Ext", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_ProjectID(
    void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_any7 real = (pf_any7)proxy_sym(caller, "NVSDK_NGX_D3D12_Init_ProjectID", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("Init_ProjectID", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    const NVSDK_NGX_Result r = real(a1, a2, a3, a4, a5, a6, a7);
    static std::atomic<unsigned> dbg{0};
    log_export_call("Init_ProjectID", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_with_ProjectID(
    void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7)
{
    void *caller = _ReturnAddress();

    int prov = 0;
    pf_any7 real = (pf_any7)proxy_sym(caller, "NVSDK_NGX_D3D12_Init_with_ProjectID", &prov);
    if (real == nullptr)
    {
        real = (pf_any7)proxy_sym(caller, "NVSDK_NGX_D3D12_Init_ProjectID", &prov);
        // proxy_sym with auto selection may pick a different provider after
        // the first miss; re-resolve explicitly on the provider we saw.
    }
    static std::atomic<unsigned> seen{0};
    log_export_first("Init_with_ProjectID", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    const NVSDK_NGX_Result r = real(a1, a2, a3, a4, a5, a6, a7);
    static std::atomic<unsigned> dbg{0};
    log_export_call("Init_with_ProjectID", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown(void)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_shutdown0 zero = (pf_shutdown0)proxy_sym(caller, "NVSDK_NGX_D3D12_Shutdown", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("Shutdown", prov, (void *)zero, caller, seen);
    if (zero != nullptr)
        return zero();
    pf_shutdown1 s1 = (pf_shutdown1)proxy_sym(caller, "NVSDK_NGX_D3D12_Shutdown1", &prov);
    if (s1 != nullptr) return s1(nullptr);
    return NVSDK_NGX_Result_Fail;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown1(ID3D12Device *InDevice)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_shutdown1 real = (pf_shutdown1)proxy_sym(caller, "NVSDK_NGX_D3D12_Shutdown1", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("Shutdown1", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    return real(InDevice);
}

// ---- parameter helpers ----
MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_AllocateParameters(
    NVSDK_NGX_Parameter **OutParameters)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_out_params real = (pf_out_params)proxy_sym(caller, "NVSDK_NGX_D3D12_AllocateParameters", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("AllocateParameters", prov, (void *)real, caller, seen);
    if (real == nullptr) { if (OutParameters) *OutParameters = nullptr; return NVSDK_NGX_Result_Fail; }
    const NVSDK_NGX_Result r = real(OutParameters);
    static std::atomic<unsigned> dbg{0};
    log_export_call("AllocateParameters", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetParameters(
    NVSDK_NGX_Parameter **OutParameters)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_out_params real = (pf_out_params)proxy_sym(caller, "NVSDK_NGX_D3D12_GetParameters", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("GetParameters", prov, (void *)real, caller, seen);
    if (real == nullptr) { if (OutParameters) *OutParameters = nullptr; return NVSDK_NGX_Result_Fail; }
    return real(OutParameters);
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetCapabilityParameters(
    NVSDK_NGX_Parameter **OutParameters)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_out_params real = (pf_out_params)proxy_sym(caller, "NVSDK_NGX_D3D12_GetCapabilityParameters", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("GetCapabilityParameters", prov, (void *)real, caller, seen);
    if (real == nullptr) { if (OutParameters) *OutParameters = nullptr; return NVSDK_NGX_Result_Fail; }
    const NVSDK_NGX_Result r = real(OutParameters);
    static std::atomic<unsigned> dbg{0};
    log_export_call("GetCapabilityParameters", prov, (void *)real, caller, (long long)r, dbg);
    // R404: probe disabled. It patched the real provider's capability vtable
    // before the title read the values; keep the production path clean.
    // install_param_probe((void *)*OutParameters);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_DestroyParameters(
    NVSDK_NGX_Parameter *InParameters)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_one_param real = (pf_one_param)proxy_sym(caller, "NVSDK_NGX_D3D12_DestroyParameters", &prov);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    return real(InParameters);
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetScratchBufferSize(
    NVSDK_NGX_Feature InFeatureId, const NVSDK_NGX_Parameter *InParameters,
    size_t *OutSizeInBytes)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_scratch real = (pf_scratch)proxy_sym(caller, "NVSDK_NGX_D3D12_GetScratchBufferSize", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("GetScratchBufferSize", prov, (void *)real, caller, seen);
    if (real == nullptr) { if (OutSizeInBytes) *OutSizeInBytes = 0; return NVSDK_NGX_Result_Fail; }
    const NVSDK_NGX_Result r = real(InFeatureId, InParameters, OutSizeInBytes);
    static std::atomic<unsigned> dbg{0};
    log_export_call("GetScratchBufferSize", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetFeatureRequirements(
    IDXGIAdapter *Adapter, const NVSDK_NGX_FeatureDiscoveryInfo *FeatureDiscoveryInfo,
    NVSDK_NGX_FeatureRequirement *OutSupported)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_reqs real = (pf_reqs)proxy_sym(caller, "NVSDK_NGX_D3D12_GetFeatureRequirements", &prov);
    static std::atomic<unsigned> seen{0};
    log_export_first("GetFeatureRequirements", prov, (void *)real, caller, seen);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    const NVSDK_NGX_Result r = real(Adapter, FeatureDiscoveryInfo, OutSupported);
    static std::atomic<unsigned> dbg{0};
    log_export_call("GetFeatureRequirements", prov, (void *)real, caller, (long long)r, dbg);
    return r;
}

MGPU_NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetDeviceCapabilityParameters(
    void *a1, void *a2, void *a3, void *a4)
{
    void *caller = _ReturnAddress();
    int prov = 0;
    pf_any4 real = (pf_any4)proxy_sym(caller, "NVSDK_NGX_D3D12_GetDeviceCapabilityParameters", &prov);
    if (real == nullptr) return NVSDK_NGX_Result_Fail;
    return real(a1, a2, a3, a4);
}