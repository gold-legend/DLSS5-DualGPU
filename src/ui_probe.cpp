// ui_probe.cpp - observe-only D3D12 draw/RT probe used to locate the game's
// UI pass on the path towards a cross-adapter UI layer. Enabled by UIProbe=1.
// It changes nothing on the game device: bind/draw callbacks only count and
// log; draw callbacks return false so ReShade forwards every call unchanged.

#include "ui_probe.hpp"
#include "diag.hpp"
#include "gpu1_context.hpp"   // ui_ini_read

#include <reshade.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace mgpu::ui_probe
{
namespace
{
    std::atomic<bool> g_on{false};
    std::atomic<bool> g_verbose{false};   // UIProbe=1: census reports; UIRedirect alone is quiet
    std::atomic<bool> g_capture_pipes{false}; // early PSO capture, armed from DllMain
    bool g_early_registered = false;
    std::atomic<unsigned long long> g_frame{0};
    std::atomic<bool> g_log_frames{false};
    std::atomic<unsigned long long> g_binds{0};
    std::atomic<unsigned long long> g_draws{0};
    std::atomic<bool> g_first_bind{false};
    std::atomic<bool> g_first_draw{false};
    std::mutex g_cs;

    unsigned g_w = 0, g_h = 0;
    reshade::api::device *g_dev = nullptr;
    void *g_chain = nullptr;
    bool g_registered = false;

    struct rt_stat
    {
        unsigned long long handle = 0;
        unsigned w = 0, h = 0, fmt = 0;
        unsigned long long binds = 0;
        unsigned long long draws = 0;
        unsigned long long tiny = 0;   // UI-like tiny draws (<= 24 vertices/indices)
        unsigned long long vertices = 0;
        unsigned long long indices = 0;
        unsigned long long last_frame = 0;
    };
    rt_stat g_rt[192];

    struct tl_epoch
    {
        unsigned long long handle = 0;
        unsigned w = 0, h = 0, fmt = 0;
        unsigned long long draws = 0, tiny = 0, vertices = 0, indices = 0;
        unsigned long long first_frame = 0;
    };
    thread_local tl_epoch tl_cur;
    thread_local unsigned long long tl_pipe = 0;
    thread_local reshade::api::rect tl_scissor{};
    thread_local reshade::api::viewport tl_viewport{};
    thread_local bool tl_has_viewport = false;
    thread_local bool tl_viewport_scaled = false;
    thread_local bool tl_ui_session = false;
    thread_local unsigned tl_bb_draws = 0;
    thread_local bool tl_in_api = false;
    // UIX2: a frame's UI can be submitted in several backbuffer bind sessions
    // (the HUD skill icons are one of them). The UI layer must be cleared once
    // per frame - when the scene composite draw is skipped - and every later
    // backbuffer draw in the frame is appended to the SAME UI layer.
    thread_local bool tl_clear_pending = true;
    thread_local unsigned tl_sessions_epoch = 0;
    // Shared per-frame UI clear epoch: HUD mesh and final-target UI draws may be
    // recorded on different threads / command lists. A thread-local epoch made
    // each thread clear the private UI RT once per frame, so the second thread
    // wiped the first one's HUD. Only one clear per presented frame globally.
    std::atomic<unsigned long long> g_ui_epoch{~0ull};
    // UI sessions: per-frame, not per-session. The scene composite is the FIRST
    // backbuffer draw of the frame; every later backbuffer draw - in ANY bind
    // session (the blood bottle and skill icons are drawn in their own sessions) -
    // is UI and goes to the private UI RT. The UI RT is cleared ONCE per frame on
    // the first UI draw, so later sessions append instead of erasing the earlier
    // HUD. (The old per-session skip+clear dropped each later session's first
    // draw - the icon itself - and wiped everything before it.)
    thread_local bool tl_scene_skipped = false;   // this frame's scene composite has been kept on the BB
    thread_local bool tl_frame_started = false;   // a backbuffer draw was already classified this frame
    thread_local unsigned long long tl_frame_id = ~0ull;   // g_frame this thread's state belongs to
    thread_local unsigned tl_scene_done = 0u;   // per-target first (scene) draw kept this frame
    std::atomic<bool> g_multi_said{false};
    std::atomic<unsigned long long> g_bb{0};
    // True while the pre-DLSS scene colour has content. Defaults true so the
    // first draw is kept on the game backbuffer (scene composite) until the
    // luma probe proves the scene is blank.
    std::atomic<bool> g_scene_live{true};
    // The real swapchain back buffers (3 with triple buffering). The game also
    // renders other 3840x2160 R10G10B10A2 off-screen targets (one fullscreen
    // vtx-3 pass each frame BEFORE the scene composite); those must never be
    // mistaken for the back buffer, must never be redirected and must never
    // consume the frame's first-draw slot - doing so sent the real scene
    // composite into the private UI RT and left the screen with no UI.
    std::atomic<unsigned long long> g_bbh[8];
    std::atomic<unsigned> g_bbn{0};
    // UIX3: some titles (Silver Palace under PreSR) render the final 4K scene+HUD
    // composite into an internal rotating 4K R10G10B10A2 target and COPY that to
    // the swapchain backbuffer, so the swapchain backbuffer itself receives zero
    // draws and redirecting only swapchain handles captures nothing (redir=0).
    // Learn those final targets from the last 4K fmt-24 draw of each frame; they
    // join the same "first draw is scene, later draws are UI" classification.
    std::atomic<unsigned long long> g_fin_h[8];
    std::atomic<unsigned> g_finn{0};
    // Per-frame 4K fmt24 draw tally: the final scene+HUD target receives the
    // scene composite plus the UI draws (>=2/frame); offscreen 4K targets that
    // share the same format receive one fullscreen draw/frame, so counting
    // draws distinguishes the real final target even when an offscreen pass is
    // recorded after it.
    std::atomic<unsigned long long> g_tally_h[16];
    std::atomic<unsigned> g_tally_n[16];
    std::atomic<unsigned> g_tally_u[16];   // UI-shaped draws that also use a partial scissor
    std::atomic<unsigned> g_tally_big[16]; // batched indexed UI draws (25..4096 indices, full scissor OK)
    // R362: a candidate final target must win in >=4 separate frames before it is
    // cached. A transient fade/post-process target seen in a single frame must
    // never be redirected afterwards (Silver Palace FINAL TARGET #4 hangs GPU 1).
    unsigned long long g_conf_h[16] = {};
    unsigned g_conf_n[16] = {};
    bool scissor_is_full();

    void note_4k_target(unsigned long long h, bool tally_ui, bool big_ui)
    {
        // R361: only UI-shaped draws count. 3D geometry passes can also land on
        // a 4K fmt24 target (Silver Palace 2026-12-27: two such targets with
        // ~1800-vertex draws, one draw per bind); tallying those let one of them
        // win a frame with 2 draws, get cached as "FINAL TARGET #4", and redirect
        // the game's 3D pass into the private UI RT -> device hung on GPU 1.
        //
        // PBZ (2026-12-28): its in-game HUD is drawn on 3 rotating 4K fmt24
        // targets as batched indexed draws (n=36/72/156/258/1194...) with a
        // FULL-screen scissor. The old ui_like<=24 + partial-scissor rule never
        // cached those targets, so only the tiny n=6 icon quads were redirected
        // and the rest of the HUD vanished. Indexed draws <=4096 (excluding the
        // fullscreen 3-index scene pass) are tallied as UI candidates; the
        // final-target gate still requires >=2 UI draws and at least one partial
        // scissor or batched (>24 index) draw, confirmed in 4 frames.
        if (!tally_ui) return;
        for (unsigned i = 0; i < 16u; ++i)
        {
            if (g_tally_h[i].load(std::memory_order_relaxed) == h)
            {
                g_tally_n[i].fetch_add(1u, std::memory_order_relaxed);
                if (!scissor_is_full())
                    g_tally_u[i].fetch_add(1u, std::memory_order_relaxed);
                if (big_ui)
                    g_tally_big[i].fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        }
        for (unsigned i = 0; i < 16u; ++i)
        {
            unsigned long long expect = 0ull;
            if (g_tally_h[i].compare_exchange_strong(expect, h, std::memory_order_relaxed))
            {
                g_tally_n[i].store(1u, std::memory_order_relaxed);
                g_tally_u[i].store(scissor_is_full() ? 0u : 1u, std::memory_order_relaxed);
                g_tally_big[i].store(big_ui ? 1u : 0u, std::memory_order_relaxed);
                return;
            }
        }
    }

    unsigned long long take_frame_final_target()
    {
        unsigned long long best_h = 0ull;
        unsigned best_n = 0u, best_u = 0u, best_big = 0u;
        for (unsigned i = 0; i < 16u; ++i)
        {
            const unsigned n = g_tally_n[i].load(std::memory_order_relaxed);
            const unsigned u = g_tally_u[i].load(std::memory_order_relaxed);
            const unsigned big = g_tally_big[i].load(std::memory_order_relaxed);
            const unsigned long long h = g_tally_h[i].load(std::memory_order_relaxed);
            if (h != 0ull && n > best_n) { best_n = n; best_u = u; best_big = big; best_h = h; }
            g_tally_n[i].store(0u, std::memory_order_relaxed);
            g_tally_h[i].store(0ull, std::memory_order_relaxed);
            g_tally_u[i].store(0u, std::memory_order_relaxed);
            g_tally_big[i].store(0u, std::memory_order_relaxed);
        }
        // R361: a final scene+HUD composite receives UI draws every frame.
        // R362: also require at least one PARTIAL-SCISSOR draw. Full-screen
        // post-process chains draw 3-4 vertex full-screen passes and must never be
        // mistaken for the HUD composite; a single transient frame must not latch.
        // PBZ: in-game HUD batched Slate draws keep a full-screen scissor, so a
        // batched indexed UI draw (25..4096 indices) is equally valid evidence.
        if (best_h == 0ull || best_n < 2u || (best_u < 1u && best_big < 1u)) return 0ull;
        for (unsigned i = 0; i < 16u; ++i)
        {
            if (g_conf_h[i] == best_h)
            {
                ++g_conf_n[i];
                // 4 frame wins (not just 2): the 3 real ring targets win every
                // frame from the start; a transient 4K fade/post target that
                // happened to receive a few small UI draws must not be latched.
                return (g_conf_n[i] >= 4u) ? best_h : 0ull;
            }
        }
        for (unsigned i = 0; i < 16u; ++i)
        {
            if (g_conf_h[i] == 0ull)
            {
                g_conf_h[i] = best_h;
                g_conf_n[i] = 1u;
                return 0ull;   // need a second winning frame before caching
            }
        }
        return 0ull;
    }

    void cache_backbuffers(reshade::api::swapchain *sc)
    {
        if (sc == nullptr) return;
        const uint32_t n = std::min<uint32_t>(sc->get_back_buffer_count(), 8u);
        g_bbn.store(0u, std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i)
            g_bbh[i].store(sc->get_back_buffer(i).handle, std::memory_order_relaxed);
        g_bbn.store(n, std::memory_order_relaxed);
    }

    void cache_final_target(unsigned long long h)
    {
        if (h == 0) return;
        const unsigned n = g_finn.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < n; ++i)
            if (g_fin_h[i].load(std::memory_order_relaxed) == h) return;
        if (n >= 8u) return;
        g_fin_h[n].store(h, std::memory_order_relaxed);
        g_finn.store(n + 1u, std::memory_order_relaxed);
        char l[200];
        snprintf(l, sizeof l,
                 "[UIP] FINAL TARGET #%u cached: 4K fmt24 rt=0x%016llX receives the scene+HUD composite "
                 "(UI redirect now follows it)", n + 1u, h);
        mgpu::diag::info(l);
    }

    bool is_backbuffer(unsigned long long h)
    {
        const unsigned n = g_bbn.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < n; ++i)
            if (g_bbh[i].load(std::memory_order_relaxed) == h) return true;
        const unsigned fn = g_finn.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < fn; ++i)
            if (g_fin_h[i].load(std::memory_order_relaxed) == h) return true;
        return false;
    }

    int target_index(unsigned long long h)
    {
        const unsigned n = g_bbn.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < n; ++i)
            if (g_bbh[i].load(std::memory_order_relaxed) == h) return (int)i;
        const unsigned fn = g_finn.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < fn; ++i)
            if (g_fin_h[i].load(std::memory_order_relaxed) == h) return (int)(8u + i);
        return -1;
    }

    // [UEVR parity] Whole-target UE5 Slate UI capture. UEVR temporarily swaps
    // the Slate viewport's RHI texture to a private UI RT inside
    // FSlateRHIRenderer::DrawWindow_RenderThread, so every Slate draw (including
    // batched indexed draws with >24 indices) lands in one clean UI layer. We
    // cannot call the engine's private UESDK offsets from a generic ReShade
    // addon, so detect the same dedicated Slate target from its D3D12 usage:
    // a screen-sized, alpha-capable target that receives >=2 UI-shaped draws
    // per frame and NEVER receives the fullscreen scene composite. Once it has
    // confirmed for 4 frames, redirect ALL non-scene draws on that target to
    // our private R8G8B8A8 UI RT, not just tiny <=24-index draws. The final
    // scene+HUD target and rotating presentation targets keep the existing
    // first-draw/skip-scene path because they do receive scene_shape draws.
    std::atomic<unsigned long long> g_sl_h[16];
    std::atomic<unsigned> g_sl_draws[16];
    std::atomic<unsigned> g_sl_ui[16];
    std::atomic<unsigned> g_sl_scene[16];
    std::atomic<unsigned> g_sl_bigidx[16];
    unsigned long long g_sl_conf_h[16] = {};
    unsigned g_sl_conf_n[16] = {};
    std::atomic<unsigned long long> g_slate_h[8];
    std::atomic<unsigned> g_slaten{0};

    bool is_slate_ui_fmt(reshade::api::format f)
    {
        using fmt = reshade::api::format;
        return f == fmt::b8g8r8a8_unorm || f == fmt::b8g8r8a8_unorm_srgb ||
               f == fmt::b8g8r8a8_typeless || f == fmt::r8g8b8a8_unorm ||
               f == fmt::r8g8b8a8_unorm_srgb || f == fmt::r8g8b8a8_typeless ||
               f == fmt::r10g10b10a2_unorm || f == fmt::r10g10b10a2_typeless;
    }

    bool is_cached_slate_target(unsigned long long h)
    {
        const unsigned n = g_slaten.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < n; ++i)
            if (g_slate_h[i].load(std::memory_order_relaxed) == h) return true;
        return false;
    }

    void note_slate_target(unsigned long long h, reshade::api::format fmt, bool scene_shape,
                           bool ui_evidence, bool big_idx_ui)
    {
        if (h == 0ull || !is_slate_ui_fmt(fmt)) return;
        unsigned slot = 16u;
        for (unsigned i = 0; i < 16u; ++i)
        {
            if (g_sl_h[i].load(std::memory_order_relaxed) == h) { slot = i; break; }
        }
        if (slot == 16u)
        {
            for (unsigned i = 0; i < 16u; ++i)
            {
                unsigned long long expect = 0ull;
                if (g_sl_h[i].compare_exchange_strong(expect, h, std::memory_order_relaxed))
                {
                    g_sl_draws[i].store(0u, std::memory_order_relaxed);
                    g_sl_ui[i].store(0u, std::memory_order_relaxed);
                    g_sl_scene[i].store(0u, std::memory_order_relaxed);
                    g_sl_bigidx[i].store(0u, std::memory_order_relaxed);
                    slot = i;
                    break;
                }
            }
        }
        if (slot == 16u) return;
        g_sl_draws[slot].fetch_add(1u, std::memory_order_relaxed);
        if (scene_shape) g_sl_scene[slot].fetch_add(1u, std::memory_order_relaxed);
        if (ui_evidence) g_sl_ui[slot].fetch_add(1u, std::memory_order_relaxed);
        if (big_idx_ui) g_sl_bigidx[slot].fetch_add(1u, std::memory_order_relaxed);
    }

    void finalize_slate_targets()
    {
        for (unsigned i = 0; i < 16u; ++i)
        {
            const unsigned long long h = g_sl_h[i].load(std::memory_order_relaxed);
            const unsigned draws = g_sl_draws[i].exchange(0u, std::memory_order_relaxed);
            const unsigned ui = g_sl_ui[i].exchange(0u, std::memory_order_relaxed);
            const unsigned scene = g_sl_scene[i].exchange(0u, std::memory_order_relaxed);
            const unsigned bigidx = g_sl_bigidx[i].exchange(0u, std::memory_order_relaxed);
            if (h == 0ull) continue;
            // Rotating UI targets alternate buffers per frame; a frame with no
            // draws on this handle is not negative evidence and must not wipe
            // the confirmation streak.
            if (draws == 0u) continue;
            const bool classic_slate = (draws != 0u && ui >= 2u && scene == 0u && !is_backbuffer(h));
            (void)bigidx;
            const bool qualifies = classic_slate;
            if (!qualifies)
            {
                for (unsigned k = 0; k < 16u; ++k)
                    if (g_sl_conf_h[k] == h) { g_sl_conf_n[k] = 0u; break; }
                continue;
            }
            unsigned cslot = 16u;
            for (unsigned k = 0; k < 16u; ++k)
                if (g_sl_conf_h[k] == h) { cslot = k; break; }
            if (cslot == 16u)
            {
                for (unsigned k = 0; k < 16u; ++k)
                    if (g_sl_conf_h[k] == 0ull) { g_sl_conf_h[k] = h; g_sl_conf_n[k] = 1u; cslot = k; break; }
            }
            else
            {
                ++g_sl_conf_n[cslot];
            }
            if (cslot < 16u && g_sl_conf_n[cslot] >= 4u && !is_cached_slate_target(h))
            {
                const unsigned n = g_slaten.load(std::memory_order_relaxed);
                if (n < 8u)
                {
                    g_slate_h[n].store(h, std::memory_order_relaxed);
                    g_slaten.store(n + 1u, std::memory_order_relaxed);
                    char l[260];
                    snprintf(l, sizeof l,
                             "[UIP][UESLATE] UI target #%u armed: rt=0x%016llX "
                             "(whole-target redirect to private R8G8B8A8 UI RT)",
                             n + 1u, h);
                    mgpu::diag::info(l);
                }
            }
        }
    }
    std::atomic<bool> g_redirect{false};
    std::atomic<unsigned long long> g_redir_draws{0};
    std::atomic<unsigned long long> g_redir_sessions{0};
    reshade::api::resource g_ui_res{};
    reshade::api::resource_view g_ui_rtv{};
    bool g_ui_ready = false;
    unsigned g_ui_w = 0, g_ui_h = 0;   // private UI RT extent (pre-SR R when PreSR is on)
    std::vector<reshade::api::resource> g_ui_retired;
    std::vector<reshade::api::resource_view> g_ui_rtv_retired;

    // R510: the private UI RT used to be R10G10B10A2 like the backbuffer.
    // Its alpha channel has only 2 bits (0, .33, .67, 1). Translucent UI over
    // a live neural scene is composited with ONE/INV_SRC_ALPHA, so every panel
    // opacity got quantised to those four steps: the loading screen's dark
    // vignette/panel layers showed up as sharp rectangular bands. Give the UI
    // layer a real 8-bit alpha channel: R8G8B8A8_UNORM (same 4 bytes/pixel).
    // Game PSOs were compiled for the backbuffer's R10G10B10A2 RTV format, so
    // build a matching-RTV-format pipeline variant for every graphics pipeline
    // created for a single R10G10B10A2 target and swap to it only while the
    // draw is redirected into this RT.
    constexpr reshade::api::format UI_RT_FMT = reshade::api::format::r8g8b8a8_unorm;
    constexpr reshade::api::format BB_RT_FMT = reshade::api::format::r10g10b10a2_unorm;

    bool make_private_ui_rt(unsigned w, unsigned h,
                            reshade::api::resource &res,
                            reshade::api::resource_view &rtv)
    {
        res = {};
        rtv = {};
        if (g_dev == nullptr || w == 0 || h == 0) return false;
        reshade::api::resource_desc d(w, h, 1u, 1u,
            UI_RT_FMT, 1u,
            reshade::api::memory_heap::gpu_only,
            reshade::api::resource_usage::render_target |
            reshade::api::resource_usage::shader_resource |
            reshade::api::resource_usage::copy_source);
        if (!g_dev->create_resource(d, nullptr, reshade::api::resource_usage::render_target, &res) ||
            res.handle == 0)
            return false;
        reshade::api::resource_view_desc vd(UI_RT_FMT);
        if (!g_dev->create_resource_view(res, reshade::api::resource_usage::render_target, vd, &rtv))
        {
            g_dev->destroy_resource(res);
            res = {};
            return false;
        }
        return true;
    }

    // Scale the game's 4K viewport/scissor into the private R-sized UI RT.
    // Slate outputs clip-space coordinates; the rasterizer maps them through
    // the viewport, so changing only the viewport extent renders the same UI
    // layout at R without touching any game shader or constant buffer.
    void apply_ui_viewport(reshade::api::command_list *cl)
    {
        if (cl == nullptr || g_ui_w == 0 || g_ui_h == 0 || g_w == 0 || g_h == 0) return;
        const float sx = (float)g_ui_w / (float)g_w;
        const float sy = (float)g_ui_h / (float)g_h;
        reshade::api::viewport vp = tl_has_viewport
            ? tl_viewport
            : reshade::api::viewport{ 0.0f, 0.0f, (float)g_w, (float)g_h, 0.0f, 1.0f };
        vp.x *= sx; vp.y *= sy;
        vp.width *= sx; vp.height *= sy;
        cl->bind_viewports(0, 1, &vp);

        reshade::api::rect sc = tl_scissor;
        if (sc.right <= sc.left || sc.bottom <= sc.top)
            sc = reshade::api::rect{ 0, 0, (int32_t)g_w, (int32_t)g_h };
        const auto sxr = [sx](int32_t v) { return (int32_t)((double)v * sx + (v >= 0 ? 0.5 : -0.5)); };
        const auto syr = [sy](int32_t v) { return (int32_t)((double)v * sy + (v >= 0 ? 0.5 : -0.5)); };
        reshade::api::rect ssc{
            std::clamp(sxr(sc.left),   0, (int32_t)g_ui_w),
            std::clamp(syr(sc.top),    0, (int32_t)g_ui_h),
            std::clamp(sxr(sc.right),  0, (int32_t)g_ui_w),
            std::clamp(syr(sc.bottom), 0, (int32_t)g_ui_h) };
        cl->bind_scissor_rects(0, 1, &ssc);
        tl_viewport_scaled = true;
    }

    void restore_game_viewport(reshade::api::command_list *cl)
    {
        if (cl == nullptr || !tl_viewport_scaled || g_w == 0 || g_h == 0) return;
        reshade::api::viewport vp = tl_has_viewport
            ? tl_viewport
            : reshade::api::viewport{ 0.0f, 0.0f, (float)g_w, (float)g_h, 0.0f, 1.0f };
        cl->bind_viewports(0, 1, &vp);
        reshade::api::rect sc = tl_scissor;
        if (sc.right <= sc.left || sc.bottom <= sc.top)
            sc = reshade::api::rect{ 0, 0, (int32_t)g_w, (int32_t)g_h };
        cl->bind_scissor_rects(0, 1, &sc);
        tl_viewport_scaled = false;
    }
    // UE5 Slate renders its HUD into a dedicated 4K BGRA8/RGBA8 target instead
    // of drawing onto the R10G10B10A2 presentation target. Capture pipelines
    // for both families so the same private R8G8B8A8 UI layer works there.
    bool is_ui_capable_rt_fmt(reshade::api::format f)
    {
        using fmt = reshade::api::format;
        return f == fmt::r10g10b10a2_unorm ||
               f == fmt::r10g10b10a2_typeless ||
               f == fmt::b8g8r8a8_unorm ||
               f == fmt::b8g8r8a8_unorm_srgb ||
               f == fmt::b8g8r8a8_typeless ||
               f == fmt::r8g8b8a8_unorm ||
               f == fmt::r8g8b8a8_unorm_srgb ||
               f == fmt::r8g8b8a8_typeless;
    }
    std::mutex g_var_cs;
    std::mutex g_var_build_cs;
    std::unordered_map<unsigned long long, unsigned long long> g_pipe_var;
    // Lazy UI8 variants: game pipelines targeting R10G10B10A2 are captured with a
    // deep copy of their subobjects at init time, then the R8G8B8A8 variant is
    // only created when that pipeline first draws into the private UI RT. Most
    // game pipelines are world/offscreen pipelines that never touch the UI layer;
    // eagerly duplicating them made every new PSO compile twice in the first
    // minutes of gameplay.
    struct pipe_def
    {
        reshade::api::device *dev = nullptr;
        reshade::api::pipeline_layout layout{};
        std::vector<reshade::api::pipeline_subobject> subs;
        std::vector<std::unique_ptr<uint8_t[]>> owned;
    };
    std::unordered_map<unsigned long long, std::shared_ptr<pipe_def>> g_pipe_def;
    // Diagnostic: reason code for each PSO observed by init_pipeline.
    // 0=unseen, 1=def captured, 2=eager variant created, 3=eager create failed,
    // 4=MRT/multi-RTV, 5=too many subobjects, 6=non-UI RT format,
    // 7=no RT format, 10=capture disabled.
    std::unordered_map<unsigned long long, unsigned> g_pipe_seen;
    void note_pipe_seen(unsigned long long h, unsigned reason)
    {
        if (h == 0ull) return;
        std::lock_guard<std::mutex> lk(g_var_cs);
        g_pipe_seen[h] = reason;
    }
    unsigned pipe_seen_reason(unsigned long long h)
    {
        std::lock_guard<std::mutex> lk(g_var_cs);
        auto it = g_pipe_seen.find(h);
        return it == g_pipe_seen.end() ? 0u : it->second;
    }
    thread_local bool tl_skip_var_events = false;
    thread_local unsigned long long tl_orig_pipe = 0ull;
    thread_local unsigned long long tl_var_pipe = 0ull;
    thread_local bool tl_has_var = false;
    thread_local bool tl_variant_active = false;
    thread_local unsigned tl_orig_rtv_count = 0;
    thread_local reshade::api::resource_view tl_orig_rtvs[8]{};
    thread_local reshade::api::resource_view tl_orig_dsv{};

    template <typename T>
    T *def_alloc(pipe_def &def, const void *src, size_t count)
    {
        if (src == nullptr || count == 0u) return nullptr;
        auto p = std::make_unique<uint8_t[]>(sizeof(T) * count);
        std::memcpy(p.get(), src, sizeof(T) * count);
        T *out = reinterpret_cast<T *>(p.get());
        def.owned.emplace_back(std::move(p));
        return out;
    }

    bool def_copy_shader(pipe_def &def, reshade::api::shader_desc *arr, uint32_t count)
    {
        for (uint32_t j = 0; j < count; ++j)
        {
            reshade::api::shader_desc &sd = arr[j];
            const void *code = sd.code;
            const size_t code_size = sd.code_size;
            const char *entry = sd.entry_point;
            const uint32_t spec_n = sd.spec_constants;
            const uint32_t *spec_ids = sd.spec_constant_ids;
            const uint32_t *spec_vals = sd.spec_constant_values;
            sd.code = nullptr;
            sd.code_size = 0;
            sd.entry_point = nullptr;
            sd.spec_constants = 0;
            sd.spec_constant_ids = nullptr;
            sd.spec_constant_values = nullptr;
            if (code != nullptr && code_size != 0u)
            {
                auto p = std::make_unique<uint8_t[]>(code_size);
                std::memcpy(p.get(), code, code_size);
                sd.code = p.get();
                sd.code_size = code_size;
                def.owned.emplace_back(std::move(p));
            }
            if (entry != nullptr)
            {
                const size_t n = std::strlen(entry) + 1u;
                auto p = std::make_unique<uint8_t[]>(n);
                std::memcpy(p.get(), entry, n);
                sd.entry_point = reinterpret_cast<const char *>(p.get());
                def.owned.emplace_back(std::move(p));
            }
            if (spec_n != 0u && spec_ids != nullptr && spec_vals != nullptr)
            {
                auto ids = std::make_unique<uint8_t[]>(sizeof(uint32_t) * spec_n);
                std::memcpy(ids.get(), spec_ids, sizeof(uint32_t) * spec_n);
                sd.spec_constant_ids = reinterpret_cast<const uint32_t *>(ids.get());
                def.owned.emplace_back(std::move(ids));
                auto vals = std::make_unique<uint8_t[]>(sizeof(uint32_t) * spec_n);
                std::memcpy(vals.get(), spec_vals, sizeof(uint32_t) * spec_n);
                sd.spec_constant_values = reinterpret_cast<const uint32_t *>(vals.get());
                def.owned.emplace_back(std::move(vals));
                sd.spec_constants = spec_n;
            }
        }
        return true;
    }

    std::shared_ptr<pipe_def> capture_pipe_def(reshade::api::device *dev,
                                               reshade::api::pipeline_layout layout,
                                               uint32_t sub_count,
                                               const reshade::api::pipeline_subobject *subs)
    {
        if (sub_count == 0u || sub_count > 32u) return nullptr;
        auto def = std::make_shared<pipe_def>();
        def->dev = dev;
        def->layout = layout;
        def->subs.resize(sub_count);
        for (uint32_t i = 0; i < sub_count; ++i)
        {
            const auto &src = subs[i];
            auto &dst = def->subs[i];
            dst.type = src.type;
            dst.count = src.count;
            dst.data = nullptr;
            if (src.count == 0u || src.data == nullptr) return nullptr;
            using t = reshade::api::pipeline_subobject_type;
            switch (src.type)
            {
            case t::vertex_shader:
            case t::hull_shader:
            case t::domain_shader:
            case t::geometry_shader:
            case t::pixel_shader:
            case t::compute_shader:
            case t::amplification_shader:
            case t::mesh_shader:
            {
                auto *arr = def_alloc<reshade::api::shader_desc>(*def, src.data, src.count);
                if (arr == nullptr || !def_copy_shader(*def, arr, src.count)) return nullptr;
                dst.data = arr;
                break;
            }
            case t::input_layout:
            {
                auto *arr = def_alloc<reshade::api::input_element>(*def, src.data, src.count);
                if (arr == nullptr) return nullptr;
                for (uint32_t j = 0; j < src.count; ++j)
                {
                    const char *sem = arr[j].semantic;
                    arr[j].semantic = nullptr;
                    if (sem != nullptr)
                    {
                        const size_t n = std::strlen(sem) + 1u;
                        auto p = std::make_unique<uint8_t[]>(n);
                        std::memcpy(p.get(), sem, n);
                        arr[j].semantic = reinterpret_cast<const char *>(p.get());
                        def->owned.emplace_back(std::move(p));
                    }
                }
                dst.data = arr;
                break;
            }
            case t::stream_output_state:
                dst.data = def_alloc<reshade::api::stream_output_desc>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::blend_state:
                dst.data = def_alloc<reshade::api::blend_desc>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::rasterizer_state:
                dst.data = def_alloc<reshade::api::rasterizer_desc>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::depth_stencil_state:
                dst.data = def_alloc<reshade::api::depth_stencil_desc>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::primitive_topology:
                dst.data = def_alloc<reshade::api::primitive_topology>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::depth_stencil_format:
                dst.data = def_alloc<reshade::api::format>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::render_target_formats:
            {
                if (src.count != 1u) return nullptr;
                auto *fmts = def_alloc<reshade::api::format>(*def, src.data, 1u);
                if (fmts == nullptr) return nullptr;
                fmts[0] = UI_RT_FMT;
                dst.data = fmts;
                break;
            }
            case t::sample_mask:
            case t::sample_count:
            case t::viewport_count:
            case t::max_vertex_count:
                dst.data = def_alloc<uint32_t>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::dynamic_pipeline_states:
                dst.data = def_alloc<reshade::api::dynamic_state>(*def, src.data, src.count);
                if (dst.data == nullptr) return nullptr;
                break;
            case t::flags:
                dst.data = def_alloc<reshade::api::pipeline_flags>(*def, src.data, 1u);
                if (dst.data == nullptr) return nullptr;
                break;
            default:
                // Unknown/ray-tracing subobject: fall back to the eager path so
                // the descriptor is never recreated from an incomplete copy.
                return nullptr;
            }
        }
        return def;
    }

    unsigned long long ensure_variant(unsigned long long orig)
    {
        if (orig == 0ull) return 0ull;
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            auto vit = g_pipe_var.find(orig);
            if (vit != g_pipe_var.end() && vit->second != 0ull) return vit->second;
        }
        std::lock_guard<std::mutex> build_lk(g_var_build_cs);
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            auto vit = g_pipe_var.find(orig);
            if (vit != g_pipe_var.end() && vit->second != 0ull) return vit->second;
        }
        std::shared_ptr<pipe_def> def;
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            auto dit = g_pipe_def.find(orig);
            if (dit == g_pipe_def.end()) return 0ull;
            def = dit->second;
        }
        if (def == nullptr || def->dev == nullptr || def->subs.empty())
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            g_pipe_def.erase(orig);
            return 0ull;
        }
        reshade::api::pipeline var{};
        bool ok = false;
        tl_skip_var_events = true;
        ok = def->dev->create_pipeline(def->layout, (uint32_t)def->subs.size(),
                                       def->subs.data(), &var);
        tl_skip_var_events = false;
        if (!ok || var.handle == 0ull)
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            g_pipe_def.erase(orig);
            static std::atomic<unsigned> fail_said{0};
            if (fail_said.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[180];
                snprintf(l, sizeof l,
                         "[UIP] UI8 variant lazy create FAILED for pipeline 0x%016llX",
                         orig);
                mgpu::diag::info(l);
            }
            return 0ull;
        }
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            g_pipe_var[orig] = var.handle;
            g_pipe_def.erase(orig);
            const size_t n = g_pipe_var.size();
            if (n == 1u || (n % 50u) == 0u)
            {
                char l[200];
                snprintf(l, sizeof l,
                         "[UIP] UI8 variant pipelines created=%zu (lazy, R10G10B10A2 -> R8G8B8A8_UNORM, 8-bit alpha)",
                         n);
                mgpu::diag::info(l);
            }
        }
        return var.handle;
    }

    void restore_original_pipeline(reshade::api::command_list *cl)
    {
        if (cl == nullptr || !tl_variant_active || tl_orig_pipe == 0ull) return;
        tl_variant_active = false;
        tl_skip_var_events = true;
        cl->bind_pipeline(reshade::api::pipeline_stage::all_graphics,
                          reshade::api::pipeline{ tl_orig_pipe });
        tl_skip_var_events = false;
    }

    void on_init_pipeline(reshade::api::device *dev, reshade::api::pipeline_layout layout,
                          uint32_t sub_count, const reshade::api::pipeline_subobject *subs,
                          reshade::api::pipeline pipe)
    {
        if (!g_capture_pipes.load(std::memory_order_relaxed)) return;
        if (dev == nullptr || subs == nullptr || sub_count == 0u || pipe.handle == 0ull) return;
        if (tl_skip_var_events) return;
        if (!g_capture_pipes.load(std::memory_order_relaxed))
        {
            note_pipe_seen(pipe.handle, 10u);
            return;
        }
        bool need = false;
        bool has_fmt = false;
        uint32_t fmt_count = 0u;
        unsigned fmt0 = 0u;
        for (uint32_t i = 0u; i < sub_count; ++i)
        {
            if (subs[i].type != reshade::api::pipeline_subobject_type::render_target_formats) continue;
            has_fmt = true;
            fmt_count = subs[i].count;
            if (subs[i].data != nullptr && subs[i].count > 0u)
                fmt0 = (unsigned)static_cast<const reshade::api::format *>(subs[i].data)[0];
            if (subs[i].count != 1u || subs[i].data == nullptr)
            {
                note_pipe_seen(pipe.handle, 4u);
                return;   // MRT: leave alone
            }
            const auto *fmts = static_cast<const reshade::api::format *>(subs[i].data);
            need = is_ui_capable_rt_fmt(fmts[0]);
            break;
        }
        if (!has_fmt) { note_pipe_seen(pipe.handle, 7u); return; }
        if (!need) { note_pipe_seen(pipe.handle, 6u); return; }
        if (sub_count > 32u)
        {
            note_pipe_seen(pipe.handle, 5u);
            static std::atomic<unsigned> too_many_said{0};
            if (too_many_said.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[180];
                snprintf(l, sizeof l,
                         "[UIP] UI8 skip pipeline 0x%016llX: sub_count=%u > 32",
                         pipe.handle, sub_count);
                mgpu::diag::info(l);
            }
            return;
        }
        // Lazy path: capture the descriptor, do not create the R8 variant here.
        // The variant is built only if this pipeline actually draws into the UI RT.
        auto def = capture_pipe_def(dev, layout, sub_count, subs);
        if (def != nullptr)
        {
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(g_var_cs);
                first = g_pipe_def.empty() && g_pipe_var.empty();
                g_pipe_def[pipe.handle] = std::move(def);
                g_pipe_seen[pipe.handle] = 1u;
            }
            if (first)
                mgpu::diag::info("[UIP] UI8 variants deferred: captured first pipeline; lazy create on first UI redirect (no eager PSO compile)");
            return;
        }
        // Eager fallback for descriptors capture_pipe_def does not know how to copy.
        reshade::api::pipeline_subobject copy[32]{};
        memcpy(copy, subs, (size_t)sub_count * sizeof copy[0]);
        reshade::api::format target_fmt = UI_RT_FMT;
        for (uint32_t i = 0u; i < sub_count; ++i)
        {
            if (copy[i].type == reshade::api::pipeline_subobject_type::render_target_formats)
            {
                copy[i].data = &target_fmt;
                copy[i].count = 1u;
            }
        }
        reshade::api::pipeline var{};
        tl_skip_var_events = true;
        const bool ok = dev->create_pipeline(layout, sub_count, copy, &var);
        tl_skip_var_events = false;
        if (!ok || var.handle == 0ull)
        {
            note_pipe_seen(pipe.handle, 3u);
            static std::atomic<unsigned> eager_fail_said{0};
            if (eager_fail_said.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[220];
                snprintf(l, sizeof l,
                         "[UIP] UI8 eager fallback FAILED for pipeline 0x%016llX (sub_count=%u fmt=%u)",
                         pipe.handle, sub_count, fmt0);
                mgpu::diag::info(l);
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            g_pipe_var[pipe.handle] = var.handle;
            g_pipe_seen[pipe.handle] = 2u;
            static std::atomic<unsigned> eager_said{0};
            if (eager_said.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[220];
                snprintf(l, sizeof l,
                         "[UIP] UI8 variant eager fallback created for pipeline 0x%016llX (descriptor not copyable)",
                         pipe.handle);
                mgpu::diag::info(l);
            }
        }
    }

    void on_destroy_pipeline(reshade::api::device *, reshade::api::pipeline pipe)
    {
        if (!g_capture_pipes.load(std::memory_order_relaxed) || pipe.handle == 0ull) return;
        std::lock_guard<std::mutex> lk(g_var_cs);
        g_pipe_def.erase(pipe.handle);
        g_pipe_var.erase(pipe.handle);
        g_pipe_seen.erase(pipe.handle);
    }

    void on_destroy_pipeline_layout(reshade::api::device *, reshade::api::pipeline_layout layout)
    {
        if (!g_capture_pipes.load(std::memory_order_relaxed) || layout.handle == 0ull) return;
        std::lock_guard<std::mutex> lk(g_var_cs);
        for (auto it = g_pipe_def.begin(); it != g_pipe_def.end();)
        {
            if (it->second != nullptr && it->second->layout.handle == layout.handle)
                it = g_pipe_def.erase(it);
            else
                ++it;
        }
    }

    void stat_add(unsigned long long handle, unsigned w, unsigned h, unsigned fmt,
                  unsigned long long draws, unsigned long long tiny,
                  unsigned long long vertices, unsigned long long indices,
                  unsigned long long frame, bool log_line)
    {
        if (handle == 0 || draws == 0) return;
        if (w < 960u || h < 540u) return;   // include 1080p/1536p UI targets (PBZ)
        {
            std::lock_guard<std::mutex> lk(g_cs);
            rt_stat *slot = nullptr;
            for (auto &e : g_rt)
                if (e.handle == handle) { slot = &e; break; }
            if (slot == nullptr)
                for (auto &e : g_rt)
                    if (e.handle == 0) { slot = &e; break; }
            if (slot != nullptr)
            {
                if (slot->handle != handle)
                {
                    *slot = rt_stat{};
                    slot->handle = handle;
                }
                slot->w = w; slot->h = h; slot->fmt = fmt;
                slot->binds += 1;
                slot->draws += draws;
                slot->tiny += tiny;
                slot->vertices += vertices;
                slot->indices += indices;
                slot->last_frame = frame;
            }
        }
        if (log_line)
        {
            char l[260];
            snprintf(l, sizeof l,
                "[UIP] EPOCH f=%llu rt=0x%016llX %ux%u fmt=%u draws=%llu tiny=%llu vertices=%llu indices=%llu",
                frame, handle, w, h, fmt, draws, tiny, vertices, indices);
            mgpu::diag::info(l);
        }
    }

    void flush_tl()
    {
        if (tl_cur.handle == 0) return;
        if (!g_verbose.load(std::memory_order_relaxed)) { tl_cur = tl_epoch{}; return; }
        const unsigned long long f = g_frame.load(std::memory_order_relaxed);
        const bool logit = g_log_frames.load(std::memory_order_relaxed);
        stat_add(tl_cur.handle, tl_cur.w, tl_cur.h, tl_cur.fmt,
                 tl_cur.draws, tl_cur.tiny, tl_cur.vertices, tl_cur.indices,
                 f, logit);
        tl_cur = tl_epoch{};
    }

    void report(unsigned long long f)
    {
        rt_stat snap[192];
        {
            std::lock_guard<std::mutex> lk(g_cs);
            memcpy(snap, g_rt, sizeof snap);
        }
        char l[320];
        snprintf(l, sizeof l,
            "[UIP] REPORT f=%llu screen=%ux%u bb=0x%016llX events: binds=%llu draws=%llu redir_draws=%llu sessions=%llu ui=0x%016llX | full/large RTs (draws desc)",
            f, g_w, g_h, g_bb.load(std::memory_order_relaxed),
            g_binds.load(std::memory_order_relaxed),
            g_draws.load(std::memory_order_relaxed),
            g_redir_draws.load(std::memory_order_relaxed),
            g_redir_sessions.load(std::memory_order_relaxed),
            g_ui_res.handle);
        mgpu::diag::info(l);
        // top 20 by draws, only live-ish entries (seen within the last 900 frames)
        for (unsigned rank = 0; rank < 20u; ++rank)
        {
            rt_stat *best = nullptr;
            for (auto &e : snap)
            {
                if (e.handle == 0 || e.draws == 0) continue;
                if (f > 900ull && e.last_frame + 900ull < f) continue;
                if (best == nullptr || e.draws > best->draws) best = &e;
            }
            if (best == nullptr) break;
            snprintf(l, sizeof l,
                "[UIP] RT#%u rt=0x%016llX %ux%u fmt=%u binds=%llu draws=%llu tiny=%llu vertices=%llu indices=%llu lastf=%llu",
                rank, best->handle, best->w, best->h, best->fmt,
                best->binds, best->draws, best->tiny, best->vertices, best->indices, best->last_frame);
            mgpu::diag::info(l);
            best->draws = 0;   // mark printed
        }
    }

    void on_bind_rtv_dsv(reshade::api::command_list *cl, uint32_t count,
                         const reshade::api::resource_view *rtvs, reshade::api::resource_view dsv)
    {
        if (!g_on.load(std::memory_order_relaxed)) return;
        if (tl_in_api) return;
        // A new render-target bind ends any UI-redirect session. If the last
        // draw used the R8G8B8A8 variant pipeline, put the game's original
        // R10G10B10A2 pipeline back before anything can draw to this target.
        restore_original_pipeline(cl);
        if (tl_viewport_scaled)
        {
            tl_in_api = true;
            restore_game_viewport(cl);
            tl_in_api = false;
        }
        const bool verbose = g_verbose.load(std::memory_order_relaxed);
        if (verbose)
        {
            g_binds.fetch_add(1, std::memory_order_relaxed);
            if (!g_first_bind.exchange(true, std::memory_order_relaxed))
                mgpu::diag::info("[UIP] first bind_render_targets event seen");
            flush_tl();
        }
        else tl_cur = tl_epoch{};
        tl_ui_session = false;
        tl_bb_draws = 0;
        tl_orig_rtv_count = 0;
        tl_orig_dsv = dsv;
        if (count > 0 && rtvs != nullptr)
        {
            tl_orig_rtv_count = std::min<uint32_t>(count, 8u);
            for (uint32_t i = 0; i < tl_orig_rtv_count; ++i) tl_orig_rtvs[i] = rtvs[i];
        }
        if (count == 0 || rtvs == nullptr || cl == nullptr) return;
        reshade::api::device *dev = cl->get_device();
        g_dev = dev;
        if (dev == nullptr) return;
        const reshade::api::resource r = dev->get_resource_from_view(rtvs[0]);
        if (r.handle == 0) return;
        const reshade::api::resource_desc d = dev->get_resource_desc(r);
        if (d.type != reshade::api::resource_type::texture_2d) return;
        tl_cur.handle = r.handle;
        tl_cur.w = d.texture.width;
        tl_cur.h = d.texture.height;
        tl_cur.fmt = (unsigned)d.texture.format;
    }

    void count_verts(unsigned long long n, unsigned long long instances, bool small_shape)
    {
        if (!g_on.load(std::memory_order_relaxed)) return;
        if (!g_verbose.load(std::memory_order_relaxed)) return;
        g_draws.fetch_add(1, std::memory_order_relaxed);
        if (!g_first_draw.exchange(true, std::memory_order_relaxed))
            mgpu::diag::info("[UIP] first draw event seen");
        if (tl_cur.handle == 0) return;
        tl_cur.draws += 1;
        if (small_shape) tl_cur.tiny += 1;
        tl_cur.vertices += n * (instances ? instances : 1ull);
    }

    // Returns true when the draw was redirected to the private UI texture.
    // scene_shape: this draw is a full-screen 3-vertex/3-index triangle, i.e.
    // the game's scene composite that must stay on the game backbuffer.
    bool maybe_redirect(reshade::api::command_list *cl, bool scene_shape, bool ui_like,
                        bool tally_ui, bool big_ui)
    {
        if (!(g_redirect.load(std::memory_order_relaxed) || g_verbose.load(std::memory_order_relaxed))) return false;
        if (cl == nullptr) return false;
        if (tl_cur.handle == 0 || tl_cur.w != g_w || tl_cur.h != g_h ||
            !is_ui_capable_rt_fmt((reshade::api::format)tl_cur.fmt)) return false;
        // UEVR-parity whole-target Slate capture: remember per-frame target
        // evidence, then redirect every non-scene draw once the dedicated
        // Slate UI target has confirmed.
        const bool slate_cached = is_cached_slate_target(tl_cur.handle);
        note_slate_target(tl_cur.handle, (reshade::api::format)tl_cur.fmt, scene_shape,
                          ui_like || tally_ui || big_ui, big_ui);
        // Tally 4K fmt-24 draw targets so on_present can identify the per-frame
        // final scene+HUD target (>=2 UI draws/frame) rather than a one-draw
        // offscreen pass recorded later in the same frame.
        if (tl_cur.fmt == 24u) note_4k_target(tl_cur.handle, tally_ui, big_ui);
        if (!g_redirect.load(std::memory_order_relaxed) || !g_ui_ready) return false;
        const unsigned long long fnow = g_frame.load(std::memory_order_relaxed);
        if (tl_frame_id != fnow)
        {
            tl_frame_id = fnow;
            tl_frame_started = false;
            tl_scene_done = 0u;
            tl_scene_skipped = false;
            tl_ui_session = false;
            tl_bb_draws = 0;
        }
        // Only the game's presentation targets are eligible for the
        // scene-first/UI-later split. UE5 Slate also has a dedicated
        // 4K BGRA8/RGBA8 UI target that receives only UI-shaped draws; those
        // draws all belong on the private UI layer.
        const int ti = target_index(tl_cur.handle);
        if (ti >= 0 && ti < 16)
        {
            // Keep the FIRST draw on each presentation target of the frame on the
            // game target: that is the scene composite. Every later draw - across
            // any number of bind sessions (HUD, blood bottle, skill icons) - is UI
            // and is redirected into the private UI RT, merged once per frame.
            // Per-target bit: with an internal rotating composite target the frame
            // can draw other 4K targets before this one, so a single frame-wide flag
            // would mistake this target's scene draw for UI.
            const unsigned tbit = 1u << (unsigned)ti;
            // A fullscreen 3-index scene composite / post pass is ALWAYS scene
            // once the luma probe says the scene is live. It must stay on the
            // game target even when the final 4K target receives several
            // fullscreen passes per frame (PBZ: ~4). Redirecting a later one
            // into the private UI RT would overwrite the neural frame with the
            // game's whole scene; only non-scene (UI) draws belong in the UI RT.
            if (scene_shape)
            {
                tl_scene_done |= tbit;
                tl_frame_started = true;
                if (g_scene_live.load(std::memory_order_relaxed))
                {
                    tl_scene_skipped = true;
                    return false;
                }
                // Scene colour is blank (compile/splash/loading screen): the first
                // target draw is the full-screen backdrop art, so let it fall
                // through into the private UI RT too.
            }
            else if (!(tl_scene_done & tbit))
            {
                // PBZ's in-game HUD target can receive a non-scene UI draw as
                // its very first draw of the frame. Do not consume the scene
                // slot for it - it must fall through into the private UI layer.
                tl_frame_started = true;
            }
        }
        else
        {
            // Dedicated UI target (UE5 Slate): once the whole-target cache
            // confirms, redirect every non-scene draw regardless of index/vertex
            // size (Slate batches can exceed 24 indices). Until then, only
            // UI-shaped draws are eligible.
            if (slate_cached)
            {
                if (scene_shape) return false;
            }
            else if (!ui_like) return false;
        }
        if (!tl_has_var && tl_orig_pipe != 0ull)
        {
            const unsigned long long vp = ensure_variant(tl_orig_pipe);
            if (vp != 0ull)
            {
                tl_var_pipe = vp;
                tl_has_var = true;
            }
        }
        if (!tl_has_var && tl_ui_session)
        {
            // A pipeline without an R8G8B8A8 variant cannot legally draw into
            // the private UI RT. Put the game target back and let this one draw
            // land there; leave a one-time trace so this is visible in logs.
            tl_in_api = true;
            restore_original_pipeline(cl);
            if (tl_orig_rtv_count > 0)
                cl->bind_render_targets_and_depth_stencil(tl_orig_rtv_count, tl_orig_rtvs, tl_orig_dsv);
            tl_in_api = false;
            tl_ui_session = false;
            static std::atomic<unsigned> miss_said{0};
            if (miss_said.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[180];
                snprintf(l, sizeof l,
                         "[UIP] UI8 variant missing for pipeline 0x%016llX; draw left on game target",
                         tl_orig_pipe);
                mgpu::diag::info(l);
            }
            return false;
        }
        if (!tl_has_var)
        {
            static std::atomic<unsigned> miss_said2{0};
            if (miss_said2.fetch_add(1u, std::memory_order_relaxed) < 6u)
            {
                char l[220];
                const unsigned sr = pipe_seen_reason(tl_orig_pipe);
                snprintf(l, sizeof l,
                         "[UIP] UI8 variant missing for pipeline 0x%016llX; UI draw not redirected (init_seen_reason=%u)",
                         tl_orig_pipe, sr);
                mgpu::diag::info(l);
            }
            return false;
        }
        ++tl_bb_draws;
        (void)scene_shape;
        const unsigned long long frame_now = g_frame.load(std::memory_order_relaxed);
        if (!tl_ui_session)
        {
            tl_in_api = true;
            cl->bind_render_targets_and_depth_stencil(1, &g_ui_rtv, reshade::api::resource_view{});
            if (!tl_variant_active && tl_var_pipe != 0ull)
            {
                cl->bind_pipeline(reshade::api::pipeline_stage::all_graphics,
                                  reshade::api::pipeline{ tl_var_pipe });
                tl_variant_active = true;
            }
            if (g_ui_epoch.exchange(frame_now, std::memory_order_acq_rel) != frame_now)
            {
                const float clear[4] = { 0.f, 0.f, 0.f, 0.f };
                cl->clear_render_target_view(g_ui_rtv, clear);
            }
            tl_clear_pending = false;
            tl_in_api = false;
            tl_ui_session = true;
            const unsigned long long n = g_redir_sessions.fetch_add(1, std::memory_order_relaxed) + 1ull;
            ++tl_sessions_epoch;
            if (n <= 3ull)
            {
                char l[260];
                snprintf(l, sizeof l, "[UIP] REDIRECT session #%llu f=%llu bb=0x%016llX -> ui=0x%016llX (R8G8B8A8 alpha8)",
                         n, g_frame.load(std::memory_order_relaxed), tl_cur.handle, g_ui_res.handle);
                mgpu::diag::info(l);
            }
        }
        else if (!tl_variant_active && tl_var_pipe != 0ull)
        {
            // The game bound another PSO while the UI RT is still the active
            // target (all UI draws share the session): re-apply its variant.
            tl_in_api = true;
            cl->bind_pipeline(reshade::api::pipeline_stage::all_graphics,
                              reshade::api::pipeline{ tl_var_pipe });
            tl_variant_active = true;
            tl_in_api = false;
        }
        // Every redirected UI draw must use the R-scaled viewport/scissor for
        // the private R UI RT. The game may have bound a fresh 4K viewport or
        // scissor since the previous draw; re-apply right before the draw.
        tl_in_api = true;
        apply_ui_viewport(cl);
        tl_in_api = false;
        g_redir_draws.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool scissor_is_full()
    {
        if (tl_scissor.right <= tl_scissor.left || tl_scissor.bottom <= tl_scissor.top)
            return false;
        return tl_scissor.left <= 0 && tl_scissor.top <= 0 &&
               tl_scissor.right >= (int)g_w && tl_scissor.bottom >= (int)g_h;
    }

    bool detail_draw(const char *kind, unsigned long long n, unsigned long long inst, bool ui_like)
    {
        if (!g_verbose.load(std::memory_order_relaxed)) return false;
        if (!g_log_frames.load(std::memory_order_relaxed)) return false;
        if (tl_cur.handle == 0) return false;
        const bool big4k = (tl_cur.w == g_w && tl_cur.h == g_h && tl_cur.fmt == 24u);
        if (!big4k && !ui_like && scissor_is_full()) return false;
        static thread_local unsigned long long detail_frame = ~0ull;
        static thread_local unsigned detail_count = 0u;
        const unsigned long long f = g_frame.load(std::memory_order_relaxed);
        if (detail_frame != f) { detail_frame = f; detail_count = 0u; }
        if (detail_count >= 500u) return false;
        ++detail_count;
        char l[340];
        char sz[32] = "-";
        if (tl_cur.handle == g_bb.load(std::memory_order_relaxed)) snprintf(sz, sizeof sz, " BB");
        snprintf(l, sizeof l,
            "[UIP] DRAW f=%llu rt=0x%016llX%s %ux%u fmt=%u %s n=%llu inst=%llu pipe=0x%016llX sc=(%d,%d)-(%d,%d)",
            g_frame.load(std::memory_order_relaxed), tl_cur.handle, sz,
            tl_cur.w, tl_cur.h, tl_cur.fmt, kind, n, inst, tl_pipe,
            (int)tl_scissor.left, (int)tl_scissor.top,
            (int)tl_scissor.right, (int)tl_scissor.bottom);
        mgpu::diag::info(l);
        return true;
    }

    void on_bind_pipeline(reshade::api::command_list *, reshade::api::pipeline_stage stages,
                          reshade::api::pipeline pipeline)
    {
        if (!g_on.load(std::memory_order_relaxed)) return;
        if (tl_in_api || tl_skip_var_events) return;
        tl_pipe = pipeline.handle;
        (void)stages;
        tl_orig_pipe = pipeline.handle;
        tl_var_pipe = 0ull;
        if (pipeline.handle != 0ull)
        {
            std::lock_guard<std::mutex> lk(g_var_cs);
            auto it = g_pipe_var.find(pipeline.handle);
            if (it != g_pipe_var.end()) tl_var_pipe = it->second;
        }
        tl_has_var = (tl_var_pipe != 0ull);
        tl_variant_active = false;   // ReShade just applied the game's original PSO
    }

    void on_bind_viewports(reshade::api::command_list *, uint32_t, uint32_t count,
                           const reshade::api::viewport *viewports)
    {
        if (!g_on.load(std::memory_order_relaxed)) return;
        if (tl_in_api) return;
        if (count != 0u && viewports != nullptr)
        {
            tl_viewport = viewports[0];
            tl_has_viewport = true;
        }
    }

    void on_bind_scissor_rects(reshade::api::command_list *, uint32_t, uint32_t count,
                               const reshade::api::rect *rects)
    {
        if (!g_on.load(std::memory_order_relaxed)) return;
        if (tl_in_api) return;
        if (count != 0u && rects != nullptr) tl_scissor = rects[0];
    }

    bool on_draw(reshade::api::command_list *cl, uint32_t vertex_count,
                 uint32_t instance_count, uint32_t, uint32_t)
    {
        const bool scene_shape = (vertex_count == 3u && scissor_is_full());
        const bool ui_like = (vertex_count <= 24u) && !scene_shape;
        maybe_redirect(cl, scene_shape, ui_like, ui_like, false);
        detail_draw("vtx", vertex_count, instance_count, ui_like);
        count_verts(vertex_count, instance_count, ui_like);
        return false;
    }

    bool on_draw_indexed(reshade::api::command_list *cl, uint32_t index_count,
                         uint32_t instance_count, uint32_t, int32_t, uint32_t)
    {
        if (!g_on.load(std::memory_order_relaxed)) return false;
        const bool scene_shape = (index_count == 3u && scissor_is_full());
        const bool ui_like = (index_count <= 24u) && !scene_shape;
        // Batched Slate draws on PBZ's internal 4K HUD target use hundreds of
        // indices with a full-screen scissor; 3D indexed passes are far larger
        // than 4096 indices, so treat <=4096 indexed non-scene draws as UI
        // evidence for final-target detection (redirection still follows the
        // target once it is cached, regardless of draw size).
        const bool tally_ui = !scene_shape && index_count <= 4096u;
        const bool big_ui = tally_ui && index_count > 24u;
        maybe_redirect(cl, scene_shape, ui_like, tally_ui, big_ui);
        detail_draw("idx", index_count, instance_count, ui_like);
        if (!g_verbose.load(std::memory_order_relaxed)) return false;
        g_draws.fetch_add(1, std::memory_order_relaxed);
        if (!g_first_draw.exchange(true, std::memory_order_relaxed))
            mgpu::diag::info("[UIP] first draw_indexed event seen");
        if (tl_cur.handle == 0) return false;
        tl_cur.draws += 1;
        if (index_count <= 24u) tl_cur.tiny += 1;
        tl_cur.indices += (unsigned long long)index_count * (instance_count ? instance_count : 1ull);
        return false;
    }

    void on_present(reshade::api::command_queue *, reshade::api::swapchain *swapchain,
                    const reshade::api::rect *, const reshade::api::rect *,
                    uint32_t, const reshade::api::rect *)
    {
        if (!g_on.load(std::memory_order_relaxed) || swapchain == nullptr) return;
        if (g_chain != nullptr &&
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) != g_chain)
            return;
        flush_tl();
        tl_ui_session = false;
        tl_bb_draws = 0;
        tl_scene_skipped = false;
        tl_frame_started = false;
        tl_frame_id = ~0ull;
        tl_variant_active = false;
        g_bb.store(swapchain->get_current_back_buffer().handle, std::memory_order_relaxed);
        cache_backbuffers(swapchain);
        finalize_slate_targets();
        cache_final_target(take_frame_final_target());
        const unsigned long long f = g_frame.fetch_add(1, std::memory_order_relaxed) + 1ull;
        if (!g_verbose.load(std::memory_order_relaxed)) return;
        g_log_frames.store((f % 300ull) == 0ull || (f % 300ull) == 1ull,
                           std::memory_order_relaxed);
        if (f > 0ull && (f % 300ull) == 0ull)
            report(f);
    }
}

