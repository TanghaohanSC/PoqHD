# 秦殇 PoqHD 现代化补丁

适用于 Steam 版《秦殇》（Prince of Qin）的现代化补丁：高分辨率无边框全屏、Direct3D 11 渲染、矢量高清文字、
界面放大、逐像素夜间光照、高清雨雪、MP4 视频、无缝循环音乐、耳机 3D 音效、4 GB 内存等。

所有改动都在游戏运行时进行，不修改游戏数据；唯一改动的游戏文件是 POQ.exe 文件头的一个标志位（4 GB 内存）。

## 下载与安装

1. 到 [Releases](../../releases/latest) 下载 `PoqHD-1.0.zip`。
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
