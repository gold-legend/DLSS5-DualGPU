# MGPU Prism 2.6 安装与排障指南

## 一、前置条件

- Windows 11、双 NVIDIA 显卡（建议 GPU0 渲染，GPU1 执行 NR / 自建 SR / Present）；
- 支持 add-on 的 64 位 ReShade（Direct3D 12）；
- 合法的 `nvngx_dlssnr.dll`（本发布不包含任何 NVIDIA DLL 或模型）；
- 4K 输出（2K 及以下分辨率未验证）。

## 二、写入游戏目录

1. 先结束游戏进程并备份游戏目录现有 `mgpu.ini`、`ReShade.ini`、`ReShade2.ini` 与旧 DLL；
2. 将运行包内容复制到游戏 exe 所在目录，保持目录结构；
3. 将自备的 `nvngx_dlssnr.dll` 放到 `<游戏目录>/mgpu/nvngx_dlssnr.dll`；
4. 确认 ReShade `d3d12.dll` 与 `reshade-shaders` 已安装；
5. 启动游戏（影之刃零示例）：

```powershell
PBZ.exe -graphicsadapter=1
```

## 三、关键配置

- `PreSR=1`、`PreSRExpose=1.0`；
- `NRCadence=6`（1.5 帧 NR 节奏）；
- `Passes=1`、`NRScale=0.50`、`NRScale1/2/3=0.30`；
- `NRPreset1=0`、`NRPreset2=1`；
- `PrismCarry=0`、`PrismX1=0`、`Present=nr`；
- `UIRedirect=1`、`UIProbe=0`；
- `JitterComp=0`、`JitterFallback=zero`、`MVec=3`、`Depth=1`、`DepthInverted=1`、`MVLowRes=1`；
- `Finish=1`、`FinishAnime=1`、`NRLookStrength=2.0`、`NRUplift=1`、`NRLookMode=1`、`NRRQuality=1`。

> 白银之城有自己的 `mgpu.ini`，不要用 PBZ 的配置直接覆盖；写入其他 UE5 游戏需要 AI 帮助定位路径、复制文件并逐项校准。

## 四、日志验收

检查 `ReShade.log`：

- `[MGPU Bridge] ... UIREDIRECT READY`
- `[MGPU][PreSR][CANON] stats ... jitter=... depth=... mv=... hist=...`
- `[NRS][GUIDE] state ... depth=matched ... mv=matched ...`
- `[MGPU][R87] MVEC FRAME ALIGNMENT ...`
- 有独立 Slate RT 的 UE5 游戏出现 `[UIP][UESLATE] armed`；
- PBZ 路径出现 `REDIRECT session #1/#2/#3` 与 `FINAL TARGET #1/#2/#3 cached`；
- RR 与 Canonical 通道均保留 NR 时域历史，日志中不应出现每帧 NR reset。

## 五、排障与回退

- 黑屏：先检查是否开启 `JitterComp=1`、是否误写合成抖动到 `sr_base`、DLL 与 `mgpu.ini` 是否成对匹配；
- 画面变糊：确认 SR 吃的是 `can_raw` 原始抖动 R 并恢复原始 `JitterOffset`；
- 树叶闪烁：确认 RR 与 Canonical 均未每帧重置 NR 历史；
- 地板残余沸腾：属于当前已知画质边界，不要用提高历史权重或降 NR 强度掩盖；
- 其他引擎：目前未制作虚幻 5 以外的钩子，需要另行适配。