// OpenDLSS-NR (Vulkan compute on GPU0 / RTX 5060 Ti) bridge for the GPU0 pre-SR NR pass.
// Included inside gpu1_context.cpp's anonymous namespace before local_nr.inc's functions.
#ifndef MGPU_VK_NR_PATH_INC
#define MGPU_VK_NR_PATH_INC

struct vk_nr_state
{
    bool tried = false;
    bool ready = false;
    HMODULE dll = nullptr;
    int (*init_fn)(const wchar_t *, const wchar_t *, uint32_t, uint32_t, uint32_t, uint32_t,
                   uint64_t, uint64_t, uint64_t, uint64_t) = nullptr;
    int (*submit_fn)(uint32_t, float, float, float, float, float) = nullptr;
    void (*shutdown_fn)() = nullptr;
    const char *(*device_fn)() = nullptr;
    const char *(*error_fn)() = nullptr;

    ID3D12Resource *in_buf = nullptr;
    ID3D12Resource *out_buf = nullptr;
    HANDLE in_handle = nullptr;
    HANDLE out_handle = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 buf_bytes = 0;
    std::wstring root;
    int last_rc = 0;
};

static vk_nr_state &vknr_state()
{
    static vk_nr_state v;
    return v;
}

static std::wstring vknr_exe_dir()
{
    wchar_t path[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    std::wstring s(path, path + n);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : s.substr(0, slash);
}

static HRESULT vknr_make_shared_buf(ID3D12Device *dev, UINT64 bytes, ID3D12Resource **out, HANDLE *handle)
{
    if (dev == nullptr || out == nullptr || handle == nullptr) return E_INVALIDARG;
    *out = nullptr;
    *handle = nullptr;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc = {1, 0};
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &bd,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out));
    if (SUCCEEDED(hr)) hr = dev->CreateSharedHandle(*out, nullptr, GENERIC_ALL, nullptr, handle);
    if (FAILED(hr))
    {
        if (*out != nullptr) { (*out)->Release(); *out = nullptr; }
        if (*handle != nullptr) { CloseHandle(*handle); *handle = nullptr; }
    }
    return hr;
}

static void vknr_release_resources(vk_nr_state &v)
{
    if (v.shutdown_fn != nullptr) { v.shutdown_fn(); v.shutdown_fn = nullptr; }
    if (v.in_buf != nullptr) { v.in_buf->Release(); v.in_buf = nullptr; }
    if (v.out_buf != nullptr) { v.out_buf->Release(); v.out_buf = nullptr; }
    if (v.in_handle != nullptr) { CloseHandle(v.in_handle); v.in_handle = nullptr; }
    if (v.out_handle != nullptr) { CloseHandle(v.out_handle); v.out_handle = nullptr; }
    v.ready = false;
    v.width = v.height = 0;
    v.buf_bytes = 0;
    v.format = DXGI_FORMAT_UNKNOWN;
}