void register_early_pipeline_hooks()
{
    if (g_early_registered) return;
    g_early_registered = true;
    g_capture_pipes.store(true, std::memory_order_relaxed);
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
}

void init(reshade::api::device *device, reshade::api::swapchain *swapchain,
          unsigned screen_w, unsigned screen_h)
{
    if (screen_w == 0 || screen_h == 0) return;
    g_w = screen_w; g_h = screen_h;
    g_dev = device;
    if (swapchain != nullptr)
        g_chain = reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native()));
    cache_backbuffers(swapchain);
    const bool probe_on = (mgpu::gpu1::ui_ini_read("UIProbe", 0) == 1);
    const bool redir_on = (mgpu::gpu1::ui_ini_read("UIRedirect", 0) == 1);
    if (!probe_on && !redir_on)
    {
        g_capture_pipes.store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_var_cs);
        g_pipe_def.clear();
        g_pipe_var.clear();
        g_pipe_seen.clear();
        return;
    }
    g_capture_pipes.store(true, std::memory_order_relaxed);
    if (g_on.exchange(true)) return;
    g_verbose.store(probe_on, std::memory_order_relaxed);
    if (!g_registered)
    {
        g_registered = true;
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::register_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
        reshade::register_event<reshade::addon_event::bind_scissor_rects>(on_bind_scissor_rects);
        reshade::register_event<reshade::addon_event::present>(on_present);
        if (!g_early_registered)
        {
            g_early_registered = true;
            reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
            reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
            reshade::register_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
        }
    }
    if (redir_on && g_dev != nullptr && !g_ui_ready)
    {
        g_redirect.store(true);
        bool ok = make_private_ui_rt(g_w, g_h, g_ui_res, g_ui_rtv);
        if (ok) { g_ui_w = g_w; g_ui_h = g_h; }
        g_ui_ready = ok;
        char l[240];
        if (ok)
            snprintf(l, sizeof l, "[UIP] UIREDIRECT READY: private UI RT 0x%016llX rtv=0x%016llX at %ux%u fmt=R8G8B8A8_UNORM (8-bit alpha)",
                     g_ui_res.handle, g_ui_rtv.handle, g_ui_w, g_ui_h);
        else
            snprintf(l, sizeof l, "[UIP] UIREDIRECT FAILED: could not create private UI RT at %ux%u", g_w, g_h);
        mgpu::diag::info(l);
    }
    if (probe_on)
    {
        char l[220];
        snprintf(l, sizeof l,
            "[UIP] UI PROBE ON (UIProbe=1): observe-only D3D12 bind/draw probe at %ux%u; "
            "reports every 300 presents, 2-frame epoch detail at each report boundary.", screen_w, screen_h);
        mgpu::diag::info(l);
    }
}

