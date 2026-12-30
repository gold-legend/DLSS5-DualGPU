// ngx_loader.hpp - R400 OptiScaler-style nvngx load proxy.
#pragma once

#include <windows.h>

namespace mgpu
{
namespace ngx_loader
{

// Installs kernel32/kernelbase LoadLibrary*/GetModuleHandle* hooks that make
// nvngx.dll / _nvngx.dll / nvngx_dlss.dll loads resolve to this add-on's
// exported NVSDK_NGX_D3D12_* API. Idempotent. Safe to call from
// on_init_device (D3D12 only). MinHook must already be usable or is
// initialized here.
bool install(HMODULE self);

// Disables/removes only the loader hooks this module installed and clears the
// proxy provider/handle table. Does not uninitialize MinHook. Idempotent.
void uninstall();

bool active();

} // namespace ngx_loader
} // namespace mgpu