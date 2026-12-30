# MGPU Prism 2.6 发布与核验步骤

1. 核对 `README.md`、`ARCHITECTURE.md`、`PARAMETERS_AND_ALGORITHMS.md`、`RESULTS.md` 与当前 2.6 源码一致；
2. 确认 `src/gpu1_context.cpp`、`src/ui_probe.cpp`、`src/ngx_loader.cpp`、`configs/phantom-blade-zero.ini`、`ext/ngx/*.h` 已同步；
3. 确认 `ext/ngx` 中的 NVIDIA SDK 头文件与 `THIRD_PARTY.md`、NVIDIA RTX SDK 许可说明一致；
4. 运行包不包含 `_nvngx.dll`、`nvngx_dlssnr.dll`、`nvngx_dlssg.dll`、其他 NVIDIA DLL、游戏文件或私人日志；
5. 更新运行包 ZIP 后重新生成包内 `SHA256SUMS.txt` 与仓库外校验文件，核对 DLL SHA-256 为 `DEE4032CEB0EBBDFD4D3F39941DBDEDD5923C657FFC5C4AA2D8FC9DB29F4B429`；
6. Release 标题 `Dual-GPU-DLSS-5-china-FG 2.6 — MGPU Prism 2.6`，标签 `v2.6`，附件 `MGPU-Prism-PBZ-Runtime.zip`；
7. 不覆盖历史标签；不上传构建缓存、`.bak` 备份和本地日志。