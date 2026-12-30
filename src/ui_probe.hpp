#pragma once

namespace reshade::api
{
    class device;
    class swapchain;
}

namespace mgpu::ui_probe
{
    // Observe-only D3D12 UI/draw probe. Off unless UIProbe=1 in mgpu.ini.
    // Registers bind/draw/present events for the game's swap chain and reports
    // which large render targets receive many small draws (the UI signature).
    // Capture UI-capable pipeline descriptors from DllMain, before the game
    // swapchain exists. UE5 creates some HUD/skill-bar PSOs before
    // init_swapchain, and pipelines missed by init_pipeline can never get an
    // R8G8B8A8 UI variant later.
    void register_early_pipeline_hooks();
    void init(reshade::api::device *device, reshade::api::swapchain *swapchain,
              unsigned screen_w, unsigned screen_h);
    void shutdown();
    bool on();
    // Native ID3D12Resource* for the private UI RT when UIRedirect is active,
    // or nullptr. The transport copies this texture into the shared ring.
    void *redirect_texture();
    // PreSR: render the private UI layer at the pre-SR R extent instead of the
    // 4K display extent. UI is upscaled by GPU1's SR with the scene, so it must
    // never be transported as a 4K texture.
    void set_redirect_extent(unsigned w, unsigned h);
    // Set from the PreSR luma probe: true once the DLSS scene colour has real
    // content (gameplay). While false (shader-compile / splash / loading
    // screens whose pre-DLSS colour is black) the first backbuffer draw is the
    // screen's full-screen backdrop art and must be redirected with the UI too,
    // otherwise it stays only on the game swapchain (visible in the taskbar
    // thumbnail) and the displayed composite shows text over black.
    void set_scene_live(bool live);
}