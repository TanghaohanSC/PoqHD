# 秦殇 PoqHD 现代化补丁

适用于 Steam 版《秦殇》（Prince of Qin）的现代化补丁。

所有改动都在游戏运行时进行，不修改游戏数据；唯一改动的游戏文件是 POQ.exe 文件头的一个标志位（4 GB 内存）。
不去除 Steam DRM，存档与原版通用。

## 现代化内容

### 画面

| 项目 | 原版 | PoqHD |
| --- | --- | --- |
| 分辨率 | 独占全屏，把显示器切换到游戏分辨率；只能用显卡驱动为当前显示器列出的分辨率（16:9 屏上没有 1920×1200） | 默认游戏内 1920×1080（16:10 屏 1920×1200），放大到显示器原生分辨率；所有屏幕视野一致，文字、光照、雨雪、界面仍按屏幕原生分辨率绘制。更大的游戏内分辨率可在 ddraw.ini 里手动填写（宽度最大 3200），也可选 16:9 / 16:10 和 720 到 1200 的高度；无边框全屏，不切换显示模式 |
| 窗口模式 | 固定大小的小窗口 | Alt+Enter 或 F11 在无边框全屏和窗口之间切换；窗口可拖动边缘调整大小、最大化，画面按比例缩放，记住位置和大小；鼠标不锁在窗口内 |
| 色深 | 随显卡驱动列出的显示模式，可能是 16 位或 32 位 | 固定 32 位，光照在 GPU 上以全精度完成 |
| 渲染 | DirectDraw（Windows 10/11 上靠兼容层模拟，常见卡顿、花屏、颜色错误） | 自己实现的 DirectDraw，画面交给 Direct3D 11 显示 |
| 放大 | 无 | 放大滤镜可选：最近邻 / 双线性 / 双三次 / Lanczos（默认） |
| 文字 | 固定大小的点阵字，放大后模糊发虚 | 运行时把点阵字换成矢量字体（默认微软雅黑），按屏幕分辨率清晰渲染，字号、粗细可调 |
| 界面 | 界面和世界画面同一个大小，高分辨率下界面很小 | 界面窗口与世界画面分层合成，界面大小按占屏幕的比例设置（60%–150%），换分辨率时自动保持；对话框半透明背景由 GPU 处理，鼠标坐标自动换算 |
| 夜间与室内光照 | 4×4 像素色块、16 级亮度，有明显方格和阶梯 | 逐像素平滑插值，最后在 GPU 上用浮点精度完成；带透明度的精灵也正确受光照影响 |
| 16 位色阶 | 暗部有明显色带 | 去色带滤镜，减轻暗部断层 |
| 菜单画面 | 800×600 的图片，放大后模糊、有锯齿；两侧纯黑 | 主菜单、功能设定、游戏设置、单人游戏、读档等菜单的背景、按钮、动画帧换成 4 倍分辨率重绘的图片（Real-ESRGAN），全屏背景用 FLUX.1 Fill 向两侧补画到 16:9；没有重绘图的画面两侧用模糊画面填充 |
| 雨雪 | 800×600 时代的像素雨点，放大后成块 | 按显示分辨率绘制：半透明、沿下落方向倾斜的雨丝，柔和的雪花；密度按屏幕面积调整 |
| 半透明特效 | 固定 50% 混合；放大后部分特效不显示（引擎缺陷） | 按亮度发光叠加；修复不显示的问题 |
| 缩放与过渡 | 小地图、放大的怪物用最近邻缩放，有锯齿；淡入淡出级数少 | 平滑缩放；淡入淡出更细腻；修正滚轮缩放时的画面断层；镜头平移更平滑 |
| 截图 | 无 | PrtSc 保存原生分辨率 PNG 到 Screenshots 文件夹 |

### 视频

| 项目 | 原版 | PoqHD |
| --- | --- | --- |
| 播放器 | 随游戏附带的 VLC，启动时加载 358 个插件 | Windows 自带的 Media Foundation 播放 H.264 + AAC 的 MP4 |
| 结局视频 | Steam 版文件首字节损坏，一直无法播放 | 修复，可以正常播放 |
| 画面与操作 | — | 开场与商标视频与原版逐帧一致；Esc 跳过视频；可选跳过启动商标 |

### 声音

