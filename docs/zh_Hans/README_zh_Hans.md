# SpeedyNote

<div align="center">

<img src="https://i.imgur.com/tesbk4U.png" width="200" alt="SpeedyNote Logo">

**一款运行快速、高效的笔记应用，专为手写笔用户打造**

*专为需要在低成本硬件上获得接近 iPad 级别笔记体验的用户打造*

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](https://www.gnu.org/licenses/gpl-3.0)
[![Platform](https://img.shields.io/badge/Platform-Windows%20%7C%20Linux%20%7C%20macOS%20%7C%20Android%20%7C%20iPadOS-brightgreen)]()
[![Qt](https://img.shields.io/badge/Qt-6.x-41CD52?logo=qt)]()


<a href="https://flathub.org/en/apps/org.speedynote.SpeedyNote"><img src="https://flathub.org/assets/badges/flathub-badge-i-en.png" alt="Get it on Flathub" height="54"></a>
&nbsp;&nbsp;
<a href="https://hellogithub.com/repository/alpha-liu-01/SpeedyNote"><img src="https://abroad.hellogithub.com/v1/widgets/recommend.svg?rid=e86680d007424ab59d68d5e787ad5c12&claim_uid=e5oCIWstjbEUv9D" alt="Featured｜HelloGitHub" height="54"></a>

[English](../../README.md) • [中文](./README_zh_Hans.md)

</div>

---

## 相对上游（alpha-liu-01/SpeedyNote）的额外优化与功能

本分支在上游 SpeedyNote 的基础上，重点加强了 Windows 低延迟书写、高分辨率 PDF 渲染、PDF / 无边画布实时加载与手写笔交互体验：

### Windows 原生低延迟书写（DirectInk）
- **硬件加速湿墨（64 位 Qt6 Windows 默认开启）**：接入微软原生 DirectInk（`IInkDesktopHost` + `IInkPresenterDesktop` + DirectComposition + Custom Drying），为钢笔和记号笔提供低延迟跟手书写，同时与原有矢量图层无缝、无闪烁衔接。
- **完整桌面体验兼容**：原生支持 Split View 左右分屏多窗格、手写笔侧键映射、硬件笔尾橡皮擦、左侧/悬浮工具栏自动避让，以及锁屏休眠唤醒后的 GPU 设备丢失自动恢复。
- **实时开关**：可在 **设置 → 触控笔 → 低延迟书写（DirectInk）** 中随时开启或关闭（也支持通过环境变量 `SPEEDYNOTE_DIRECTINK=0/1` 覆盖）。

### 高分辨率 PDF 加载与全方位渲染速度优化
- **按像素预算动态分块（突破 300 DPI 上限）**：以 32 MP 页面像素预算取代固定 300 DPI 阈值，动态切换整页与区域分块渲染；大幅面图纸（如 A1/A0）和高倍率缩放下不再白屏或模糊，同时修正深色模式图片遮罩对齐。
- **PDF 实时加载（长按拖拽平移不留白）**：在手指或触控板按住平移/滚动期间实时加载并合成新进入视口的 PDF 内容，无需抬手等待刷新。
- **环形像素缓冲与零冗余拷贝**：平移快照采用环形像素存储与物理像素对齐的非重叠增量条带刷新，显著减少光栅拷贝和重复合成开销。
- **有界调度、显示列表复用与智能预读**：滚动时按可见区域有界调度并去重并发渲染请求，复用有界区域 DisplayList，在后台线程执行 SIMD 深色模式图像处理；支持向前预取一页/一屏与折返缓存保留，并在缓存驱逐时保护当前可见与刚懒加载的 PDF 页面。

### 无边画布实时加载与异步图块管线
- **无边笔记实时加载**：按住拖拽平移无边画布期间实时渲染进入视口的新内容，并保持增量平移时的图块边界稳定。
- **异步图块管线与自适应内存预算**：将无边画布图块渲染移入异步管线，并将就绪图块直接合成进当前平移帧，同时配合自适应内存预算降低长文档与大白板的内存波动与卡顿。

### 手写笔与日常效率增强
- **手写笔侧键工具映射**：支持双侧键 A/B 独立绑定任意工具，提供 **按住（Hold）/ 切换（Toggle）/ 单次（One-shot）** 三种触发模式、物理按键检测与 A/B 互换，并优化按住切换工具完成手势与选区后的自动回切体验。
- **Windows 笔尖波纹开关**：支持在 **设置 → 触控笔** 中关闭 Windows 系统绘制的笔尖触控波纹（保留手指触控反馈与侧键悬停提示）。
- **全局智能粘贴与矩形套索**：任意工具下均可直接 `Ctrl+V` 智能仲裁内部/系统剪贴板并自动切换工具；新增矩形框选套索模式，并修复套索后首笔书写与轻点空白取消选区的手写笔交互问题。

---

## 为什么选择 SpeedyNote？

| 问题                                       | SpeedyNote 的解决方案                     |
| ---------------------------------------- | ------------------------------------ |
| OneNote 不支持 PDF 注释                    | 完整 PDF 支持，快速渲染                     |
| Xournal++ 在大文档上性能不足                 | 在 Celeron N4000 (1.1GHz) 等低端硬件上实现 360Hz 输入   |
| GoodNotes/Notability 需要付费且依赖 iPad     | 免费开源，可在低成本设备上运行                    |
| 大多数笔记应用仅限移动端或仅限桌面端        | 在 Windows、Linux、macOS、Android 和 iPadOS 上保持一致体验 |

---

## 功能特性

### 性能优先

- **360Hz 手写笔轮询** 在低端硬件上（测试于 Celeron N4000 @ 1.1GHz）
- **即时 PDF 加载** - 大型文档可在数秒内打开，完全不需要数分钟
- **小内存占用** - 原生 C++ 编写，绝对不是套壳浏览器
- **ARM64 原生构建** - 针对骁龙笔记本和瑞芯微Chromebook 优化

### 专业绘图工具

- **压感墨水** 支持笔、记号笔和文字标画工具
- **矢量笔画** - 不论缩放比例永远抗锯齿
- **多图层编辑**（SAI2 风格）- 添加、删除、重新排序、合并图层
- **笔画橡皮擦** 支持完整撤销/重做
- **触控手势** - 双指平移、捏合缩放、手掌防误触

### 文档模式

- **分页笔记本** - 传统逐页笔记（`.snb`）
- **无边画布** - 无限白板，支持懒加载图块（`.snb`）
- **PDF 背景** - 在 PDF 上注释，支持可点击内部链接
- **分享** - `.snbx` 笔记包支持跨平台笔记分享

### 平板优先用户体验

- **操作栏** - 需要时显示上下文相关按钮
- **子工具栏** - 无需深入菜单即可快速访问工具设置
- **页面面板** - 缩略图导航，支持拖拽重新排序
- **PDF 大纲** - 点击目录条目跳转到章节

### 高级功能

- **链接对象** - 创建可点击链接指向 Markdown 笔记、URL 或位置
- **Markdown 笔记** - 在任何页面或位置附加富文本笔记
- **多标签页编辑** - 同时处理多个文档

---

## 截图

<!-- TODO: Replace with actual screenshots -->

| PDF 注释                                  | 图层面板                                       | 页面缩略图                                     |
| --------------------------------------- | ------------------------------------------ | ----------------------------------------- |
| ![PDF](https://i.imgur.com/xgmYhfK.png) | ![Layers](https://i.imgur.com/NelpAMv.png) | ![Pages](https://i.imgur.com/A93UeAT.png) |

| 无边画布                                         | 操作栏                                        | 子工具栏                                           |
| -------------------------------------------- | ------------------------------------------ | ---------------------------------------------- |
| ![Edgeless](https://i.imgur.com/wHLeyIj.png) | ![Action](https://i.imgur.com/wHLeyIj.png) | ![Subtoolbar](https://i.imgur.com/VSvZaxA.png) |

| 链接对象                                            | Markdown 支持                                  | Android                                     |
| ----------------------------------------------- | -------------------------------------------- | ------------------------------------------- |
| ![LinkObjects](https://i.imgur.com/QkEw57Y.png) | ![Markdown](https://i.imgur.com/yKVJw5E.png) | ![Android](https://i.imgur.com/rfAJMNF.png) |

---

## 入门指南

### 系统要求

| 平台          | 最低要求                     | 推荐配置             |
| ----------- | ------------------------ | ---------------- |
| **Windows** | Windows 7 SP1         | Windows 11       |
| **macOS**   | macOS 12                | macOS 15+        |
| **Linux**   | Ubuntu 22.04 / Fedora 38 | 任何支持 Qt 6.4+ 的系统 |
| **Android** | Android 9 (API 28)       | Android 13+      |
| **iPadOS**  | iPadOS 16.0              | iPadOS 17+       |

**硬件：** 任何 x86_64 或 ARM64 CPU。已在 Intel Core i5 470UM（2010）、赛扬 N4000、高通骁龙 7c Gen 2、瑞芯微 RK3399 上测试

### 安装

#### Windows / macOS / Linux / Android

从 **[GitHub Releases](https://github.com/alpha-liu-01/SpeedyNote/releases)** 或官方网站下载最新版本。

| 平台            | 包格式               |
| ------------- | ----------------- |
| Windows       | `.exe` 安装程序       |
| macOS         | `.dmg` 磁盘映像       |
| Arch Linux    |  AUR `yay -S speedynote`  |
| Android       | `.apk` 包          |

#### iPadOS

**选项 1：Sileo**（越狱 iPad） - 添加 SpeedyNote APT 源并通过 Sileo 安装  
**选项 2：TrollStore** - 从 [GitHub Releases](https://github.com/alpha-liu-01/SpeedyNote/releases) 下载 `.ipa` 并使用 TrollStore 安装  
**选项 3：从源码构建** - 详见 [iPadOS 构建指南](../build_docs/IOS_BUILD_GUIDE.md)

> iPadOS 构建通常需要越狱设备或使用 TrollStore。App Store 分发目前不可用。


## 从源码构建

### 先决条件

| 平台      | 要求                                                              |
| ------- | --------------------------------------------------------------- |
| 全部      | CMake 3.16+、C++17 编译器                                           |
| Windows | MSYS2 及 clang64/clangarm64 工具链                                  |
| macOS   | Xcode 命令行工具、Homebrew                                            |
| Linux   | Qt 6.4+ 开发包、MuPDF                                        |
| Android | Docker（详见 [Android 构建指南](../build_docs/ANDROID_BUILD_GUIDE.md)） |
| iPadOS  | macOS、Xcode 15+、Qt 6.9.3 for iOS（详见 [iPadOS 构建指南](../build_docs/IOS_BUILD_GUIDE.md)） |

### 快速构建

```bash
# 克隆仓库
git clone https://github.com/alpha-liu-01/SpeedyNote.git
cd SpeedyNote

# Windows (MSYS2 clang64 shell)
./compile.ps1

# macOS
./compile-mac.sh

# Linux
./compile.sh
# 或构建包：./build-package.sh
```

### 详细构建指南

- [Windows 构建指南](./docs/build_docs/SpeedyNote_Windows_Build_en.md)
- [macOS 构建指南](./docs/build_docs/SpeedyNote_Darwin_Build_en.md)  # 暂时无效
- [Android 构建指南](./docs/build_docs/ANDROID_BUILD_GUIDE.md)

---

## 文件格式

| 格式      | 描述        | 使用场景      |
| ------- | --------- | --------- |
| `.snb`  | 包含图块的包文件夹 | 无边画布、大型项目 |
| `.snbx` | 压缩包（ZIP）  | 分享、备份     |

**注意：** 不支持 v0.x 的遗留 `.spn` 格式。

---

## 支持语言

SpeedyNote 支持多种语言：

- 英语  
- 简体中文  
- 西班牙语 
- 法语
- 葡萄牙语
- 德语

> 欢迎为更多翻译做出贡献！

---

## 贡献

欢迎贡献！请随时：

- 通过 [GitHub Issues](https://github.com/alpha-liu-01/SpeedyNote/issues) 报告错误
- 建议功能
- 添加翻译
- 提交拉取请求

---

## 许可证

SpeedyNote 采用 **GNU General Public License v3.0** 许可证。

- ✅ 免费使用、修改和分发
- ✅ 源码始终可用
- ✅ 允许商业使用（Play Store 版本）
- 📋 衍生作品必须也采用 GPL v3

详见 [LICENSE](../LICENSE)。

### 第三方库

| 库                 | 许可证     | 使用用途         |
| ----------------- | ------- | ------------ |
| Qt 6              | LGPL v3 | UI 框架        |
| MuPDF             | AGPL v3 | PDF 渲染、导出    |
| QMarkdownTextEdit | MIT     | Markdown 编辑器 |
| miniz             | MIT     | ZIP 压缩       |

---

## 支持项目

如果 SpeedyNote 对您有帮助，请考虑：

- [请我喝杯咖啡](https://buymeacoffee.com/alphaliu01)
- 为此仓库加星
- 在 Google Play 上购买 Android 版本
- 报告错误并建议改进
- 贡献翻译

---

<div align="center">

**为值得更好工具的学生打造**

*SpeedyNote v1.x*

</div>