void shutdown()
{
    if (!g_registered && !g_early_registered) return;
    g_capture_pipes.store(false, std::memory_order_relaxed);
    if (g_early_registered)
    {
        g_early_registered = false;
        reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
    }
    if (g_registered)
    {
        g_registered = false;
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
        reshade::unregister_event<reshade::addon_event::draw>(on_draw);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::unregister_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
        reshade::unregister_event<reshade::addon_event::bind_scissor_rects>(on_bind_scissor_rects);
        reshade::unregister_event<reshade::addon_event::present>(on_present);
    }
    g_on.store(false);
}

bool on() { return g_on.load(std::memory_order_relaxed); }

void set_scene_live(bool live)
{
    g_scene_live.store(live, std::memory_order_relaxed);
}

void set_redirect_extent(unsigned w, unsigned h)
{
    if (!g_redirect.load(std::memory_order_relaxed) || g_dev == nullptr || w == 0 || h == 0) return;
    if (g_ui_ready && g_ui_w == w && g_ui_h == h) return;
    reshade::api::resource nr{};
    reshade::api::resource_view nv{};
    if (!make_private_ui_rt(w, h, nr, nv))
    {
        char l[180];
        snprintf(l, sizeof l, "[UIP] UIREDIRECT EXTENT FAILED: %ux%u", w, h);
        mgpu::diag::warn(l);
        return;
    }
    // Keep the old resources alive: GPU 0 command lists from frames already
    // recorded may still reference them. They are released with the device.
    if (g_ui_res.handle != 0) g_ui_retired.push_back(g_ui_res);
    if (g_ui_rtv.handle != 0) g_ui_rtv_retired.push_back(g_ui_rtv);
    g_ui_res = nr;
    g_ui_rtv = nv;
    g_ui_w = w;
    g_ui_h = h;
    g_ui_ready = true;
    g_ui_epoch.store(~0ull, std::memory_order_relaxed);   // clear on first redirected draw
    char l[260];
    snprintf(l, sizeof l,
             "[UIP] UIREDIRECT EXTENT: private UI RT recreated at %ux%u (pre-SR R, NOT 4K; old 4K RT retained)",
             g_ui_w, g_ui_h);
    mgpu::diag::info(l);
}

void *redirect_texture()
{
    if (!g_redirect.load(std::memory_order_relaxed) || !g_ui_ready) return nullptr;
    if (g_ui_res.handle == 0) return nullptr;
    return reinterpret_cast<void *>(static_cast<uintptr_t>(g_ui_res.handle));
}
}   // namespace mgpu::ui_probe

