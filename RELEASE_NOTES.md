# MGPU Prism 2.6（Dual-GPU-DLSS-5-china-FG 2.6）

**双 NVIDIA 显卡 PreSR / NGX 代理 / UE5 半桥梁 UI 骨架 —— 写入式低开销方案。**

开发周期 3 个月，超过 2000 小时高强度开发；审查并推理 GitHub 上 100 多个相关项目；全程依靠 AI 生成代码与文本，每一步用真机日志验证。当前版本已在《影之刃零》和《白银之城》4K 实机运行，画质媲美原生 4K NR。

## 核心突破

- **1.5 帧 NR 节奏（`NRCadence=6`）**：每 3 帧 2 次全量 NR + 1 次复用；每 2 帧与每 3 帧均失败；
- **Canonical 双输入**：NR / ratio 吃 Canonical 稳定 R；SR 吃 `can_raw` 原始抖动 R 并恢复原始 `JitterOffset`；
- **NR 时域历史保留**：RR 通道与光栅 Canonical 通道均取消每帧 `DLSSNR.Reset=1`；
- **Canonical 抖动相位修复**与 `<0.25 px/frame` 微动 MV 归零；
- **NGX 加载代理**：仅拦截 `nvngx` / `_nvngx`，按 provider 与句柄路由到真实 NGX；
- **UE5 半桥梁 UI**：`[UESLATE]` 整目标重定向 + `FINAL TARGET` 兼容路径；
- **写入式部署**：不同于“大力喜鹊”类方案，性能开销最低，画质媲美原生 4K NR；代价是首次需要 AI 辅助写入游戏目录。

## 注意事项

- 当前仅实现 UE5 / D3D12 路径，未制作虚幻 5 引擎以外的钩子；
- 其他游戏需要 AI 帮助写入、配置与校准；
- 2K 及以下分辨率未验证，参数只按 4K 标定；
- 地面静止区域轻微 NR 沸腾属于当前已知画质边界，不代表算法失效；
- 不包含 NVIDIA DLL 或模型，需自备 `mgpu/nvngx_dlssnr.dll` 与支持 add-on 的 ReShade。

完整说明见仓库主页 [README.md](https://github.com/gold-legend/Dual-GPU-DLSS-5-china-FG#readme)。