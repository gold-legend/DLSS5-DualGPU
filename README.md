# Dual-GPU-DLSS-5-china-FG 2.6（MGPU Prism 2.6）

**双 NVIDIA 显卡 PreSR / NGX 代理 / UE5 半桥梁 UI 骨架 —— 写入式低开销方案**

> GPU0 负责游戏渲染，GPU1 独立完成 DLSS-NR、自建超分、细节抬升与最终呈现。
> 神经画面不回传 GPU0，不依赖游戏原生光线追踪或 AI 降噪，不削弱 NR 强度与风格效果。

**开发周期 3 个月，超过 2000 小时高强度开发。** 期间审查并推理了 GitHub 上 100 多个相关项目，全程依靠 AI 生成代码与文本，并坚持每一步实机日志验证。当前版本已在《影之刃零》和《白银之城》4K 实机运行；完整骨架、已知边界与 1.5 帧闪烁修复方法见下方专文。

---

## 2026-12-31 白银之城运行包与实测（先看这里）

- **完整运行包（GitHub Release 附件）**：`MGPU-Prism-SilverPalace-20261231-Full-Runtime.zip`，514,629,630 字节（约 490.8 MB），286 entries，SHA-256 `AB4A3E19A2A542926006F5C5A96128004B95BEB47BC93B91E247E3C4B7BCDAEA`；包内 DLL SHA-256 `9EEEFD3DC3AF18DCA2E8CEBA3EFB7EF114688F88495810C88E658B61E6D7003B`。下载入口：[Releases](https://github.com/gold-legend/DLSS5-DualGPU/releases/latest)。
- **帧率默认值修复（2026-12-31 更新）**：包内 `mgpu.ini` 与各游戏配置默认 `PresentVsync=0`、`FrameCap=0`，桥接输出不再走 `Present(1,0)`；源码默认值同步改为 `PresentVsync=0`。此前 `PresentVsync=1` 在 165Hz 显示器上会把呈现对齐到 4 个刷新周期 24.24 ms（41.25 fps），容易被误判为 40 帧锁。需要防撕裂时可手动把 `PresentVsync` 改回 1。
- **本次实测角色**：RTX 5060 Ti 负责《白银之城》游戏渲染与输入；**RTX 3070 Ti 负责桥接 / DLSS-NR / 自建 SR / Prism Finish / 4K 显示输出**（以 `mgpu/last_launch.ini` 为准，与旧文档中《影之刃零》的卡序相反）。
- **配置**：4K 输出 3840×2160，`NRCadence=6`（1.5 帧模式），`C15AntiFlicker=0`，`C15AutoFallback=0`，`PresentVsync=0`，`FrameCap=0`，`Finish=1`，`PreSR=1`，`UIRedirect=1`，`MVec=3`，`Present=nr`。
- **3070 Ti 日志实测（2026-12-31 01:27–01:36，94 条 `[PACE]` 采样，非独立 benchmark）**：
  - GPU1 total：27.75–31.74 ms，P50 29.95 ms；末段 20 条稳定在 28.87–29.47 ms；
  - eval 26.30–30.65 ms（P50 28.90），其中 nrngx 9.04–21.78 ms、自建 SR 3.26–4.91 ms、unpack 0.97–1.63 ms；
  - `present p50` 末段 31.54–34.60 ms（P50 32.16 ms，约 29–32 fps，典型约 31 fps）；`present p90` 末段 33.32–41.54 ms；
  - `[SEAL] lat` 443 条：P50 57.96 ms，P90 71.86 ms，最大 88.69 ms；
  - `PRESENT-GAP` 14665 条（含启动/加载停顿）：P50 33.2 ms，P90 38.4 ms，最大 960.3 ms；日志中另有单次 `[R167] GATE SLOW wait=472.8ms`。
- **1.5 帧闪烁**：完整帧与复用帧必须执行同一套逐像素后处理；二次元皮肤 pass 漏在复用帧执行是已修复的闪烁根因。**不要用 `C15AntiFlicker=1` 长期强制每帧完整 NR 伪装修复**。完整排查与给 AI 的修改指令见 [WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md](WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md)。

---

## 这个项目解决什么问题

绝大多数双卡 / 外置 NR 方案依赖以下一条或多条：

- 游戏原生光线追踪或 Ray Reconstruction 已输出干净 4K 画面；
- 游戏自身仍有可用的原生 DLSS SR；
- 只做“复用上一帧神经编辑量”，没有真正解决 R 域 NR 的时域稳定问题；
- 需要大量运行时注入、钩子或后台常驻推理，开销高、兼容面窄。

本项目走的是另一条路线：**在 UE5 / D3D12 层把双卡 PreSR 骨架写入游戏目录**，由 GPU1 承担 NR、自建 SR 与时域稳定。它不要求游戏开启光追、不要求游戏有原生 AI 降噪，也不把 GPU0 的原生超分当成副卡超分的替代品。

### 与“大力喜鹊”的区别

- 不同于“大力喜鹊”类实现，本项目属于**写入式**方案；
- **性能开销最低**：跨卡只传渲染所需输入，神经结果不回传游戏卡；
- **画质媲美原生 4K NR**，同时保留副卡卸载带来的性能收益；
- **代价**：需要把 DLL、配置与 UI 钩子写入游戏目录，首次安装需要 AI 辅助定位文件路径与参数；
- **适合谁**：有双 NVIDIA 显卡、希望不开启光追也能获得稳定 4K NR 画面、并愿意按游戏目录做一次写入式安装的玩家与开发者。

---

## 发布状态

| 项目 | 状态 |
|---|---|
| 《影之刃零》（PBZ）2.6 | 4K 实机验证通过 |
| 《白银之城》2.6 | 4K 实机运行验证 |
| 光栅模式 Canonical 通道 | 已启用，保留 NR 时域历史 |
| RR（Ray Reconstruction）通道 | 已启用，保留 NR 时域历史 |
| 1.5 帧 NR 节奏 | 已验证成功；跨游戏闪烁修复方法见 [WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md](WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md) |
| 每 2 帧 / 每 3 帧 NR 节奏 | 多次推理与实机验证均失败，已放弃 |
| UE5 半桥梁 UI 钩子 | 已实现：`[UESLATE]` 整目标重定向 + `FINAL TARGET` 兼容路径 |
| UE5 以外的引擎钩子 | 未制作 |
| 2K 及以下分辨率 | 未验证，参数只按 4K 标定 |

> 当前骨架已经完整，其他 UE5/D3D12 游戏可以复用，但需要 AI 辅助完成写入、配置和实机校准。未制作虚幻 5 引擎以外的钩子。

---

## 核心功能

- **双卡 PreSR 链路**：GPU0 渲染，GPU1 执行 R 域 DLSS-NR、自建超分与输出；
- **Canonical 双输入**：NR / ratio 读取 Canonical 稳定 R，SR 读取 `can_raw` 原始抖动 R 并恢复原始 `JitterOffset`；
- **RR + 光栅双通道**：RR 通道与光栅 Canonical 通道均保留 NR 时域历史；
- **Canonical 抖动相位修复**：有历史时在 `+j/-j` 中匹配历史，无历史时中心平均；
- **微动 MV 归零**：Canonical 与 NR 引导 MV 对 `<0.25 px/frame` 微动向量归零，并按合成帧数缩放阈值；
- **1.5 帧 NR 节奏**：`NRCadence=6`，每 3 帧固定循环为 2 次全量 NR + 1 次复用，平均 1.5 帧一次完整神经求值；
- **自建 SR 输入契约**：SR 接收原始抖动 R、真实深度、MV、曝光、HDR/flags、reset、quality/preset 与 Reactive/Transparency mask；
- **NGX 加载代理**：在 `LoadLibrary` / `GetModuleHandle` 边界拦截 `nvngx` 与 `_nvngx`，不劫持 `nvngx_dlss` 与真实 provider 自身；
- **UE5 半桥梁 UI**：识别独立 4K Slate RT 后整目标重定向所有非 scene draw；共用目标游戏走 `FINAL TARGET` 路径；
- **写入式部署**：DLL、配置与着色器直接写入游戏目录，不依赖外部常驻服务。

---

## 整体流程

```text
GPU0 游戏渲染
  ├─ R 颜色（低分辨率）
  ├─ Depth
  ├─ Motion Vectors
  ├─ JitterOffset
  └─ HDR / flags / Reactive / Transparency mask
        │
        │  共享堆 + copy queue + fence 跨卡传递
        ▼
GPU1 副卡
  ├─ Canonical Resolve
  │    ├─ NR / ratio 输入：Canonical 稳定 R
  │    ├─ 保存 can_raw[ii]：本帧原始抖动 R（给 SR）
  │    ├─ 深度 / MV 门控、运动衰减、抖动相位修复
  │    └─ 单共享 Canonical 历史 can_hist[0]
  │
  ├─ DLSS-NR（保留时域历史，不做每帧 Reset）
  │    └─ NR 引导 MV 对静止微动向零吸附
  │         （阈值 = 0.25 px × 合成帧数）
  │
  ├─ 自建 SR
  │    └─ 吃 can_raw[ii] + 原始 JitterOffset + Depth/MV/Exposure/HDR
  │
  ├─ 残差抬升 / Prism Finish / 细节保留
  └─ 4K Present → 显示器
```

关键点：

1. **神经画面不回传 GPU0**，GPU0 不运行原生 DLSS/RR 来替代副卡超分；
2. **R 域 NR 与自建 SR 都在 GPU1 完成**，两卡不存在同帧竞争；
3. **SR 必须吃原始抖动 R**：喂零抖动 Canonical 图会丢失多帧亚像素重建，画面变糊；
4. **NR 必须保留时域历史**：每帧强制重置会把 NR 变成纯空间滤波，导致树叶闪烁；
5. **复用帧不污染 NGX 历史**：1.5 帧复用帧只用于显示输出，不把重投影结果写回神经网络历史。

---

## 突破思路与卡点解决

### 1. 2 帧 / 3 帧节奏全部失败，最终 1.5 帧成功

这是整个项目最重要的节奏突破之一。

- **每 2 帧、每 3 帧模式**经过多轮推理和实机测试均失败：要么副卡负载与呈现节奏错位，要么帧间历史对齐变差，要么闪烁/拖影无法收敛；
- 最终改为 **1.5 帧节奏**：3 帧固定循环为“2 次全量 NR + 1 次复用”，平均 1.5 帧一次 NR；
- 该节奏既避免每帧全量 NR 的负载与时间错位，也避免 2/3 帧模式的长间隔跳变；
- 配置：`NRCadence=6`、`Passes=1`。

**结论：不要继续在每 2 帧或每 3 帧上反复调参，直接使用 1.5 帧骨架。**

### 2. 不能依赖光追或 AI 降噪

项目早期在 RR 通道上得到过完美画面，但那本质上是游戏原生 Ray Reconstruction 已经完成了降噪，不能代表普通光栅游戏。用户目标明确：**让任何玩家在《影之刃零》光栅画面上也能看到稳定 NR**。

因此项目没有走“把 RR 通道逻辑搬到光栅”的捷径，而是重新设计：

- Canonical 稳定 R 输入；
- NR 时域历史保留；
- MV 引导微动吸附；
- 自建 SR 的原始抖动输入；
- 深度、MV、运动衰减与历史门控。

### 3. Canonical 双输入：解决“稳定”和“锐度”互相打架

曾经出现过两难：

- 把零抖动的 Canonical R 同时喂给 NR 和 SR：地板稳定了，但 SR 失去子像素抖动，多帧 4K 重建退化，画面变糊；
- 把原始抖动 R 直接喂给 NR：SR 锐度正常，但 NR 历史在静止地板上反复重采样，出现沸腾与闪烁。

最终方案是**双输入**：

```text
NR / ratio  ← Canonical 稳定 R（去抖动、共享历史、双边自适应对齐）
SR          ← can_raw[ii]（本帧原始抖动 R）+ 原始 JitterOffset
```

这一步同时保住了 NR 的时域稳定与 SR 的多帧锐度，是 2.6 的核心。

### 4. NR 时域历史：不能一刀切重置

为了压住 Canonical 下的残余沸腾，曾经试过“Canonical 活跃时每帧 `DLSSNR.Reset=1`”：

- 沸腾被压住了；
- 但 NR 变成纯空间滤波，风动树叶出现明显闪烁；
- 1.5 帧模式下闪烁次数变少，进一步证明问题出在**全量 NR 帧被重新空间滤波**，而不是复用帧。

修改：

- RR 通道取消每帧重置 NR 历史；
- 光栅 Canonical 通道同样保留 NR 时域历史；
- 用 Canonical 抖动相位修复与微动 MV 归零来压住残余闪烁，而不是重置网络。

### 5. MV 引导阈值必须按合成帧数缩放

曾经把静态地板问题归因于 Canonical 历史权重不够高，把静态权重从 0.90 提到 0.97 —— **实测没有用，收不住**。

重新核对日志后发现：

- 日志 `[MGPU][R87] MVEC FRAME ALIGNMENT` 显示约 20% 的 NR 评估 elapsed 为 2 或 3；
- 1.5 帧模式下 NR 引导 MV 来自 `compose_motion` 的**多帧合成 MV**；
- 旧引导着色器固定用 `0.25 R px` 判断微动，对 2 帧合成 MV 实际等价于只归零 `<0.125 px/帧`；
- 静态地板上约 20% 的帧漏过吸附，NR 历史继续轻微重采样，形成残余的沸腾。

最终修复：

```text
snap = 0.25 × max(gSnap, 1.0)
gSnap = mgpu::reuse::compose_motion_frames()
if (dot(v, v) < snap * snap) v = 0;
```

**结论：残余静态地板闪烁优先检查 MV 引导的合成帧阈值，而不是继续提高历史权重。**

### 6. NGX 加载代理：只在正确边界拦截

双卡链路需要接管 NGX 加载，但不能破坏游戏与 Streamline 的调用：

- 只代理 `nvngx` / `_nvngx`；
- 不劫持 `nvngx_dlss`，也不劫持真实 provider 自身加载；
- 按 provider 与句柄路由到真实 NGX；
- 保留 calibrator 抓取、PreSR skip、MVEC / PreColor 钩子；
- 目前实现 D3D12 / ReShade 层钩子，不把 UE5 作为 NGX 代理成立的前提。

### 7. UE5 UI 半桥梁：不追求完美适配所有游戏

项目目标不是写一个依赖某个 UE5 版本私有偏移的“完美 UI 钩子”，而是**搭一半桥梁，剩下一半交给 AI 重建**：

- 自动识别 4K、支持 alpha、每帧至少 2 个 UI draw、且不接收全屏 scene composite 的专用 UI target；
- 连续确认 4 帧后，把该目标所有非 scene draw（含超过 24 个 index 的 Slate 合批）重定向到私有 `R8G8B8A8` UI RT；
- 不依赖 UE5 版本私有地址；
- 《影之刃零》UI 与场景共用 3 个轮换 4K 目标，因此走 `FINAL TARGET` 路径；有独立 Slate RT 的 UE5 游戏会自动走 `[UESLATE]` 路径。

---

## 正确的路与需要避开的坑

| 方向 | 结果 / 结论 |
|---|---|
| GPU0 原生 DLSS/RR 替代副卡 SR | 错误：违背双卡骨架目标，必须保留副卡自建 SR + NR |
| 依赖游戏光追 / AI 降噪 | 错误：大多数游戏没有，且掩盖了真正的时域稳定问题 |
| 把零抖动 Canonical R 喂给 SR | 错误：画面变糊，SR 必须吃 `can_raw` 原始抖动 R |
| 合成抖动写回 `sr_base` | 错误：会导致黑屏 |
| `JitterComp=1` | 错误：会折叠 MVec，导致黑屏 |
| Canonical 每帧 `DLSSNR.Reset=1` | 错误：压住沸腾但引发树叶闪烁 |
| 把 Canonical 静态历史权重提到 0.97 | 无效：收不住残余沸腾，根因在 MV 引导合成帧阈值 |
| 4~32 px 宽松运动衰减 | 错误：导致拖影 |
| 降低 NR 强度 / 关闭二次元 / 关闭 NRLook 来藏问题 | 错误：不解决根因，且破坏玩家可见效果 |
| 每 2 帧 / 每 3 帧 NR 节奏 | 失败：最终用 1.5 帧成功 |
| 只做“复用上一帧神经编辑量” | 不完整：无法替代真实时域稳定 |
| 依赖 UE5 私有函数偏移做 UI | 不采用：使用 ReShade / D3D12 层整目标重定向 |
| 只换 DLL 不换 `mgpu.ini` | 错误：配置不匹配会掩盖或制造画面问题 |
| 以截图判断沸腾 / 闪烁 | 不可靠：沸腾在静止画面肉眼可见但静态截图抓不到，必须看实时与日志 |

---

## 关于地面轻微沸腾的说明

当前 NR 画面在地面静止区域可能仍有**轻微沸腾**。这不是算法失效，也不代表整条双卡骨架失败。

原因是整个项目全程依赖 AI 生成文本与代码，AI 推理存在误差；出现新 bug 时，作者只能选择**回退并收紧部分功能**，避免“功能越多、bug 越多、开发周期越长”。因此这是一个经过取舍的已知画质边界：

- 核心链路、双输入、1.5 帧节奏、UI 钩子和写入式部署都已成立；
- 残余轻微沸腾属于时域稳定算法的收尾精度问题，不影响骨架完整性与功能正确性；
- 后续优化应沿着“日志 + 实时肉眼 + 单变量验证”继续，而不是推翻现有骨架或削弱 NR 效果。

---

## 开发过程

- **3 个月，超过 2000 小时高强度开发**；
- 审查、推理了 GitHub 上 **100 多个相关项目**（双卡桥接、DLSS-NR、Prism、Lumenite、OptiScaler、NGX 代理、UE5 UI 捕获等）；
- **全程依靠 AI 生成代码与文本**，每一步都用真机日志验证；
- 采用严格的工程纪律：
  - 改动前保留 `.bak` 备份；
  - 每次只改一个变量；
  - 出问题优先回退到可复现基线；
  - 关键结论必须能被日志或实机证伪；
  - 不以“截图看起来没问题”代替运行时可观测指标。

最终在《影之刃零》和《白银之城》上 4K 实机运行达到预期。

---

## 给其他作者的推理建议

如果你准备继续推进双显卡 PreSR 骨架，建议按下面的顺序做，而不是从零重新猜：

1. **先保住已验证骨架，再改算法**：先让 1.5 帧节奏、Canonical 双输入、保留 NR 历史、自建 SR 输入契约全部跑通，再做画质优化。
2. **把数据流写成契约**：每个纹理/缓冲区喂给谁、抖动归谁、历史归谁、是否允许跨卡回传，先用文档和日志固定下来。
3. **日志优先于调参**：重点观察 `[MGPU][PreSR][CANON] stats`、`[NRS][GUIDE] state`、`[MGPU][R87] MVEC FRAME ALIGNMENT`、`[UIP][UESLATE]`、`REDIRECT`、`FINAL TARGET`。
4. **区分两类问题**：
   - 输入/历史不对齐 → 先修数据契约；
   - 算法误差 → 再调稳定器或时域参数。
5. **不要用权重掩盖结构问题**：历史权重 0.97 已经证明无效；先查 MV 合成帧数、elapsed、引导匹配状态。
6. **不要把每帧重置当万能药**：重置能压沸腾但破坏时域历史，树叶闪烁就是反例。
7. **不要一次叠加多个未验证改动**：每个 bug 只改一个变量，确认后再推进；失败方向要写进文档，避免后来者重复。
8. **把 AI 当推理助手，不要当结论来源**：AI 可以快速生成实现与假设，但必须用真机日志、计数器、逐帧数据证伪。
9. **以 4K 实机为准**：2K 或非 4K 参数没有标定，不要把 4K 阈值直接外推到其他分辨率。
10. **给其他游戏适配时先做最小验证**：确认 NGX 代理边界、R 域输入、Depth/MV/Jitter、UI 路径与节奏，再写配置。

---

## 注意事项

- **仅实现 UE5 / D3D12 路径**，未制作虚幻 5 引擎以外的钩子；
- **其他游戏需要 AI 帮助安装与写入**：写入式部署需要把 DLL、`mgpu.ini`、ReShade 配置与着色器放到正确目录，并做参数校准；
- **需要双 NVIDIA 显卡**，建议 GPU0 渲染、GPU1 负责 NR/超分/呈现；
- **二进制与模型分发说明**：源码仓库本身不包含 NVIDIA DLL 或模型；但 2026-12-31 的《白银之城》完整运行包 Release 附件已包含从本机合法安装提取的 `mgpu/nvngx_dlssnr.dll`、`_p1.dll`、`nr_model/` 等运行文件，仅用于该游戏实机验证，第三方权利归 NVIDIA 及原权利人，详见 `THIRD_PARTY.md` 与 `licenses/`。自行从源码构建使用时，仍需自备并放到 `mgpu/nvngx_dlssnr.dll`；
- **需要支持 add-on 的 64 位 ReShade（Direct3D 12）**；
- **不要随意修改 `mgpu.ini` 中的关键参数**：`PreSR=1`、`UIRedirect=1`、`UIProbe=0`、`Passes=1`、`NRCadence=6`、`NRScale=0.50`、`NRPreset1=0`、`NRPreset2=1`；
- **回退优先**：出现异常时先回退 DLL 与 `mgpu.ini` 备份，并保留 `ReShade.log`；
- **不要用降低 NR 强度、关闭二次元、关闭 NRLook 来掩盖问题**；
- **地面轻微沸腾属于已知边界**，不要因此推翻骨架或盲目叠加功能；
- 源码与运行包发布前请确认 `THIRD_PARTY.md`、`LICENSE`、`licenses/` 完整，且不包含私人路径、游戏文件或日志。

---

## 快速开始

1. 备份游戏目录现有的 `mgpu.ini`、`ReShade2.ini` 与旧 DLL；
2. 安装支持 add-on 的 64 位 ReShade（Direct3D 12）；
3. 把运行包文件复制到 `PBZ.exe` 所在目录（保持目录结构）；
4. 将自备的 `nvngx_dlssnr.dll` 放到 `PBZ.exe 所在目录/mgpu/`；
5. 启动游戏（建议用副卡作为渲染适配器）：

```powershell
PBZ.exe -graphicsadapter=1
```

6. 检查 `ReShade.log`：
   - `[MGPU Bridge] ... UIREDIRECT READY`
   - `[MGPU][PreSR][CANON] stats ... jitter=... depth=... mv=... hist=...`
   - RR 与 Canonical 通道均保留 NR 时域历史（没有每帧 NR reset）

---

## 当前 PBZ 2.6 关键配置

```ini
PreSR=1
UIRedirect=1
UIProbe=0
Passes=1
NRCadence=6
NRScale=0.50
NRScale1=0.30
NRScale2=0.30
NRScale3=0.30
NRPreset1=0
NRPreset2=1
PrismCarry=0
PrismX1=0
Present=nr
JitterComp=0
JitterFallback=zero
MVec=3
Depth=1
DepthInverted=1
MVLowRes=1
Finish=1
FinishAnime=1
NRLookStrength=2.0
NRUplift=1
NRUpliftMode=1
NRLookMode=1
NRRQuality=1
```

---

## 文档与发布包

- [WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md](WORKFLOW_AND_15F_FLICKER_AI_GUIDE.md)：双卡骨架、工作流程、算法、3070 Ti 运行数据与 1.5 帧闪烁 AI 修复指南
- [ARCHITECTURE.md](ARCHITECTURE.md)：架构与模块边界
- [PARAMETERS_AND_ALGORITHMS.md](PARAMETERS_AND_ALGORITHMS.md)：参数与算法说明
- [INSTALL.md](INSTALL.md)：安装步骤
- [RESULTS.md](RESULTS.md)：实机结果与验证边界
- [THIRD_PARTY.md](THIRD_PARTY.md)：第三方项目与许可说明
- [LICENSE](LICENSE)

> 免责声明：本项目为个人研究与实机验证版本，不隶属于 NVIDIA、游戏开发商或发行商。源码仓库不包含 NVIDIA 二进制或模型；《白银之城》Release 附件为便于实机复现，包含从本机合法安装提取的第三方运行库与模型（详见 `THIRD_PARTY.md` 与 `licenses/`）。请遵守第三方许可与当地法律法规。