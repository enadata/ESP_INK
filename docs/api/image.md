# 图片 API：流式解码、等比适配与 1-bit 抖动

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/reader/include/image.h`。
> 相关设计：[design.md](../design.md) §4.11、§4.6.2；相关需求：FR-IMG-001–005、FR-LAYOUT-005、NFR-MEM-001/002、NFR-PERF-001。
> 调用上下文：只在 **reader 服务任务**中由 `layout` 调用（图片解码器不跨任务共享）；文档 blob 由 [document.md](document.md) §2.2 提供。V1.0 只从 `DOC_BLOCK_IMAGE` 进入；行内小图和简单 SVG 位图包装属于 P1，复用同一核心。

## 1. 职责与输出约定

`image_decode_fit()` 从文档 blob 读取一张书内静态图片，**流式解码并按目标框等比缩小**，直接输出 1-bit 位图到调用者提供的 `page_job` 缓冲；不返回解码后的 RGB 位图、不缓存源图。输出格式与画布掩码一致：

- `1 = 墨（前景/黑色）、0 = 背景（白）`，MSB 在左，行优先，每行按字节对齐；`bitmap_stride = ceil(width/8)`，`bitmap_bytes = stride * height`。渲染时由 `gfx_blit_mask(canvas, x, y, &mask, GFX_COLOR_BLACK)` 写入白色页面。
- 输出尺寸 `width×height`：在 `max_width×max_height` 内按源图宽高比等比缩小，**不放大**超过源像素尺寸；结果至少 1×1 像素。居中和入页位置由 layout 负责；此函数只返回适配后的位图和尺寸。
- 透明/半透明像素先合成到白底后转灰度；GIF 只解码首帧；动画帧忽略。
- 相同源字节、`max_width/max_height` 和 `IMAGE_RENDER_VERSION` 必须产生逐字节相同的位图。v1 的 `IMAGE_RENDER_VERSION=1` 定义为灰度化 + **4×4 有序 Bayer 抖动**；亮度公式、阈值或缩放规则变化必须提升版本号并使旧分页/页缓存失效（`layout_key_inputs_t.image_render_version`）。

```c
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "document.h"
#include "esp_err.h"

#define IMAGE_RENDER_VERSION 1u
/* 调用者给 bitmap_buf 预留的最坏情况字节数（对任意完全填充 max_w×max_h 的位图都安全）。 */
#define IMAGE_BITMAP_BOUND(max_w, max_h) ((((size_t)(max_w) + 7u) / 8u) * (size_t)(max_h))

typedef struct {
    uint32_t source_width, source_height; /* 解码器读到的源图像素尺寸；无法得知时这两项可为 0，不作为渲染依据 */
    uint16_t width, height;              /* 1-bit 输出位图的实际像素尺寸，>=1 */
    uint16_t bitmap_stride;              /* == (width+7)/8 */
    uint32_t bitmap_bytes;               /* == bitmap_stride * height，<= bitmap_cap */
} image_result_t;
```

## 2. 公开函数

```c
/* 解码 doc 中的 blob 指向的图片，按 max_width×max_height 等比适配并输出 1-bit 位图。
 *
 * 前置条件：
 *  - doc 有效；blob 是当前 doc 内 IMAGE 块的引用（见 document.h 的 doc_blob_ref_t）；
 *  - max_width>0, max_height>0；bitmap_buf 非 NULL；bitmap_cap 足够容纳适配后的位图
 *    （建议 bitmap_cap >= IMAGE_BITMAP_BOUND(max_width, max_height)；不足时返回 ESP_ERR_INVALID_SIZE）。
 * 副作用：内部通过 doc_reader_open_blob() 打开、读取并在返回前关闭 blob；不改变阅读游标。
 *
 * 返回：
 *  ESP_OK                   成功；bitmap_buf 填 1=墨 位图，out_result 填尺寸/stride/字节数；
 *  ESP_ERR_INVALID_ARG      空指针/0 尺寸/doc 与 blob 不匹配；
 *  ESP_ERR_INVALID_SIZE     bitmap_cap 放不下适配后的位图（不越界写）；
 *  ESP_ERR_NOT_SUPPORTED    图片编码/变体不在 P0 支持范围（SVG 矢量、WebP、AVIF 等）；
 *  ESP_ERR_READER_FORMAT    图片数据损坏/提前截断/头部非法；
 *  ESP_ERR_READER_IO        blob 读取/解压失败；
 *  ESP_ERR_NO_MEM           工作池/解码缓冲不足。
 * 出错时 out_result 内容未定义，调用者按占位/alt 文本降级（FR-IMG-005），不要把该书当整体错误。
 * 上下文：reader task；fn 内部自行关闭 blob，失败路径也不得留下打开的 blob。
 */
