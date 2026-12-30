# MGPU Prism 2.6 算法与参数清单

## 一、版本标识

| 项目 | 值 |
|---|---|
| 发布名 | Dual-GPU-DLSS-5-china-FG 2.6（MGPU Prism 2.6） |
| 验证平台 | Windows 11、双 NVIDIA 显卡、D3D12、3840×2160 |
| 实机验证 | 《影之刃零》（PBZ）、《白银之城》4K |
| 运行配置快照 | `configs/phantom-blade-zero.ini`、`mgpu.ini` |
| 2.6 运行 DLL | `nvngx.dll_mgpu_bridge.addon64`，`2207232` 字节，SHA-256 `DEE4032CEB0EBBDFD4D3F39941DBDEDD5923C657FFC5C4AA2D8FC9DB29F4B429` |
| 菜单标题 | `MGPU Prism 2.6` |

## 二、核心算法

1. **1.5 帧 NR 节奏（`NRCadence=6`）**：每 3 帧固定循环为 2 次全量 NR + 1 次复用；复用帧不污染 NGX 历史。每 2 帧与每 3 帧节奏均已失败，不再作为默认。
2. **Canonical Resolve**：生成去除抖动的稳定 R，NR / ratio 消费 Canonical 稳定 R；同时保存 `can_raw[ii]` 原始抖动 R 副本供 SR 使用。
3. **SR 原始输入契约**：SR 接收 `can_raw[ii]`、原始 `JitterOffset`、真实 Depth、MV、Exposure、HDR/flags、reset、quality/preset 与 Reactive/Transparency mask。
4. **NR 时域历史保留**：RR 通道与光栅 Canonical 通道均不执行每帧 `DLSSNR.Reset=1`，避免全量 NR 帧退化为空间滤波。
5. **Canonical 抖动相位修复**：历史有效时在 `+j/-j` 中匹配历史误差较小者；无历史时使用中心平均。
6. **微动 MV 归零**：Canonical 与 NR 引导 MV 对 `length(v) < 0.25`（`dot(v,v) < 0.0625`）的微动向量归零。
7. **深度 / MV 门控与运动衰减**：Canonical 使用深度拒绝、MV 有效性门控；动态历史按运动幅度衰减，历史与深度无效时回退到当前帧。
8. **NGX 加载代理**：只拦截 `nvngx` / `_nvngx`，按 provider 与句柄路由到真实 NGX，保留 calibrator、PreSR skip、MVEC / PreColor 钩子。
9. **UE5 UI 半桥梁**：独立 Slate RT 走 `[UESLATE]` 整目标重定向；PBZ 共用目标走 `FINAL TARGET` 路径。
10. **残差抬升与 Finish**：`NRScale=0.50`、`NRUplift=1`、`NRUpliftMode=1`、`NRLookMode=1`、`NRLookStrength=2.0`、`Finish=1`、`FinishAnime=1`。

## 三、影之刃零 2.6 关键配置

```ini
PreSR=1
PreSRExpose=1.0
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
NREditStable=0.08
NREditMotion=0.55
NREditSnap=0.060
NREditJump=0.040
NREditStrength=1.0
NREditClamp=0.60
```

## 四、禁止项 / 回退记录

- `JitterComp=1`：会导致 MVec 折叠与黑屏，禁止开启；
- 合成抖动写回 `sr_base`：会导致黑屏；
- SR 吃零抖动 Canonical R：画面变糊；
- Canonical 每帧 `DLSSNR.Reset=1`：压沸腾但引发树叶闪烁；
- 提高 Canonical 静态历史权重至 0.90 以上：对残余沸腾无效；
- 4~32 px 宽松运动衰减：导致拖影；
- 降低 NR 强度、关闭二次元或 NRLook：不用于掩盖问题；
- 2K 及以下分辨率未标定。