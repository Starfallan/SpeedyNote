# Agent Note: PDF 像素存储与局部合成成本

Status: implemented

## Problem

用户确认 Step5 阅读体验改善，要求继续优化性能，希望达到十倍以上，同时明确不为网页转 PDF 的极快速跨页做大范围改造。现有 Step4/Step5 各 30 次报告均成功，但 Qt、MuPDF、编译器、探针和 DLL 不同，只能描述观测差异，不能归因于实现。Step5 文本与真实高倍 CPU 累计时间分别约 7.55、15.91 秒；相对旧包观测增加约 14.7%、11.3%。复杂矢量 Paint P99 仍约 21–24 ms。没有证据保证整体十倍收益。

代码存在三类可避免的工作：MuPDF pixmap 之后另分配 QImage 并复制全部像素；手势中新 PDF 结果丢失已有脏区、把截图标记为整屏更新；高倍绘制提交全部命中图像，包括随后被不透明图像完全覆盖的旧图。它们影响普通阅读与回看，无需扩充极端场景策略。

## Decision

MuPdfProvider 的整页与区域渲染让 QImage 拥有像素内存，使用 MuPDF 的 `fz_new_pixmap_with_bbox_and_data` 借用这段存储。bbox、CTM、白底清空、透明内容合成、display list、DPI、尺寸预算均保留。设备与 pixmap 在 `fz_always` 中释放后才能交付结果；运行期间不复制或修改 QImage 对象。外部数据构造的 MuPDF pixmap 不拥有 samples，所以返回图像不依赖 provider/context 寿命，也不需要跨线程 MuPDF 清理回调。

白底上的页面结果使用不透明格式：小端为 RGB32/BGR，其他字节序为 RGBX8888/RGB。dark mode 保留 RGB32 并执行原有整数 HSL 算法；其他需要转换的格式沿用 ARGB32。GUI 使用 QPixmap 的移动输入重载，在 Qt 后端允许时转移存储，不承诺所有平台完全无复制。只有移除 MuPDF 到 QImage 的原逐行复制是代码上确定消除的工作。

Pan 的 PDF 内容到达记录局部物理像素脏区，按当前需求位置映射到缓存截图坐标，保留一像素保护边缘。之后的截图移动同时移动脏区；33 ms 内容 timer 到期时重绘脏区与新露出条带。主题/全局失效继续标记整屏，整屏更新时不再先移动即将覆盖的整幅截图。reset 清除所有延后脏区。局部重绘仍使用原场景层次，PDF 不直接覆盖笔迹或对象。

高倍绘制只跳过在当前可见/裁剪范围内、被后续单张不透明图像完全覆盖的旧图。检查限于原有小缓存的矩形关系，不生成逐像素遮罩或碎片裁剪。后续图像边缘向内保留一个物理像素，避免分数变换的边缘混合；部分覆盖和透明覆盖继续按原顺序绘制，像素采样方式不变。

一页/一屏预取、每视口一个任务、全局两个 worker、缓存条目与预算不变。不增加 GPU 后端、低清预览层或固定网格分块。十倍只是用户目标，不是验收通过声明；验收仍需匹配环境下的 CPU、绘制长尾、RSS 与内容缺失一起评估。

## Measurement

runner 对多次前进/回看的阶段逐段累计，排除暂停和结束等待，修正此前从第一次 return 一直算到运动结束的问题。原单次往返场景语义不变；runner 哈希变化，两端均须使用新 runner。

可选参考构建恢复 `39ad6a0` 的 Step5 应用文件，使用当前探针与相同依赖，输出 `speedynote-step5.exe` 及来源 JSON。恢复范围显式列出 viewport、provider、dark mode 和手动测试；其他应用差异会拒绝生成错误对照。仍然不在 Actions 执行 PDF 生命周期检查，参考失败保留候选包。操作见 [Benchmark README](../../../../benchmarks/pdf/README.md)。

测试仍等待首屏清晰至少 0.5 秒及后台空闲后才移动。CPU 包含准备工作，但运动空白不代表打开后立即拖动；不以这项限制推导功耗或笔延迟结论。

## Alternatives considered

- 给 QImage 包装 MuPDF samples 并附带释放回调：也能避免复制，但最后一份 Qt 引用可能在另一线程销毁，需延长 MuPDF context 生命周期并同步释放。采用 Qt 拥有内存，使 MuPDF 对象仍在原 worker 释放。
- 扩大预取、并发和缓存：可增加部分场景命中，但增加提前计算与内存，用户明确极快速跨页不是主要目标，沿用现有范围。
- 固定网格或只光栅缺失细条：可能减少重复光栅像素，但改变缓存、接缝和页面执行次数；现有数据尚不足以支持该规模改造，本次不采用。
- 给所有缓存计算复杂覆盖分区：能减少部分重叠绘制，但会增加区域维护与边缘采样风险；只移除单张后续不透明图像完整遮住的绘制。

## Testing

