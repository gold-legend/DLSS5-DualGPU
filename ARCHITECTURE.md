# MGPU Prism 2.6（Dual-GPU-DLSS-5-china-FG）架构说明

## 一、定位

2.6 是写入式双 NVIDIA 显卡骨架：GPU0 负责游戏渲染，GPU1 负责 DLSS-NR、自建超分、细节抬升与最终 Present。神经结果不回传 GPU0，不依赖游戏原生光线追踪或 AI 降噪。

## 二、主数据流

```text
GPU0 游戏渲染
  ├─ R 颜色（低分辨率）
  ├─ Depth
  ├─ Motion Vectors
  ├─ JitterOffset
  └─ HDR / flags / Reactive / Transparency mask
        │ 共享堆 + copy queue + fence 跨卡传递
        ▼
GPU1 副卡
  ├─ Canonical Resolve
  │    ├─ NR / ratio 输入：Canonical 稳定 R
  │    ├─ can_raw[ii]：本帧原始抖动 R，供 SR 使用
  │    ├─ 深度 / MV 门控、运动衰减、抖动相位修复
  │    └─ 单共享 Canonical 历史 can_hist[0]
  ├─ DLSS-NR（RR 与光栅 Canonical 通道均保留时域历史）
  ├─ 自建 SR（吃 can_raw[ii] + 原始 JitterOffset + Depth/MV/Exposure/HDR）
  ├─ 残差抬升 / Prism Finish / NRLook
  └─ 4K Present → 显示器
```

## 三、关键契约

1. **SR 必须吃原始抖动 R**：`can_raw[ii]` 保存本帧原始抖动 R，恢复游戏原始 `JitterOffset`；将零抖动 Canonical R 喂给 SR 会丢失多帧亚像素重建，画面变糊。
2. **NR 必须保留时域历史**：RR 通道与光栅 Canonical 通道取消每帧 `DLSSNR.Reset=1`；每帧重置会把 NR 变成纯空间滤波，导致风动树叶闪烁。
3. **Canonical 双输入**：NR / ratio 吃 Canonical 稳定 R（去抖动、共享历史、双边自适应对齐）；SR 吃 `can_raw[ii]` + 原始 `JitterOffset`。
4. **抖动相位修复**：有历史时在 `+j/-j` 中选更匹配历史者，无历史时中心平均。
5. **微动 MV 归零**：Canonical 与 NR 引导 MV 对 `<0.25 px/frame` 微动向量归零，避免静止地板双线性重采样振荡。
6. **1.5 帧 NR 节奏**：`NRCadence=6`，3 帧固定循环为 2 次全量 NR + 1 次复用，平均 1.5 帧一次完整神经求值；每 2 帧、每 3 帧模式均失败。
7. **神经结果不回传**：复用帧只影响当前显示输出，不把重投影结果写回神经网络历史。

## 四、NGX 加载代理

- 仅在 `LoadLibrary` / `GetModuleHandle` 边界拦截 `nvngx` 与 `_nvngx`；
- 不劫持 `nvngx_dlss`，不劫持真实 provider 自身加载；
- 按 provider 与句柄路由到真实 NGX；
- 保留 calibrator 抓取、PreSR skip、MVEC / PreColor 钩子；
- 目前实现 D3D12 / ReShade 层钩子，不把 UE5 作为 NGX 代理成立的前提。

## 五、UE5 半桥梁 UI

- `src/ui_probe.cpp` 识别 4K、支持 alpha、每帧至少 2 个 UI draw、且不接收全屏 scene composite 的专用 UI target；
- 连续确认 4 帧后将所有非 scene draw（含超过 24 个 index 的 Slate 合批）重定向到私有 `R8G8B8A8` UI RT；
- 《影之刃零》UI 与场景共用 3 个轮换 4K `fmt24` 目标，因此走 `FINAL TARGET` 路径；有独立 Slate RT 的 UE5 游戏走 `[UESLATE]` 路径；
- 不依赖 UE5 版本私有函数偏移。

## 六、主要源码

| 文件 | 作用 |
|---|---|
| `src/gpu1_context.cpp` | 双卡上下文、Canonical Resolve、NR / SR 调度、引导 MV、对焦与稳定逻辑 |
| `src/ui_probe.cpp` | `[UIP][UESLATE]` 整目标 Slate UI 捕获与 `FINAL TARGET` 路径 |
| `src/ngx_loader.cpp` | NGX 加载代理 |
| `src/panel_simple.cpp` / `src/poverlay.cpp` | 菜单与叠加层（标题 `MGPU Prism 2.6`） |
| `src/dllmain.cpp` | ReShade / D3D12 入口与初始化 |
| `configs/phantom-blade-zero.ini` | 影之刃零 2.6 4K 配置快照 |