| 项目 | 原版 | PoqHD |
| --- | --- | --- |
| 音乐 | 整首曲子读进内存；播完停顿一会再从头播 | 流式播放，不占内存；无缝循环；音乐库换成 OpenAL Soft 1.25.2 |
| 音效距离 | 听觉距离按 800×600 的视野设定，高分辨率下画面里较远处的声音听不到 | 听觉距离按视野大小调整 |
| 左右声像 | 线性声像 | 等功率声像，过渡自然 |
| 3D 音效 | DirectSound 硬件加速在 Vista 之后已被系统移除 | 通过 DSOAL + OpenAL Soft 恢复；可开启耳机 HRTF 双耳效果（F11，默认关闭） |

### 流畅度与性能

| 项目 | 原版 | PoqHD |
| --- | --- | --- |
| 帧同步 | 游戏逻辑 62.5 Hz，在 60 Hz 屏幕上周期性顿挫 | 三种模式：标准 / 可变刷新率（G-Sync、FreeSync）/ 锁定显示器刷新率（游戏速度 96%，滚屏最平稳） |
| 光照计算 | 单线程 | AVX2 / SSE2 多核并行，3200×1800 下也能跑满刷新率；启动时自检，结果与原算法不符时自动退回 |
| 显示 | 同步翻页 | 三重缓冲，Present 不阻塞游戏 |

### 兼容性与稳定性

| 项目 | 原版 | PoqHD |
| --- | --- | --- |
| 内存 | 32 位程序只能用 2 GB 地址空间，高分辨率长时间游玩可能内存不足崩溃 | 自动给 POQ.exe 打开大地址标志，可用 4 GB；Steam 验证文件后会在下次启动时自动重新打开 |
| 多人模式动画 | 启动时就把 206 MB 的 cdk_moive.avi 映射进内存，整局一直占着 | 只在多人模式对话框显示时打开 |
| 非中文 Windows | 必须把系统区域改成中文，否则文字乱码 | 游戏文字自动按 GBK 处理，不需要改系统设置 |
| 高 DPI 屏幕 | 弹出对话框极小 | 对话框按 DPI 放大 |
| 崩溃上报 | 崩溃时由 BugTrap 自动上传转储 | 拦截上传，转储留在本地 |
| 日志 | 无 | poqhd.log 记录补丁状态，每分钟记录一次内存占用，便于反馈问题 |

### 设置

游戏中按 **F11** 打开设置菜单，或用记事本编辑游戏目录里的 `ddraw.ini`：

| 设置 | 默认 | 说明 |
| --- | --- | --- |
| `aspect` | 0 | 画面比例：0 跟随显示器、1 16:9、2 16:10（F11 修改后读档生效） |
| `height` | 0 | 游戏内高度，宽度按比例计算：0 自动（1080，16:10 屏 1200），或 720 / 900 / 1080 / 1200（F11 修改后读档生效）；更大的分辨率删掉 `aspect` 行，手动填 `width` / `height`，宽度最大 3200 |
| `filter` | 3 | 放大滤镜：0 最近邻、1 双线性、2 双三次、3 Lanczos |
| `deband` | 8 | 去色带半径，0 关闭 |
| `ambient` | 1 | 800×600 菜单两侧模糊填充 |
| `hdart` | 1 | 菜单使用 `PoqHD\hdart` 里的高清重绘图，0 用原图 |
| `vsync` | 0 | 垂直同步 |
| `window_mode` | 0 | 0 无边框全屏，1 窗口（Alt+Enter / F11 切换，位置和大小自动记住） |
| `hdtext` / `text_font` / `text_weight` / `text_scale` | 1 / 微软雅黑 / 400 / 1.0 | 矢量文字及其字体、粗细、大小 |
| `ui_size` | 100 | 界面大小，按占屏幕的比例（120 = 与 800×600 原版相同），换分辨率时保持不变 |
| `fps` | 0 | 帧率显示 |
| `skip_intro` | 0 | 跳过启动商标视频 |
| `video_mp4` | 1 | 1 播放 MP4，0 用原版 AVI |
| `music_stream` / `music_loop` | 1 / 1 | 音乐流式播放 / 无缝循环 |
| `screenshot_key` / `screenshot_dir` | PrtSc / Screenshots | 截图按键与保存位置 |
| `light_smooth` | 2 | 光照：0 原版、1 CPU 逐像素、2 GPU 完成 |
| `frame_pacing` | 0 | 0 标准、1 可变刷新率、2 锁定显示器刷新率 |
| `weather_hd` | 1 | 高清雨雪 |
| `effect_glow` | 1 | 半透明特效发光 |
| `gbk_text` | 1 | 非中文系统文字：1 需要时、0 关闭、2 总是 |
| `memory_4gb` | 1 | 4 GB 内存，0 不改动 POQ.exe |

