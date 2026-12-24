<p align="center">
  <img src="assets/tintide_banner.jpg" alt="Tintide" width="100%" />
</p>

<h1 align="center">Tintide</h1>
<p align="center">
  <a href="https://github.com/Ainscel/Tintide/releases"><img src="https://img.shields.io/badge/Windows%2011-x64-0078D4?style=flat-square&logo=windows11&logoColor=white" alt="Windows 11 x64" /></a> <a href="https://github.com/Ainscel/Tintide/releases"><img src="https://img.shields.io/badge/体积-6.12%20MB-2ea44f?style=flat-square" alt="Size 6.12 MB" /></a> <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-6e7681?style=flat-square" alt="MIT License" /></a>
</p>


<p align="center">为 Windows 11 打造的轻量级任务栏流动视效工具</p></br>

市面上大多数任务栏美化工具，都停留在任务栏与壁纸之间的静态融合，却少有考虑打开窗口的过渡。\
一旦窗口最大化，任务栏从透明切换到亚克力的衔接往往很生硬，而上方不透明的窗口与下方半透明的任务栏之间，也会产生明显的视觉割裂。

**Tintide** 正是为此而生。它让窗口色彩与壁纸色彩各自化作水流注入任务栏——\
上方承接窗口色，下方延续壁纸色，在柔和缓慢的流淌中自然交融，消解窗口底边与任务栏之间的割裂边界。



<p align="center">
  <img src="assets/tintide_demo.gif" alt="Tintide 任务栏流动效果演示" width="100%" />
</p></br></br>

## 获取与快速上手

1. **下载** — 前往 [Releases 发布页面](https://github.com/Ainscel/Tintide/releases/latest)，下载最新版本的安装程序。
2. **安装** — 双击运行安装包，按向导提示完成安装即可。
3. **卸载** — 运行安装目录下的 `unins000.exe`，卸载时会自动清理相关残留。

</br></br>

## 产品特性

</br>

### 随窗口呼吸的流动水面感

| 窗口状态 | 任务栏表现 |
| :--- | :--- |
| **最大化与分屏** | 色彩从底部边缘缓缓涨起，窗口颜色自然流入；退出后窗口色向右流散，只留壁纸色退回 |
| **左右分屏** | 两侧的窗口各自流入颜色流，在分屏界线附近自然穿插、柔和过渡，各自贴合本侧窗口底边 |
| **回到桌面** | 保持通透清爽，仅在屏幕最底部保留一条轻轻起伏的细长彩带（支持调节高度或关闭） |
| **拖动小窗口** | 窗口浸入任务栏时，带动对应局部水位涨起；横向拖动时，窗口前方会轻轻推动水面 |</br>

</br>

### 核心体验

**实时取色，自然融接**
- 自动提取桌面壁纸与当前窗口的色彩，以克制的比例柔和交织。
- 切换窗口时，新旧颜色如细丝般错拍交替，连续快速切换也顺滑自然。
- 提供多种颜色提取算法，支持提取视觉焦点颜色，保障任务栏水流与壁纸观感统一。

**原生友好**
- 自动识别系统深色或浅色主题文字颜色，并提供「文字阴影」与「柔化背景」，保证浅色背景下文字依然清晰。
- 自动支持多显示器独立响应。

**轻巧省电**
- 本体体积不足10MB，内存占用约 **20～60 MB**，平时只在系统托盘静默运行。
- 全屏游戏、看视频、锁屏或休眠时自动暂停渲染，零性能开销。

</br></br>

## 支持的运行环境

- **操作系统**：Windows 11（64 位）

> [!NOTE]
> 由于 Tintide 会独立接管原生任务栏的背景显示，为避免画面冲突或显示异常，建议在启动前先退出 TranslucentTB 等其他任务栏透明或美化工具。

</br></br>

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
