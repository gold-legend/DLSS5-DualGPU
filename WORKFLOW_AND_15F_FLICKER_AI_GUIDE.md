# 双卡项目骨架、工作流程、算法与 1.5 帧闪烁 AI 修复指南

> 本文是 2026-12-31 的白银之城实机版本说明。目标是让接手项目的 AI/开发者先看懂数据流和约束，再改代码，避免把已验证骨架改坏。

---

## 1. 双卡骨架：谁做什么

| 角色 | 负责内容 | 不负责 |
|---|---|---|
| 游戏卡（GPU0 / 当前白银之城为 RTX 5060 Ti） | UE5 光栅化、Depth、MV、Color、Jitter、HDR/flags、Reactive/Transparency mask、UI | 不运行副卡 DLSS-NR，不把神经结果回传 |
| 副卡 / Bridge（GPU1 / 当前白银之城为 RTX 3070 Ti） | 跨卡接收输入、Canonical Resolve、DLSS-NR、自建 SR、Prism Carry/Ratio 复用、Prism Finish、细节抬升、4K Present/显示输出 | 不替换成单卡 OptiScaler 方案，不依赖游戏原生光追或 AI 降噪 |

当前白银之城实机角色来自 `mgpu/last_launch.ini`：

```ini
GameAdapterLuid=0x00000000-0x5445F736       ; RTX 5060 Ti
BridgeAdapterLuid=0x00000000-0x543478C4     ; RTX 3070 Ti
BridgeAdapterName=NVIDIA GeForce RTX 3070 Ti
DisplayAdapterLuid=0x00000000-0x543478C4
DisplayOnBridge=1
SelectionRule=exclusion (luid != swapchain game luid) + software filter
```

注意：仓库旧文档曾按《影之刃零》的 3070 Ti 渲染 / 5060 Ti 副卡口径书写；白银之城这次实测是反过来的。发布数据前必须先读 `last_launch.ini`，不要拿错角色。

---

## 2. 启动与注入工作流程

```text
游戏启动（D3D12 / ReShade）
  └─ 加载 mgpu_bridge.addon64（以 nvngx.dll_mgpu_bridge.addon64 部署）
       ├─ 拦截 LoadLibrary / GetModuleHandle 的 nvngx / _nvngx 边界
       ├─ 代理 NGX provider：保留真实 NGX 路由、calibrator 抓取、PreSR skip、MVEC/PreColor 钩子
       ├─ 按 last_launch.ini / 适配器 LUID 选择游戏卡与桥接卡
       ├─ 创建共享堆 + copy queue + fence，建立跨卡传输
       ├─ 拦截游戏输出：Color / Depth / MV / Jitter / Exposure / HDR flags / Reactive / Transparency / UI
       └─ 在 GPU1 运行神经链路，并把 4K 结果 Present 到桥接卡输出（DcompOverlay 可选）
```

### 2.1 输入契约（Canonical 双输入）

- **NR / ratio 输入**：Canonical 稳定 R（去抖动、与历史对齐的共享图像）→ 喂给 DLSS-NR / Prism ratio。
- **SR 输入**：`can_raw[ii]` 本帧原始抖动 R + 原始 `JitterOffset` → 喂给自建 SR。
- **辅助输入**：真实 Depth、Motion Vectors、Exposure、HDR/flags、Reset、quality/preset、Reactive/Transparency mask。
- **UI**：必须从 GPU0 超分前直接拦截进入 NR 链路；不得拿超分后的 4K 成品帧充当 UI 输入。

硬约束：

1. 神经画面不回传 GPU0，不用 GPU0 原生 DLSS/RR 替代副卡 NR/SR。
2. SR 必须吃原始抖动 R；喂零抖动 Canonical 会丢失多帧亚像素重建，画面变糊。
3. NR 必须保留时域历史；每帧强制 `Reset` 会把 NR 变成空间滤波，树叶和皮肤会闪。
4. 复用帧只用于显示输出，不把复用帧的重投影结果写回 NGX 神经网络历史。

### 2.2 1.5 帧循环（NRCadence=6）

3 个合成帧固定循环：

```text
帧 0：完整 NR 求值 + 自建 SR + Finish
帧 1：完整 NR 求值 + 自建 SR + Finish
帧 2：复用上一帧 NR 结果（ratio / Carry），做运动重投影与后处理，不再跑完整 NR 求值
```

平均 1.5 帧一次完整神经求值。日志中对应：

```text
[MGPU][NRCADENCE][15] full=120 reuse=60 skip=0 | gnow=... anchor=... phase=... action=...
```

`NRCadence` 是节奏配置，`Passes=1` 为单遍。复活帧不是“省掉画质”，而是复用上一帧已求出的 R 域神经结果，再按当前帧 MV/Depth 做重投影与合成。

