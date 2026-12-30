# MGPU Prism 2.6 仓库内容与发布清单

## 文档

- `README.md`：GitHub 主页，项目定位、功能、算法突破、流程、避坑、开发过程与注意事项；
- `ARCHITECTURE.md`：双卡数据流、Canonical 双输入、NR 历史保留、NGX 代理与 UE5 UI 半桥梁架构；
- `PARAMETERS_AND_ALGORITHMS.md`：2.6 算法清单、PBZ 配置、禁止项与回退记录；
- `INSTALL.md`：写入式安装、日志验收与排障；
- `BUILD.md`：构建依赖、命令与产物校验；
- `RESULTS.md`：影之刃零/白银之城 4K 实机结论与已知边界；
- `RELEASE_NOTES.md`：GitHub Release 正文；
- `MANUAL_PUBLISH.md`：发布与核验步骤；
- `CHANGELOG.md`：2.6 与历史版本更新记录；
- `THIRD_PARTY.md`、`LICENSE`、`licenses/`：第三方归属与许可。

## 2.6 源码与配置

- `src/gpu1_context.cpp` / `.hpp`：双卡上下文、Canonical Resolve、NR/SR 调度、引导 MV 与稳定逻辑；
- `src/ui_probe.cpp` / `.hpp`：UE5 `[UESLATE]` 与 `FINAL TARGET` UI 钩子；
- `src/ngx_loader.cpp` / `.hpp`：NGX 加载代理；
- `src/` 其余源码：面板、叠加层、FG、Prism、自建 SR、诊断与控制逻辑；
- `configs/phantom-blade-zero.ini`：《影之刃零》2.6 配置快照；
- `configs/silver-palace.ini`：《白银之城》配置快照；
- `ext/ngx/`：NVIDIA NGX SDK 头文件。

## 发布包

- `MGPU-Prism-PBZ-Runtime.zip`：PBZ 2.6 写入式运行包（DLL、mgpu.ini、ReShade 配置、着色器、README）；
- 不包含 NVIDIA DLL 或游戏文件；安装其他游戏需要 AI 辅助写入与校准。