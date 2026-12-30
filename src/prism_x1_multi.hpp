#pragma once

#include <windows.h>
#include <d3d12.h>

// PX1 low-resolution GuidedFit/Compose channel has been removed from this build.
// These inert compatibility stubs keep historical call sites compiling while
// guaranteeing that PX1 can never arm, allocate, dispatch or compose.
namespace mgpu::prism_x1m
{
constexpr unsigned kMaxPasses = 3;

inline bool arm(unsigned, ID3D12Device *, unsigned, unsigned,
                DXGI_FORMAT, unsigned, unsigned) { return false; }
inline bool active(unsigned) { return false; }
inline bool ab_enabled(unsigned) { return false; }

inline bool down(unsigned, ID3D12GraphicsCommandList *, unsigned,
                 ID3D12Resource *, ID3D12Resource *, unsigned, unsigned)
{
    return false;
}

inline bool compose(unsigned, ID3D12GraphicsCommandList *, unsigned,
                    ID3D12Resource *, ID3D12Resource *,
                    ID3D12Resource *, ID3D12Resource *, ID3D12Resource *,
                    unsigned, unsigned, ID3D12Resource *, bool)
{
    return false;
}

inline void set_intensity(unsigned, float) {}
inline float intensity(unsigned) { return 0.0f; }
inline void set_guard(unsigned, float) {}
inline float guard(unsigned) { return 0.0f; }
inline void reset_history(unsigned) {}
inline void release(unsigned) {}
inline void release_all() {}
}
