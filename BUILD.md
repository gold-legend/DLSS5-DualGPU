# MGPU Prism 2.6 构建说明

## 工具链

- Windows 11 x64；
- Visual Studio 2022 Build Tools，x64 C++ 工具链；
- CMake 3.21+；
- C++17；
- 着色器使用 Windows SDK `fxc.exe` / `D3DCompile` 校验。

## 源码与依赖

- 2.6 源码位于 `src/`，包含 `gpu1_context.cpp`、`ui_probe.cpp`、`ngx_loader.cpp`、自建 SR、Canonical Resolve、NGX 代理与面板代码；
- NGX 头文件位于 `ext/ngx/`（NVIDIA RTX SDK 头文件，遵循 NVIDIA RTX SDK 许可）；
- ReShade add-on 头文件、MinHook 与第三方许可位于 `ext/`、`third_party/`、`licenses/`；
- 不包含任何 NVIDIA DLL 或模型（`nvngx_dlssnr.dll` 等由用户自备）。

## 构建命令（PowerShell）

```powershell
cmake -S . -B build-release -G "Visual Studio 17 2022" -A x64
cmake --build build-release --config Release
```

产物为 `build-release/mgpu_bridge.addon64`，部署时重命名为 `nvngx.dll_mgpu_bridge.addon64`。

## 校验

- 目标 DLL 字节数：`2208256`；
- 目标 SHA-256：`9EEEFD3DC3AF18DCA2E8CEBA3EFB7EF114688F88495810C88E658B61E6D7003B`（重编译可能因 PE 时间戳略变，但同源版本体积与行为一致）。