---

## 3. 核心算法清单

### 3.1 Canonical Resolve 与抖动相位

- 维护单共享 Canonical 历史 `can_hist[0]`。
- 有历史时，在 `+j/-j` 抖动相位中匹配历史；无历史时做中心平均。
- 以深度、MV 做门控和运动衰减；对 `<0.25 px/frame` 微动向量归零，避免静止区域反复重采样。
- 子像素微动阈值按合成帧数缩放：

```text
snap = 0.25 * max(compose_motion_frames(), 1.0)
if (dot(v, v) < snap * snap) v = 0;
```

### 3.2 DLSS-NR（R 域）

- 在 GPU1 运行，保留真实时域历史（不做每帧 Reset）。
- 使用 Canonical 稳定 R 与 NR 引导 MV（对微动归零）。
- 不得通过降低 NR 强度、关闭自建 SR、削弱 NR 风格效果来换帧率。

### 3.3 自建 SR（R 域 → 4K）

- 接收 `can_raw` 原始抖动 R、原始 Jitter、真实 Depth/MV/Exposure/HDR flags/Reset/quality preset、Reactive/Transparency mask。
- 输出 4K R 域结果；与 Prism Finish / 细节抬升衔接。

### 3.4 Prism Carry / Ratio（1.5 帧复用帧）

- 复用帧使用上一完整帧的 NR 结果，结合当前帧运动向量做重投影。
- 复用帧必须执行与完整帧同等的逐像素后处理（见第 4 节，二次元皮肤回滚必须在复用帧补跑）。
- 复用稳定度与深度遮挡容差：
  - `ReuseGuardMaxDropped`
  - `ReuseDepthTol`
  - `ReuseSteady`
- 这些参数由独立“1.5 帧”页面实时调整，必须幂等可逆。

### 3.5 Prism Finish / 二次元 / 细节抬升

- 二次元只作用于肤色/脸部皮肤范围（Cb/Cr 肤色范围 + 亮度/通道差），不做全局高饱和分支。
- 皮肤遮罩不能严到让开关失效；也不能放进全局高饱和分支导致场景染色。
- Prism Finish 与二次元开关必须可实时切换。

### 3.6 NGX 代理与 UE5 UI 半桥梁

- NGX 代理只拦截 `nvngx` / `_nvngx` 的模块加载边界；不劫持 `nvngx_dlss` 与真实 provider 自身。
- 保留 calibrator 抓取、PreSR skip、MVEC/PreColor 钩子与双卡桥接。
- UE5 UI 半桥梁：
  - 独立 4K Slate RT：连续识别后把非 scene draw 重定向到私有 UI RT；
  - 共用目标游戏（如《影之刃零》）：走 `FINAL TARGET` 路径；
  - 当前实现位于 D3D12/ReShade 层，不依赖 UE5 私有偏移；UE5 以外引擎钩子未实现。

---

## 4. 1.5 帧模式闪烁：根因分类与 AI 修复方法

> 原则：先判断是“完整帧/复用帧不一致”，再判断“复用输入或旧数据”，最后才调保护参数。不要用 `C15AntiFlicker=1` 长期强制每帧完整 NR 来伪装修复，那会把 1.5 帧退化成 1.0 帧并抵消提速。

### 4.1 闪烁分类

| 现象 | 优先检查 |
|---|---|
| 开二次元后疯狂闪，关掉就好 | 复用帧是否漏跑 `presr_anime_pass`；完整帧和复用帧的皮肤遮罩/回滚是否完全一致 |
| 开 1.5 帧后物体边缘抖 | 复用帧输入是否用了当前帧的错误输入；Depth/MV 是否与复用历史对齐；深度遮挡容差是否过松/过紧 |
| 静止地面/墙面闪 | MV 引导是否归零；`snap` 是否按合成帧数缩放；Canonical 历史相位匹配是否正常 |
| 1.5 帧打开但帧数不涨 | 先查 `C15AntiFlicker` 是否把复用覆盖掉；查 `NRCADENCE` 的 full/reuse 计数；不要先怀疑 GPU 性能 |
| 偶发跳变/长停顿 | 查 `PRESENT-GAP`、`[R167] GATE SLOW`、backlog、`cq_fb`，区分渲染/同步卡顿和画质闪烁 |
| 单帧截图看起来正常但实机闪 | 正常：闪烁/沸腾是时域现象，必须看连续实时画面 + 日志，不可用单张截图下结论 |

### 4.2 硬性原则：完整帧 / 复用帧后处理必须对称

任何逐像素效果（尤其二次元皮肤检测/回滚、Prism Finish、Look 相关处理）在两条路径必须调用同一函数、同一阈值、同一输入类型：