static bool vknr_ensure(stream_state &s, ID3D12Resource *color, char *line, size_t cap)
{
    vk_nr_state &v = vknr_state();
    if (color == nullptr || s.gdev == nullptr) return false;
    const D3D12_RESOURCE_DESC td = color->GetDesc();
    if (v.ready && v.width == (UINT)td.Width && v.height == td.Height && v.format == td.Format)
        return true;
    if (v.ready || v.tried) vknr_release_resources(v);
    v.tried = true;
    v.width = (UINT)td.Width;
    v.height = td.Height;
    v.format = td.Format;
    if (v.format != DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR unsupported input format=%d %ux%u", (int)v.format, v.width, v.height);
        mgpu::diag::error(line);
        return false;
    }
    UINT rows = 0; UINT64 row_bytes = 0; UINT64 total = 0;
    s.gdev->GetCopyableFootprints(&td, 0, 1, 0, &v.fp, &rows, &row_bytes, &total);
    v.fp.Offset = 0;
    v.buf_bytes = (total + 65535ull) & ~65535ull;
    if (v.buf_bytes < (UINT64)v.fp.Footprint.RowPitch * v.height)
        v.buf_bytes = ((UINT64)v.fp.Footprint.RowPitch * v.height + 65535ull) & ~65535ull;
    HRESULT hr = vknr_make_shared_buf(s.gdev, v.buf_bytes, &v.in_buf, &v.in_handle);
    if (SUCCEEDED(hr)) hr = vknr_make_shared_buf(s.gdev, v.buf_bytes, &v.out_buf, &v.out_handle);
    if (FAILED(hr))
    {
        snprintf(line, cap, "[MGPU][B1] VK NR shared buffer create failed hr=0x%08X bytes=%llu",
                 (unsigned)hr, (unsigned long long)v.buf_bytes);
        mgpu::diag::error(line);
        vknr_release_resources(v);
        return false;
    }
    v.root = vknr_exe_dir();
    const std::wstring dll_path = v.root + L"\\mgpu\\vk_nr.dll";
    if (v.dll == nullptr) v.dll = LoadLibraryW(dll_path.c_str());
    if (v.dll == nullptr)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR DLL load failed err=%lu path=%ls", GetLastError(), dll_path.c_str());
        mgpu::diag::error(line);
        vknr_release_resources(v);
        return false;
    }
    if (v.init_fn == nullptr) v.init_fn = (decltype(v.init_fn))GetProcAddress(v.dll, "vknr_init");
    if (v.submit_fn == nullptr) v.submit_fn = (decltype(v.submit_fn))GetProcAddress(v.dll, "vknr_submit");
    if (v.shutdown_fn == nullptr) v.shutdown_fn = (decltype(v.shutdown_fn))GetProcAddress(v.dll, "vknr_shutdown");
    if (v.device_fn == nullptr) v.device_fn = (decltype(v.device_fn))GetProcAddress(v.dll, "vknr_device_name");
    if (v.error_fn == nullptr) v.error_fn = (decltype(v.error_fn))GetProcAddress(v.dll, "vknr_last_error");
    if (v.init_fn == nullptr || v.submit_fn == nullptr)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR DLL missing exports path=%ls", dll_path.c_str());
        mgpu::diag::error(line);
        vknr_release_resources(v);
        return false;
    }
    const std::wstring model_dir = v.root + L"\\mgpu\\nr_model";
    const std::wstring shader_dir = v.root + L"\\mgpu\\vk\\shaders";
    v.last_rc = v.init_fn(model_dir.c_str(), shader_dir.c_str(), v.width, v.height,
                          (uint32_t)v.fp.Footprint.RowPitch, (uint32_t)v.fp.Footprint.RowPitch,
                          (uint64_t)(uintptr_t)v.in_handle, (uint64_t)(uintptr_t)v.out_handle,
                          (uint64_t)v.buf_bytes, (uint64_t)v.buf_bytes);
    if (v.last_rc != 0)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR init failed rc=%d err=%s", v.last_rc,
                 v.error_fn ? v.error_fn() : "");
        mgpu::diag::error(line);
        // Keep DLL/state for a later retry after resolution changes, but do not use it now.
        if (v.shutdown_fn != nullptr) { v.shutdown_fn(); v.shutdown_fn = nullptr; }
        if (v.in_buf != nullptr) { v.in_buf->Release(); v.in_buf = nullptr; }
        if (v.out_buf != nullptr) { v.out_buf->Release(); v.out_buf = nullptr; }
        if (v.in_handle != nullptr) { CloseHandle(v.in_handle); v.in_handle = nullptr; }
        if (v.out_handle != nullptr) { CloseHandle(v.out_handle); v.out_handle = nullptr; }
        return false;
    }
    v.ready = true;
    snprintf(line, cap, "[MGPU][B1] VK NR ready device=%s in=%ux%u rowPitch=%u bytes=%llu model=%ls",
             v.device_fn ? v.device_fn() : "?", v.width, v.height, v.fp.Footprint.RowPitch,
             (unsigned long long)v.buf_bytes, model_dir.c_str());
    mgpu::diag::info(line);
    return true;
}

struct vk_nr_pending
{
    bool active = false;
    unsigned long long fi = 0;
    UINT64 slot_off = 0;
    ID3D12Resource *output = nullptr;
    unsigned answer_w = 0;
    unsigned answer_h = 0;
    float style = 0.0f;
    float local_tone = 0.0f;
    float local_structure = 0.0f;
    float auto_mask = 0.0f;
    float skin_structure = 0.0f;
};

static vk_nr_pending &vknr_pending()
{
    static vk_nr_pending p;
    return p;
}