耳机 3D 音效在 F11 菜单里开关（写入 `alsoft.ini`）。

## 下载与安装

1. 到 [Releases](../../releases/latest) 下载 `PoqHD-1.1.zip`。
2. 退出游戏，把压缩包里的全部内容解压到游戏目录（包含 POQ.exe 的文件夹），提示重名时选择覆盖。
   Steam 里右键秦殇 → 管理 → 浏览本地文件，可以打开游戏目录。
3. 启动游戏。游戏中按 **F11** 打开补丁设置。

系统要求：Windows 10 / 11、支持 Direct3D 11 的显卡、32 位 Visual C++ 2015-2022 运行库
（提示缺少 MSVCP140_ATOMIC_WAIT.dll 时安装 [vc_redist.x86.exe](https://aka.ms/vs/17/release/vc_redist.x86.exe)）。

功能列表、设置说明、卸载方法和常见问题见压缩包里的 `PoqHD说明.txt`。

卸载：删除补丁新增的 dsound.dll、dsoal-aldrv.dll、alsoft.ini、PoqHD说明.txt、movie_hd 和 PoqHD 文件夹，
然后在 Steam 里验证游戏文件的完整性。

## 源代码

本仓库是补丁核心 `ddraw.dll` 的源代码：一个自己实现的 DirectDraw，用 Direct3D 11 显示游戏画面，
并在运行时修补游戏（Steam 版 POQ.exe）。

| 文件 | 内容 |
| --- | --- |
| `src/ddraw_obj.c`, `src/core.c` | DirectDraw 对象、窗口、鼠标映射、API 钩子 |
| `src/render_d3d11.c` | Direct3D 11 渲染、放大滤镜、去色带、截图 |
| `src/poqhd_text.c`, `src/poqhd_ui.c` | 矢量文字、界面图层与放大 |
| `src/poqhd_light.c` | 夜间光照（SIMD，多线程） |
| `src/poqhd_weather.c`, `src/poqhd_glow.c` | 高清雨雪、发光特效 |
| `src/poqhd_video.c`, `src/poqhd_mfplay.c` | 视频（Media Foundation 播放 MP4） |
| `src/poqhd_audio.c` | 音乐流式播放与循环 |
| `src/poqhd_fix.c`, `src/poqhd_pacing.c` | 原版问题修复、帧同步 |
| `src/poqhd_laa.c`, `src/poqhd_memlog.c` | 4 GB 内存、内存日志 |
| `src/poqhd_locale.c`, `src/poqhd_menu.c` | 非中文系统的 GBK 文字、F11 设置菜单 |
| `src/poqhd_hdart.c` | 菜单高清重绘图：按图片内容识别、记录画在哪里，由 `render_d3d11.c` 叠加显示 |
| `src/poqhd_hang.c` | 卡死时记录各线程的调用栈 |
| `hdart/` | 生成重绘图的脚本（`upscale.py` 放大、`outpaint.py` 补画宽屏两侧） |

### 编译

需要 [llvm-mingw](https://github.com/mstorsjo/llvm-mingw)（ucrt x86_64 主机版），把它的 `bin` 目录加入 PATH，
或解压到仓库上一级的 `toolchain` 文件夹，然后运行：

```powershell
.\build.ps1
```

生成的 `ddraw.dll` 是 32 位，放到游戏目录即可。

## 许可证

本仓库代码以 [MIT 许可证](LICENSE) 发布。包含的 [LodePNG](https://github.com/lvandeve/lodepng) 使用 zlib 许可证。

发布包中的第三方组件均为未经修改的官方文件：

- [DSOAL](https://github.com/kcat/dsoal) r699（dsound.dll，提交 7ce0fbd），LGPL 2.1
- [OpenAL Soft](https://github.com/kcat/openal-soft) r11203（dsoal-aldrv.dll，提交 bc92f7c），LGPL 2
- [OpenAL Soft](https://openal-soft.org/) 1.25.2（OpenAL32.dll），LGPL 2

源代码可从上述链接获取，许可证全文在发布包的 `PoqHD\许可证` 文件夹。

早期版本基于 [cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw)，现在的代码已不包含它的代码，在此致谢。

《秦殇》及其中的游戏内容（包括 movie_hd 中由原版视频转换的 MP4）版权归原作者所有。本补丁为玩家自制，与游戏发行商无关。
