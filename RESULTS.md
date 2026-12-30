# MGPU Prism 2.6 实测与验收边界

## 测试环境

| 项目 | 记录 |
|---|---|
| 系统 | Windows 11 |
| 渲染卡 | NVIDIA RTX 3070 Ti（GPU0） |
| 神经卡 | NVIDIA RTX 5060 Ti（GPU1） |
| 输出 | 3840×2160，D3D12 |
| 节奏 | 1.5 帧，`NRCadence=6`（2 次全量 NR + 1 次复用） |
| NR 路径 | 光栅 Canonical 通道 + RR 通道，均保留 NR 时域历史 |
| SR | 自建 SR 吃 `can_raw` 原始抖动 R + 原始 `JitterOffset` |
| UI | `[UIP][UESLATE]` 整目标 Slate UI 重定向 + `FINAL TARGET` 路径 |
| 验收游戏 | 《影之刃零》（PBZ）、《白银之城》4K |

## 已验证结论

- 《影之刃零》2.6 光栅 Canonical 与 RR 通道 4K 实机运行；
- 《白银之城》同步 2.6 DLL 并在自身配置下 4K 实机运行；
- 双输入解决“Canonical 稳定但 SR 变糊”的矛盾；
- 保留 NR 时域历史后，风动树叶闪烁显著改善；
- 每 2 帧、每 3 帧 NR 节奏均失败，1.5 帧模式成功；
- NGX 加载代理与 UE5 半桥梁 UI 钩子工作正常，`UIProbe=0`。

## 已知边界

- 地面静止区域仍可能有轻微 NR 沸腾。这不是算法失效或骨架失败，而是全程依赖 AI 推理、出现 bug 时只能回退并收紧功能的已知取舍；
- 2K 及以下分辨率未验证；
- 仅实现 UE 5 / D3D12 路径，未制作虚幻 5 以外的钩子；
- 运行包不分发 NVIDIA DLL 或模型。