// Record color -> shared input buffer and submit the private queue with a GPU
// wait on m.ninput, but do NOT wait on the CPU here: m.ninput is signaled by
// the game queue at PRESENT, after stream_on_finish_effects returns.
static bool vknr_pre_submit(stream_state &s, stream_state &m, ID3D12Resource *color,
                            ID3D12Resource *output, UINT64 slot_off, unsigned answer_w,
                            unsigned answer_h, unsigned long long fi, float style,
                            float local_tone, float local_structure, float auto_mask,
                            float skin_structure, char *line, size_t cap)
{
    vk_nr_state &v = vknr_state();
    if (!vknr_ensure(s, color, line, cap)) return false;
    if (!v.ready || v.submit_fn == nullptr) return false;
    vk_nr_pending &p = vknr_pending();
    if (p.active)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR pending f=%llu still active at f=%llu", p.fi, fi);
        mgpu::diag::error(line);
        return false;
    }

    barrier(m.nl, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = color;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = v.in_buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = v.fp;
    m.nl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(m.nl, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    HRESULT hr = m.nl->Close();
    if (SUCCEEDED(hr)) hr = m.nq->Wait(m.ninput, (UINT64)fi);
    if (SUCCEEDED(hr))
    {
        ID3D12CommandList *const lists[1] = {m.nl};
        m.nq->ExecuteCommandLists(1, lists);
        ++m.nf_value;
        hr = m.nq->Signal(m.nf, m.nf_value);
    }
    if (FAILED(hr))
    {
        snprintf(line, cap, "[MGPU][B1] VK NR pre-submit failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        return false;
    }

    p.active = true;
    p.fi = fi;
    p.slot_off = slot_off;
    p.output = output;
    p.answer_w = answer_w;
    p.answer_h = answer_h;
    p.style = style;
    p.local_tone = local_tone;
    p.local_structure = local_structure;
    p.auto_mask = auto_mask;
    p.skin_structure = skin_structure;
    return true;
}

// Called at PRESENT after m.ninput has been signaled. The pre-submit chain can
// now run; wait for it, run the synchronous Vulkan graph on GPU0, copy the
// result into the answer ring, and finally signal s.gfence for GPU1.
static bool vknr_finish_pending(stream_state &s, stream_state &m, unsigned long long fi)
{
    vk_nr_pending &p = vknr_pending();
    if (!p.active || p.fi != fi) return true;
    vk_nr_state &v = vknr_state();
    LARGE_INTEGER t0{}, t1{}, t2{}, t3{};
    QueryPerformanceCounter(&t0);

    HRESULT hr = S_OK;
    if (m.nf->GetCompletedValue() < m.nf_value)
    {
        hr = m.nf->SetEventOnCompletion(m.nf_value, m.nev);
        if (SUCCEEDED(hr) && WaitForSingleObject(m.nev, 5000) != WAIT_OBJECT_0) hr = E_FAIL;
    }
    if (FAILED(hr))
    {
        char line[260];
        snprintf(line, sizeof line, "[MGPU][B1] VK NR pre fence wait failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        p.active = false;
        return false;
    }
    QueryPerformanceCounter(&t1);

    v.last_rc = v.submit_fn((uint32_t)fi, p.style, p.local_tone, p.local_structure,
                            p.auto_mask, p.skin_structure);
    if (v.last_rc != 0)
    {
        char line[300];
        snprintf(line, sizeof line, "[MGPU][B1] VK NR submit failed f=%llu rc=%d err=%s", fi, v.last_rc,
                 v.error_fn ? v.error_fn() : "");
        mgpu::diag::error(line);
        m.nr_ok = false;
        p.active = false;
        return false;
    }
    QueryPerformanceCounter(&t2);

    hr = m.na->Reset();
    if (SUCCEEDED(hr)) hr = m.nl->Reset(m.na, nullptr);
    if (FAILED(hr))
    {
        char line[260];
        snprintf(line, sizeof line, "[MGPU][B1] VK NR post reset failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        p.active = false;
        return false;
    }

    barrier(m.nl, p.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION isrc{}, idst{};
    isrc.pResource = v.out_buf;
    isrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    isrc.PlacedFootprint = v.fp;
    idst.pResource = p.output;
    idst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    idst.SubresourceIndex = 0;
    m.nl->CopyTextureRegion(&idst, 0, 0, 0, &isrc, nullptr);
    barrier(m.nl, p.output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);

    D3D12_TEXTURE_COPY_LOCATION cs{}, cd{};
    cs.pResource = p.output;
    cs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    cs.SubresourceIndex = 0;
    cd.pResource = s.gxfer;
    cd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    cd.PlacedFootprint = s.local_nr_fp;
    cd.PlacedFootprint.Offset = p.slot_off + s.local_nr_off;
    cd.PlacedFootprint.Footprint.Width = p.answer_w;
    cd.PlacedFootprint.Footprint.Height = p.answer_h;
    const D3D12_BOX answer_box{0u, 0u, 0u, p.answer_w, p.answer_h, 1u};
    m.nl->CopyTextureRegion(&cd, 0, 0, 0, &cs, &answer_box);
    barrier(m.nl, p.output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    hr = m.nl->Close();
    if (SUCCEEDED(hr))
    {
        ID3D12CommandList *const lists[1] = {m.nl};
        m.nq->ExecuteCommandLists(1, lists);
        ++m.nf_value;
        hr = m.nq->Signal(m.nf, m.nf_value);
    }
    if (SUCCEEDED(hr)) hr = m.nq->Signal(s.gfence, (UINT64)fi);
    if (FAILED(hr))
    {
        char line[300];
        snprintf(line, sizeof line, "[MGPU][B1] VK NR post submit failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        p.active = false;
        return false;
    }

    QueryPerformanceCounter(&t3);
    static LARGE_INTEGER freq{};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    const double wait_ms = 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
    const double vk_ms = 1000.0 * (double)(t2.QuadPart - t1.QuadPart) / (double)freq.QuadPart;
    const double post_ms = 1000.0 * (double)(t3.QuadPart - t2.QuadPart) / (double)freq.QuadPart;
    if (fi <= 2ull || fi % 120ull == 0ull)
    {
        char line[400];
        snprintf(line, sizeof line,
                 "[MGPU][B1] VK NR done f=%llu waitPre=%.2fms vk=%.2fms post=%.2fms total=%.2fms",
                 fi, wait_ms, vk_ms, post_ms, wait_ms + vk_ms + post_ms);
        mgpu::diag::info(line);
    }
    p.active = false;
    return true;
}

// Record input copy, flush the private queue to the GPU, run Vulkan synchronously on GPU0,
// then record the output-buffer -> output-texture copy back into m.nl.
static bool vknr_run(stream_state &s, stream_state &m, ID3D12Resource *color, ID3D12Resource *output,
                     unsigned long long fi, float style, float local_tone, float local_structure,
                     float auto_mask, float skin_structure, char *line, size_t cap)
{
    vk_nr_state &v = vknr_state();
    if (!vknr_ensure(s, color, line, cap)) return false;
    if (!v.ready || v.submit_fn == nullptr) return false;

    // 1) color texture -> shared input buffer.
    barrier(m.nl, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = color;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = v.in_buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = v.fp;
    m.nl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(m.nl, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // 2) Finish the pre-NR submission so the shared input buffer is definitely written.
    HRESULT hr = m.nl->Close();
    if (SUCCEEDED(hr)) hr = m.nq->Wait(m.ninput, (UINT64)fi);
    if (SUCCEEDED(hr))
    {
        ID3D12CommandList *const lists[1] = {m.nl};
        m.nq->ExecuteCommandLists(1, lists);
        ++m.nf_value;
        hr = m.nq->Signal(m.nf, m.nf_value);
    }
    if (SUCCEEDED(hr))
    {
        if (m.nf->GetCompletedValue() < m.nf_value)
        {
            hr = m.nf->SetEventOnCompletion(m.nf_value, m.nev);
            if (SUCCEEDED(hr) && WaitForSingleObject(m.nev, 2000) != WAIT_OBJECT_0) hr = E_FAIL;
        }
    }
    if (FAILED(hr))
    {
        snprintf(line, cap, "[MGPU][B1] VK NR pre-submit failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        return false;
    }
    hr = m.na->Reset();
    if (SUCCEEDED(hr)) hr = m.nl->Reset(m.na, nullptr);
    if (FAILED(hr))
    {
        snprintf(line, cap, "[MGPU][B1] VK NR command list reset failed f=%llu hr=0x%08X", fi, (unsigned)hr);
        mgpu::diag::error(line);
        m.nr_ok = false;
        return false;
    }

    // 3) Synchronous Vulkan graph run on the 5060 Ti.
    v.last_rc = v.submit_fn((uint32_t)fi, style, local_tone, local_structure, auto_mask, skin_structure);
    if (v.last_rc != 0)
    {
        snprintf(line, cap, "[MGPU][B1] VK NR submit failed f=%llu rc=%d err=%s", fi, v.last_rc,
                 v.error_fn ? v.error_fn() : "");
        mgpu::diag::error(line);
        m.nr_ok = false;
        return false;
    }

    // 4) shared output buffer -> NR output texture (UAV state expected by the rest of B1).
    barrier(m.nl, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION isrc{}, idst{};
    isrc.pResource = v.out_buf;
    isrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    isrc.PlacedFootprint = v.fp;
    idst.pResource = output;
    idst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    idst.SubresourceIndex = 0;
    m.nl->CopyTextureRegion(&idst, 0, 0, 0, &isrc, nullptr);
    barrier(m.nl, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return true;
}

#endif // MGPU_VK_NR_PATH_INC