esp_err_t image_decode_fit(doc_reader_t *doc, doc_blob_ref_t blob,
                           uint16_t max_width, uint16_t max_height,
                           uint8_t *bitmap_buf, size_t bitmap_cap,
                           image_result_t *out_result);
```

实现可以在 `image.h` 增加只读辅助（如格式探测/调试计数），但不得改变此函数的所有权和错误契约。`IMAGE_BITMAP_BOUND(448, 728) ≈ 40,768 B`，应落在 96 KiB 的 `page_job` 槽内；layout 必须按实际 `max_width/max_height`（来自 `layout_config_t` 的内容框，见 [layout.md](layout.md)）调用并验证 `bitmap_bytes <= 槽剩余图片区`，不能假定输入图片已被调成 480×800。

## 3. 支持的图片种类（P0）

| 类型 | P0 验收范围 | 说明 |
| --- | --- | --- |
| JPEG | 常见基线/渐进式流（单帧） | 解码时尽量按缩放 DCT/降采样读取；CMYK/无损等少见变体不支持时返回 `ESP_ERR_NOT_SUPPORTED` |
| PNG | 常见颜色类型（灰度、RGB、调色板、带 alpha）、非动画 | 透明按白底合成；隔行扫描/超大色深若未在实现中支持，必须进入错误回退并在测试范围登记 |
| GIF | 静态/动画 GIF 的**首帧** | 动画不播放；透明按白底合成 |
| BMP | 未压缩 24/32 位 BMP | 1/4/8 位 BMP 和其它压缩 BMP 可返回 `NOT_SUPPORTED`，进入占位回退 |

不支持：SVG 矢量（P1 仅支持简单 `<svg><image>` 位图包装）、WebP、AVIF、动画播放、MathML、远程 URL。**遇到不支持/坏图并不终止本书**：layout 捕获错误并按 FR-IMG-005 生成 `[图片无法显示]` + alt 占位文本，其他内容照常分页。

## 4. 内存、缩放与实现约束

- **不得整图 RGB 解码驻留**：解码器必须按行/带处理，在读取时降采样到目标框；PSRAM 的 768 KiB EPUB/图片/文档/索引工作池内分配固定的扫描表、颜色表、行缓冲和抖动缓冲。源图像素总量（如 4000×6000）不能线性放大内存；仅输出位图（≤约 40.8 KiB/整页图）和少量行缓冲存在。
- **缩放**：整数/定点计算保持宽高比，宽高分别不超过 `max_width/max_height`，且 `width <= source_width, height <= source_height`（除非源图只有 0 尺寸，属格式错误）；高/宽至少 1。算法不依赖浮点不确定性。
- **位置**：layout 计算 `x = 内容框左 + (内容框宽 - width)/2`、`y = 当前流位置`；`image_decode_fit()` 不写布局坐标。
- **页任务容量**：位图写入调用者从 96 KiB `page_job` 槽预留的图片区；同一页多图与字形/文字放置共享该槽。layout 在添加前检查剩余容量：放不下则结束当前页/拆带，或返回 `ESP_ERR_NO_MEM`；`image_decode_fit()` 不做全局分配，也不写超出 `bitmap_cap` 的字节。
- **生命周期/并发**：`bitmap_buf` 归调用者（随后归 page_job 槽）；`out_result` 指向的位图有效到 page_job 释放；`doc_reader_t`、blob 和图片解码核心只在 reader 任务使用。禁止在 app/display/回调里调用图片解码。
- **P1 复用**：封面缩略图、简单 SVG 位图包装、行内小图复用同一解码/缩放/抖动核心与 `IMAGE_RENDER_VERSION`，但不属于 V1.0 P0 验收；若其实现需要额外 API，必须先更新本节/需求。

## 5. 调用示例（layout 内部伪代码）

```c
/* layout 处理 DOC_BLOCK_IMAGE；buf 是 page_job 槽内按内容框余量预留的区域 */
image_result_t img;
esp_err_t err = image_decode_fit(doc, block->blob, cfg->content_width_px,
                                 cfg->content_height_px, img_buf, img_cap, &img);
if (err == ESP_OK) {
    /* 若当前页已有内容且剩余高度放不下 img.height：
     * 在 block->locator 处结束当前页，不消耗该块；下一页重新处理此块。 */
    /* 否则在 (居中 x, 当前 y) 记录图片放置项，y += img.height + 图后间距；继续后续 TEXT 块。 */
} else {
    /* 不向 reader 服务抛致命错误：生成 "[图片无法显示]" + alt 的回退文本块，
     * 使用内置回退字体排版；记录调试计数，继续下一块。 */
}
```
