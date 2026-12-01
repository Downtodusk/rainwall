# 雨天壁纸（RainWallpaper）

一个原生动态壁纸，用 C 重写了 Wallpaper Engine 网页壁纸 *All-in-one Raindrops*（工坊 ID 1595037011）的效果。那张壁纸本身是 Codrops 的开源演示 [RainEffect](https://github.com/codrops/RainEffect)（作者 Lucas Bebber）。

- 四档天气：晴天、小雨、大雨、暴雨（带闪电），切换时背景淡入淡出、旧雨滴逐渐消失
- 鼠标视差（与原版相同：背景移动 5 像素、水面移动 20 像素，1 秒 Quint 缓动）
- 默认全分辨率、60 帧；可在托盘菜单打开"雨滴半分辨率"和"30 帧"来省资源
- 自动暂停：所有屏幕都被全屏或最大化窗口挡住、锁屏、关闭显示器时暂停；用电池时降到 30 帧
- 晴天且画面静止时完全不渲染，只以 10 Hz 检测鼠标是否移动

![preview](docs/preview.webp)

## 当前状态

| 部分 | 状态 |
|---|---|
| 雨滴模拟（`src/rain_sim.c`） | 已验证。逐条移植原版 JS，在 Linux 上和原版用 Chrome 跑同样帧数后截图对比，效果一致 |
| 渲染与着色器 GLSL 版 | 已验证（Linux，OpenGL 4.1） |
| 着色器 HLSL 版（D3D11） | **未编译验证**。逻辑和 GLSL 版相同，需要在 Windows 上首次运行时确认 |
| Windows 平台层（`src/win32_main.c`） | **未编译、未运行**。开发机上没有 Windows，也没有交叉编译器 |
| macOS | 未开始 |

## 在 Windows 上编译

1. 安装 [Visual Studio Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)，勾选"使用 C++ 的桌面开发"。
2. 从开始菜单打开 **x64 Native Tools Command Prompt for VS**，进入本目录：
   ```
   build_windows.bat          :: 发布版
   build_windows.bat debug    :: 调试版：打开 sokol 校验和 D3D11 调试层
   ```
3. 运行 `build\RainWallpaper.exe`。`assets` 文件夹必须和 exe 放在同一目录（编译脚本会自动复制过去）。

也可以在 Linux 上交叉编译：`sudo apt install mingw-w64`，然后运行 `./build_windows_mingw.sh`，输出在 `build/win/`。

## 使用

- 程序没有主窗口，只有任务栏右下角托盘区的一个雨滴图标。左键或右键点它打开菜单：天气、画质、暂停、开机自动启动、打开日志、退出。
- 设置保存在 `%APPDATA%\RainWallpaper\settings.ini`。
- 日志在 `%APPDATA%\RainWallpaper\log.txt`，会记录 Windows 版本号、检测到的桌面结构（`24H2+` 或 `classic`）、交换链类型和各种错误。**遇到问题时请先看这个文件。**

### 遇到问题时

`settings.ini` 的 `[advanced]` 节里有三个诊断用的选项：

| 选项 | 取值 | 作用 |
|---|---|---|
| `embed` | `1`（默认）/ `0` | `0` 表示不挂到桌面，改成普通窗口运行，用来单独检查渲染是否正常。也可以用命令行 `RainWallpaper.exe --window` 临时进入这个模式 |
| `attach` | `auto`（默认）/ `workerw` | 只对 24H2 及以后的桌面结构有效。`workerw` 表示把壁纸放进 Progman 下的 WorkerW 子窗口，而不是作为 Progman 的分层子窗口 |
| `swap_mode` | `auto` / `blt` / `flip` | 交换链类型。`auto`：作为 Progman 的分层子窗口时用 blt，其他情况用 flip |

- **看不到壁纸**：先看 `log.txt` 里的 `manifest:` 一行，必须是 `embedded`。exe 里没有嵌入应用清单时，Windows 不会画分层子窗口，24H2 及以后的系统上壁纸就看不见。两个编译脚本都会自动嵌入 `src/RainWallpaper.manifest`。
- **壁纸是黑屏**：在 `settings.ini` 的 `[advanced]` 节里写 `swap_mode=blt`（或 `flip`），重启程序再试。
- **提示"无法把壁纸放到桌面图标后面"**：把 `log.txt` 里以 `attach:` 开头的几行发给开发者。
- **程序没有退出，但壁纸消失了**：通常是资源管理器重启过。程序每 0.5 秒自检一次，会在约 2 秒内自动重新挂到桌面上。

## 工作原理

```
rain_sim.c   在 CPU 上模拟雨滴：生成、下落、合并、拖尾、小水珠；输出一批要画的"小图块"
rain_scene.c 管理天气预设、过渡、闪电和视差；用 sokol_gfx 画三遍：
             1) 小水珠层（持续保留，新水珠画上去，雨滴扫过的地方擦掉）
             2) 雨滴层（每帧清空重画）
             3) 合成：按两层"水面法线图"折射背景，输出到屏幕
shaders.h    同一套着色器写了两份：GLSL（Linux 测试用）和 HLSL（Windows 用）
win32_main.c 嵌入桌面、D3D11、托盘、自动暂停、帧率控制
```

嵌入桌面：先给 `Progman` 发送未公开的 `0x052C` 消息（参数 `0xD, 1`）。
- 24H2 及以后（图标层 `SHELLDLL_DefView` 仍在 `Progman` 里）：渲染窗口做成 `Progman` 的子窗口，带 `WS_EX_LAYERED`、不透明度 255，放在 `SHELLDLL_DefView` 正下方。分层子窗口要求 exe 的清单声明支持 Windows 8 及以上，否则什么都画不出来。
- 更早的版本：渲染窗口放进图标层后面那个顶层 `WorkerW` 里。

## 测量数据（开发机：Intel UHD 730 核显，Linux，用测试程序测得）

| 场景 | CPU（模拟 + 提交）每帧 | GPU 每帧 |
|---|---|---|
| 1080p 大雨 | 约 0.2 ms | 约 1.8 ms |
| 4K 暴雨，全分辨率 | 约 0.75 ms | 约 6.1 ms |
| 4K 暴雨，雨滴半分辨率 | 约 0.8 ms | 约 4.6 ms |

内存（1080p 暴雨，进程比例集 PSS）：原生版本约 27 MB；原版网页在 Chrome 里约 329 MB（12 个进程，GPU 模式）。这是 Linux 上的数字，Windows 上的实际占用需要在目标机器上用任务管理器确认。

## 开发工具

- `build_linux_harness.sh` 和 `tools/harness_linux.c`：Linux 上的无窗口测试程序，可以截图、逐帧导出，并打印耗时和内存。
- `tools/compare/original.html`：用虚拟时钟让原版网页准确跑 N 帧，方便和原生版本截图对比。

## 授权和素材

- `third_party/sokol`（zlib 协议）和 `third_party/stb`（MIT / 公有领域）。
- `assets/` 里的图片来自 Codrops RainEffect。它的 README 允许在个人和商业项目中免费使用和二次开发，但**不允许原样再发布或出售**。对外分发前请换成自己的图片：天气背景要两张，`*-bg.png` 384×256、`*-fg.png` 192×128，雨滴的法线图和透明度图各一张。