```text
完整帧路径：NR → SR → ratio/lift → presr_anime_pass(...) → RQ/SR → Finish → Present
复用帧路径：ratio15 复用合成 → presr_anime_pass(...) → RQ/SR → Finish → Present
```

此前二次元 + 1.5 帧闪烁的根因：完整帧走了二次元回滚，复用帧在 `ratio15_cfg` 合成后漏掉同一个 `presr_anime_pass`，相邻显示帧一张被处理、一张没被处理 → 皮肤疯狂闪烁。修复方式不是调低阈值，而是在复用帧同一位置补跑同一 pass。

### 4.3 AI 修改时的标准检查顺序

1. **只改一个变量并先备份**：保存 `.bak_日期_原因`，确保可回退。
2. **核对当前运行链路**：读游戏目录 `mgpu/last_launch.ini`、`ReShade.log`，确认游戏卡/桥接卡、`NRCadence`、`C15*`、当前 DLL 哈希；链路不认识先不要改。
3. **查 `[NRCADENCE][15]`**：full / reuse / skip 是否按 2:1 前进；`skip` 增加说明节奏被阻断。
4. **查完整帧/复用帧是否对称**：在 `gpu1_context.cpp` 搜索 `presr_anime_pass`、`ratio15_cfg`，确认复用帧和完整帧在同一阶段调用；不要只改其中一条。
5. **检查复用输入**：复用帧是否使用上一完整帧 NR 结果 + 当前帧 MV/Depth，是否错误混合当前帧半成品或上一轮旧纹理；纹理是否被提前覆盖/未 barrier。
6. **检查旧数据寿命**：ring buffer 槽位是否被下一帧覆盖，fence 是否等到；`ReuseGuardMaxDropped` 是否允许复用已失效帧。
7. **再调稳定参数**：`ReuseGuardMaxDropped`、`ReuseDepthTol`、`ReuseSteady` 每次只动一个，以实时画面 + 日志验证，不叠参数。
8. **二次元只作用于皮肤**：改动前确认 `prism_finish.cpp` 只有肤色检测分支；不要恢复全局高饱和分支，也不要把肤色阈值收紧到开关失效。
9. **编译与哈希校验**：重建 `build-release/mgpu_bridge.addon64`，记录 SHA-256；部署到游戏目录前确认游戏已退出（DLL 被占用时替换不会生效）。
10. **实时验证**：打开 1.5 帧后确认帧数确实上涨（`[NRCADENCE][15]` 有 reuse 且 present 间隔下降）；打开二次元确认皮肤稳定、场景不被全局染色；最后检查无白线、黑屏、UI 丢失。

### 4.4 可用的 1.5 帧实时开关（独立页面）

| 开关 | 作用 | 注意 |
|---|---|---|
| 1.5 帧模式 | 切换 `NRCadence=1`(每帧完整 NR / 1.0x) 与 `NRCadence=6`(每 3 帧 2 次完整 NR + 1 次复用 / 1.5x) | 打开 1.5 帧会自动关闭去闪烁覆盖，避免“开了却不提速” |
| 去闪烁 | `C15AntiFlicker=1`，强制每帧完整 NR、跳过复用 | 仅作为定位工具；它是退化到 1.0 帧，不是修复 |
| 自动回退 | `C15AutoFallback=1` | 根据回退阈值临时禁用复用；先确认不会掩盖后处理不一致 |
| 回退阈值 | 复用失败率门限 | 调整前先看 `[NRCADENCE][15]` 与 `ReuseGuardMaxDropped` |
| 深度遮挡容差 | `ReuseDepthTol` | 过松会拖影，过紧会频繁回退导致节奏抖动 |
| 复用稳定度 | `ReuseSteady` | 实时改变复用门槛，逐项记录 |
| 保存本游戏配置 | 写回当前游戏 `mgpu.ini` | 确认稳定后再保存 |
| 恢复默认 | 恢复 1.5 帧默认值 | 失败可回退基线 |

当前白银之城配置：`NRCadence=6`、`C15AntiFlicker=0`、`C15AutoFallback=0`、`ReuseGuardMaxDropped=0.10`、`ReuseDepthTol=0.05`、`ReuseSteady=0.00`。

### 4.5 AI 修复完成定义（验收）

- 1.5 帧开启时 `full:reuse ≈ 2:1`，帧数相对 1.0 帧确实上涨；
- 开/关二次元时皮肤与场景都无新增闪烁；复用帧与完整帧视觉一致；
- 连续实机画面（非静态截图）无白线、黑屏、UI 丢失、明显拖影；
- 日志无异常 `GATE SLOW` 恶化、无持续 backlog / `cq_fb` 增长；
- 任何修复都没有靠降低 NR 强度、关闭自建 SR、关闭风格效果或长期开启去闪烁来实现。

---

## 5. 当前白银之城 3070 Ti 运行数据（日志口径）