手动生命周期检查增加独立旧分配/复制路径的像素对照，涵盖整页/区域、72/144/384 DPI、旋转/CropBox、颜色、透明 PDF 内容、provider 销毁后读取、共享图像 dark mode 分离。合成检查覆盖 DPR 1/1.25/1.5/2 的到达、定时前移动、反向移动、全局失效，以及完全覆盖/部分覆盖/透明覆盖的像素和绘制次数。测试只加入已有手动入口，不阻止构建包上传。

Node 工具检查 9/9 通过；重新计算原 Step4/Step5 共 60 份单次往返报告，指标保持一致。PowerShell 脚本语法检查通过，对照脚本的成功、编译失败、超范围拒绝三种模拟均保持候选和源码内容，参考来源正确。笔记结构、链接、格式及归档校验通过。

实现提交 `75a2b35` 只触发一次 [Actions](https://github.com/Starfallan/SpeedyNote/actions/runs/46595886393)，x86_64/ARM64 均完成候选、参考编译和上传。下载后的 x86_64 在 100%/125%/150%/200% 手动执行，各为 602/602、diagnostics 为空。候选 SHA256 为 `5a5fd1bfa1ec0357bf7a7ae8c41644ce7430f9515c2830d72e8e46bed94d4cca`，同包 Step5 参考为 `984eca9583e138068ed34a3063bcba139f1b64074a06b4fa148fdaa56e537db8`。原始功能报告位于 `out/pdf-benchmark/step6-package-check`。没有在 Actions 执行这些功能测试。

开发机 i5-8250U、DPR 1.25 的配对试测共 28 次成功，正式比较条件一致。文本滚动各 3 次：CPU 中位数 -17.5%、Paint P99 -9.9%、RSS -5.9%，内容缺失均为 0。暗色矢量移动各 3 次：CPU -33.6%、Paint P99 -28.6%、RSS -8.7%，渲染调用中位数 22 → 21，工作量也变化。高倍手指阅读初次 3 对 CPU +8.1%，追加 5 对为 -7.3%；保留全部 8 对后 CPU +1.9%（小于观测 MAD）、Paint P99 -8.4%、RSS -7.3%。高倍阅读 CPU 暂无稳定收益，未把追加测试单独作为最终结论。详细范围与原始结果见 `out/pdf-benchmark/step6-local-summary.md` 及同目录 JSON。

这些是少量本机观测，没有证明统计显著性，也没有证明整体十倍提升。Surface、真实 PDF 正常阅读/回看、笔输入与加载并行、功耗及 ARM64 运行期仍未验证。本地没有 Qt/MuPDF SDK，原生编译依靠这一次 Actions；不能将本机功能通过解释为目标设备性能达标。

API 依据为 MuPDF 官方 [pixmap.h](https://github.com/ArtifexSoftware/mupdf/blob/1.28.0/include/mupdf/fitz/pixmap.h)、[pixmap.c](https://github.com/ArtifexSoftware/mupdf/blob/1.28.0/source/fitz/pixmap.c)，Qt 官方 [QImage 格式说明源码](https://github.com/qt/qtbase/blob/v6.8.3/src/gui/image/qimage.cpp)、[QPixmap 移动输入说明](https://github.com/qt/qtbase/blob/v6.8.3/src/gui/image/qpixmap.cpp)。

## Consequences

每次成功光栅结果少一份完整像素存储和逐行复制；Qt 可以识别页面不透明。局部结果到达不必重画整个截图，完全遮住的旧缓存无需提交绘制。节省幅度取决于文档、帧更新区域和平台后端；复杂 PDF 的解释与光栅化仍可能占主要时间，当前实现不承诺整体十倍提升。

新增维护点为外借 samples 的释放顺序、局部脏区坐标与不透明图像条件。改动没有改变持久格式，但返回 QImage 的 format 从 ARGB32 变为不透明格式；现有 dark mode 调用同步适配，其他调用通过 QImage/QPixmap 公共接口处理颜色。需要原生像素比较确认平台行为，移动端与大端平台没有运行期验证。

## Related records

- [环形手势截图](2026-12-01-circular-pan-frame.md)：沿用本篇的局部脏区和 PDF 像素存储，分页拖动改为环形截图复用，消除截图内部整屏搬移。

已检索 proposed/implemented/rejected 的 PDF 记录。以下四篇部分重叠并互链；请求生命周期、可见需求调度、Benchmark 以及手动测试政策继续适用。无完全吸收或需归档的记录，被拒的初版预览方案保持不采用。

- [性能优先提案](../../proposed/architecture/2026-11-27-pdf-performance-first.md)：实现其中减少复制、局部更新和重复绘制的部分，整体性能验收仍未完成。
- [一页与一屏预取](2026-12-01-pdf-read-ahead-and-return-cache.md)：保持预取和回看策略，替代 PDF 结果到达时整屏内容合成。
- [区域执行复用](2026-11-27-pdf-region-work-reuse.md)：保持 worker/provider 归属、指令缓存与预算，改变最终像素存储归属。
- [按住平移实时内容](../bug-fix/2026-11-27-pdf-pan-live-content.md)：保留截图和图层层次，将 PDF 结果更新限定到实际脏区。