- 采样时间：2026-12-31 01:27–01:36（《白银之城》4K，当前完整运行包配置）
- 角色：RTX 5060 Ti 跑游戏与输入；**RTX 3070 Ti 跑桥接 / DLSS-NR / 自建 SR / Prism Finish / Present**
- 输出：3840×2160；`NRCadence=6`（1.5 帧模式）
- 数据来源：`SilverPalace\Binaries\Win64\ReShade.log` 的 `[PACE]`、`[SEAL]`、`[PRESENT-GAP]` 行；不是独立基准测试，未做脱离游戏场景的标准 benchmark，不能把范围值说成精确平均。

### 5.1 3070 Ti 侧耗时（`[PACE]`，共 94 条采样）

| 指标 | 最小值 | 中位数 P50 | P90 | 最大值 |
|---|---:|---:|---:|---:|
| GPU1 total | 27.75 ms | 29.95 ms | 31.46 ms | 31.74 ms |
| eval | 26.30 ms | 28.90 ms | 30.37 ms | 30.65 ms |
| nrngx | 9.04 ms | 13.93 ms | 19.93 ms | 21.78 ms |
| 自建 SR | 3.26 ms | 3.38 ms | 3.92 ms | 4.91 ms |
| unpack | 0.97 ms | 1.03 ms | 1.14 ms | 1.63 ms |

稳定末段（最后 20 条 `[PACE]`）：GPU1 total 28.87–29.47 ms，P50 29.22 ms。

### 5.2 呈现帧间隔与帧数

| 指标 | 结果 |
|---|---|
| `present p50`（最后 20 条） | 31.54–34.60 ms，P50 32.16 ms |
| 对应帧数（按 p50 换算） | 约 29–32 fps，典型约 31 fps |
| `present p90`（最后 20 条） | 33.32–41.54 ms，P50 34.33 ms |
| `PRESENT-GAP`（14665 条，含加载/启动停顿） | P50 33.2 ms，P90 38.4 ms，最大 960.3 ms |
| `[SEAL] lat`（443 条） | P50 57.96 ms，P90 71.86 ms，最大 88.69 ms |

已知日志中的单次长停顿：`[R167] GATE SLOW ... wait=472.8ms`（启动/加载阶段出现一次），因此最大 `PRESENT-GAP` 960.3 ms 不能当作正常游戏帧间隔。

> 说明：以上是《白银之城》1.5 帧模式当前实机日志的实测范围，不能与《影之刃零》旧口径混写；也不能外推成所有 UE5 游戏或 2K 分辨率的性能承诺。

---

## 6. 白银之城完整运行包（2026-12-31）

文件名：`MGPU-Prism-SilverPalace-20261231-Full-Runtime.zip`

- 大小：514,629,630 字节（约 490.8 MB，286 entries）
- SHA-256：`AB4A3E19A2A542926006F5C5A96128004B95BEB47BC93B91E247E3C4B7BCDAEA`
- 包内 DLL SHA-256：`9EEEFD3DC3AF18DCA2E8CEBA3EFB7EF114688F88495810C88E658B61E6D7003B`
- 包含：最新 `mgpu_bridge.addon64`（含二次元复用帧修复与 1.5 帧页面）、白银之城 `mgpu.ini`、`configs/silver-palace.ini`、全部中文面板配置、`panel_simple.txt`、`mgpu_panel.ini`、`mgpu_finish_grade.ini`、`gpu1.ini`、ReShade 配置、`MFGAdaUnlock.ini`、`d3d12.dll`、`D3D12/`、`033-runtime/`、`reshade-shaders/`、完整 `mgpu/`（含 `nvngx_dlssnr.dll`、`_p1.dll`、`nr_model/`、`vk_nr.dll` 与 PTX/SPIR-V）、`licenses/`、`README.txt`、`SHA256SUMS.txt`。

GitHub 仓库按 `.gitignore` 不提交构建产物与二进制（`build*/`、`*.addon64`、`*.dll`）；490 MB 压缩包也不直接提交到普通 Git（单文件上限 100 MB），而是作为 GitHub Release 附件发布。完整可运行文件以 Release 附件与包内 `SHA256SUMS.txt` 为准。

---

## 7. 发布前检查清单

- [ ] 仓库名、分支、README 与 Release 说明一致；
- [ ] 不包含私人路径、游戏本体文件、运行日志或真实令牌；
- [ ] 运行包已做 SHA-256 校验并作为 Release 附件上传；
- [ ] 说明中明确区分“日志实测范围”和“独立 benchmark”；
- [ ] 明确标注 1.5 帧去闪烁是定位工具而非真正修复；
- [ ] 明确标注已知边界：地面轻微沸腾、2K 未验证、UE5 以外引擎钩子未实现。
