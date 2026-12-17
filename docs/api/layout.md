# 排版 API：版式配置、`layout_key`、`page_job`（文字/图片）与分页索引

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/reader/include/layout.h`。
> 相关设计：[design.md](../design.md) §4.6、§4.11、§4.5；相关需求：FR-LAYOUT-001–005、FR-IMG-001–005、FR-DOC-004/005、FR-READ-002、FR-SET-001/003、FR-FONT-002。
> 调用上下文：除 `page_job_*` 的只读访问（app 可在持有 job 时调用）外，均在 **reader 服务任务**调用。`page_job_t` 数据位于 reader 的 PSRAM 双槽池（2×96 KiB）；释放只能经 `page_job_release()`。

## 1. 常量与 `layout_key`

```c
#include "document.h"
#include "font.h"
#include "image.h"      /* IMAGE_RENDER_VERSION */
#include "reader_types.h"

#define LAYOUT_RULES_VERSION      2u   /* v1.1：规范块/EPUB 映射、图文分页规则；改动必须递增 */
#define LAYOUT_PAGE_WIDTH         480u
#define LAYOUT_PAGE_HEIGHT        800u
#define LAYOUT_FOOTER_RESERVE_PX  40u  /* 底部保留给 reader UI 的页脚带，正文/图片不可占用 */
#define LAYOUT_PAGE_JOB_SLOT_BYTES (96u * 1024u)
#define LAYOUT_PAGE_INDEX_UNKNOWN UINT32_MAX
#define LAYOUT_PAGE_COUNT_UNKNOWN UINT32_MAX

typedef struct {
    uint64_t hi;  /* 128-bit 摘要高 64 位 */
    uint64_t lo;  /* 128-bit 摘要低 64 位 */
} layout_key_t;

/* layout_key 的全部输入。实现按固定小端字节序列拼接后做 SHA-256，取 128 位；不得直接 hash 结构体内存。 */
typedef struct {
    book_id_t book_id;
    uint32_t content_version;
    uint32_t body_face_id;
    uint32_t body_font_version;      /* 来自 font_face_info_t.font_version */
    uint16_t body_pixel_size;
    uint32_t fallback_face_id;
    uint32_t fallback_font_version;  /* 内置回退面的版本（随固件/字形表版本） */
    uint16_t line_height_px;
    uint16_t margin_left, margin_right, margin_top, margin_bottom;
    uint16_t paragraph_gap_px;
    uint16_t first_line_indent_px;
    uint16_t content_width_px, content_height_px; /* 已扣除页脚保留带 */
    uint32_t rules_version;          /* 必须等于 LAYOUT_RULES_VERSION；覆盖规范块/EPUB 映射与排版规则 */
    uint32_t font_render_version;    /* 必须等于 FONT_RENDER_VERSION；覆盖 hinting/阈值/取整规则 */
    uint32_t image_render_version;   /* 必须等于 IMAGE_RENDER_VERSION；覆盖缩放/亮度/抖动规则 */
} layout_key_inputs_t;

/* 纯函数；参数无效（0 宽高、空指针、保留/版本字段非法等）返回 ESP_ERR_INVALID_ARG。 */
esp_err_t layout_key_compute(const layout_key_inputs_t *inputs, layout_key_t *out_key);
bool layout_key_equal(layout_key_t a, layout_key_t b);
```

`book_id`、`content_version` 来自 library 的 `book_record_t`；字体 face_id、font_version/pixel_size 与度量来自动态字体面 `font_face_info_t`（打开时由 `font_face_open()` 按像素字号获得），内置回退面的版本来自编译期常量。参数由 reader 服务从 `reader_settings_t` 与字体度量派生：`line_height_px = max(round(font_size_px * line_spacing_pct / 100), ascent+descent+line_gap)`；`paragraph_gap_px = line_height_px / 2`；`first_line_indent_px = 2 * font_size_px`；`content_width_px = 480 - margin_left - margin_right`；`content_height_px = 800 - margin_top - margin_bottom - LAYOUT_FOOTER_RESERVE_PX`（四周边距都取设置中的 `margin_px`）。这些派生规则属于 `LAYOUT_RULES_VERSION`，改动必须提升版本。`font_render_version` 必须填 `FONT_RENDER_VERSION`；修改动态字形栅格规则、EPUB/XHTML 映射或图片抖动规则也分别提升 `FONT_RENDER_VERSION`/`LAYOUT_RULES_VERSION`/`IMAGE_RENDER_VERSION`，不能复用旧索引。

## 2. 版式配置与分页器

```c
typedef struct {
    font_provider_t *provider;    /* 借用；只在 reader 任务调用 provider，调用期间有效 */
    font_face_t *body_face;       /* 借用；正文字体面 */
    font_face_t *fallback_face;   /* 借用；内置回退面（缺字、图片占位文字） */
    uint16_t margin_left, margin_right, margin_top, margin_bottom;
    uint16_t content_width_px, content_height_px; /* 已扣除页脚保留带 */
    uint16_t line_height_px;
    uint16_t paragraph_gap_px;
    uint16_t first_line_indent_px;
} layout_config_t;

typedef struct paginator paginator_t; /* reader 任务内使用，不跨任务共享 */

/* 创建分页器，复制 config 数值并校验；provider/face 指针借用，调用期间必须有效。
 * layout_key 写入每个生成的 page_job 元数据。失败：ESP_ERR_INVALID_ARG/ESP_ERR_NO_MEM。 */
esp_err_t paginator_create(const layout_config_t *config, layout_key_t layout_key,
                           paginator_t **out_paginator);
void paginator_destroy(paginator_t *paginator);

/* 从 start 定位符开始（内部 doc_reader_seek(start)）生成一页：
 * - 空页/已到 EOF 且无内容 → ESP_ERR_NOT_FOUND
 * - 文档/适配器错误透传 ESP_ERR_READER_IO/ENCODING/FORMAT/DRM
 * - page_job 池用尽、字形/图片缓冲放不下 → ESP_ERR_NO_MEM（不无限扩大池）
 * - 成功时 *out_job 归调用者（之后只能 page_job_release()）；内部会按需调用
 *   image_decode_fit()；文档游标停在本页已消费内容之后（可用于定位 next）
 * page_index/page_count 由调用者按索引已知情况填入（未知传 *_UNKNOWN）；has_prev 由调用者确定。
 * 上下文：reader task。 */
esp_err_t paginator_build_page(paginator_t *paginator, doc_reader_t *doc,
                               doc_locator_t start, uint32_t page_index,
                               uint32_t page_count, bool has_prev,
                               page_job_t **out_job);
```

分页规则必须在实现内固定并由主机测试保护：

- **TEXT/HEADING**：按逻辑内容框逐字符测量和换行；中文按码点宽度，英文按单词/连字符可断点；行首/行尾执行基本避头尾（句号/逗号/闭括号等不落行首，开括号不落行尾）；超长无空格串按码点强制切分；不越过右边界/内容框底部。源文本中的 `'\n'` 是段内强制换行（如 EPUB `<br>`）：由此开始新行，但仍属于同一段落，不额外插入段落间距；TXT 正文无 `'\n'`。段落之间加 `paragraph_gap_px`，首行加 `first_line_indent_px`（缩进计入可用宽度）；HEADING 按 `heading_level` 增加段前/段后间距，可选用对应级别字号；P0 不要求粗体/斜体。一页可跨多个段落，一段也可跨多页；文本不丢、不重、顺序不变。
- **BREAK**：`DOC_BLOCK_BREAK` 在非空页上强制结束当前页；下一页从后续块开始（`next` 为之后的第一个内容块 locator）；空页上的 BREAK 忽略，不产生空页。
- **IMAGE**：遇到 `DOC_BLOCK_IMAGE`，调用 `image_decode_fit(doc, block.blob, content_width_px, content_height_px, 临时缓冲, 容量, &r)` 得到等比适配的 1-bit 位图。若当前页已有内容且剩余高度不足 `r.height`，当前页在**图片块 locator** 结束，图片整体成为下一页首元素（下一页重新从该 locator 生成，允许重新解码）；若当前页为空则必须直接放入（适配已限制在整页内容框内）。成功后添加 `layout_image_t` 放置项：`x = margin_left + (content_width_px - r.width)/2`（水平居中），`y=当前流位置`，随后 `y += r.height + 固定图后间距` 继续后续块（图注按文字流排出）。绝不放大、不拆图、不越界、不遮字。解码失败不返回致命错误：生成 `文本 "[图片无法显示]" + alt` 的回退块，用内置回退面照常排版（见 [image.md](image.md) §2）。
- **字形**：同一页相同 `(glyph id, face)` 的位图只存一份，由放置项引用；通过 `font_provider_get_glyph()` 取正文字体，缺字走内置回退/替换（[font.md](font.md) §4），占位宽度取字体面的 `missing_advance`。图片占位文字也使用该回退链。
- **下一页定位符**：若最后一行在块内消耗了 N 个 UTF-8 字节，则 `next = {同 resource_id, 同 block_offset, text_offset + N}`；整块用完用下一块返回的 locator；图片因空间不足而移到下一页时 `next = 图片块的 locator`；EOF 时 `has_next=false`、`next=DOC_LOCATOR_ZERO`。下一页定位符必须在 UTF-8 码点边界。
- **页任务槽**：每页最多占用一个 96 KiB 的 `page_job` 槽（字形表/放置项 + 图片位图 + 元数据；设计 §3.3）。同一页加入新字形/图片前检查剩余容量：放不下先结束本页（本页至少要有内容），单张图片/占位本身过大时按行带拆分或返回 `ESP_ERR_NO_MEM`，不能超写槽或无限扩容。V1.0 的标准字号/边距/图文夹具不得触发非预期溢出。

## 3. `page_job` 只读接口（字形 + 图片）

```c
typedef struct page_job page_job_t; /* 不透明；来自 reader 的 PSRAM 2×96 KiB 双槽池 */

typedef struct {
    uint16_t width, height;      /* 字形位图像素尺寸；>0 */
    uint16_t bitmap_stride;      /* 每行字节数 == (width+7)/8 */
    const uint8_t *bitmap;       /* 1=墨、0=背景、MSB 在左；归 page_job 所有，release 后失效；可为 NULL 表示空字形 */
} layout_glyph_t;

typedef struct {
    uint16_t x, y;               /* 图片位图左上角的逻辑坐标（已在内容框内） */
    uint16_t width, height;      /* 1-bit 图片位图像素尺寸；>0 */
    uint16_t bitmap_stride;      /* == (width+7)/8 */
    const uint8_t *bitmap;       /* 1=墨、0=背景、MSB 在左；归 page_job 所有；release 后失效 */
} layout_image_t;

typedef struct {
    doc_locator_t start;         /* 本页起点（可能指向文本块 / 图片块 / 后续块） */
    doc_locator_t next;          /* 本页之后第一页的起点的定位符；has_next==false 时为 DOC_LOCATOR_ZERO */
    bool has_prev;
    bool has_next;
    uint32_t page_index;         /* 0-based；未知为 LAYOUT_PAGE_INDEX_UNKNOWN */
    uint32_t page_count;         /* 已知总页数；未知为 LAYOUT_PAGE_COUNT_UNKNOWN */
    layout_key_t layout_key;     /* 生成该页的版式键（已含图片渲染版本） */
} page_job_info_t;

/* 字形放置项访问：按排版阅读顺序回调（左到右、行到行、段落到段落）。x,y 是字形位图左上角逻辑坐标；
 * glyph_index 是 job 内去重字形表的索引（0..glyph_count-1）。回调不能保存 job 内部指针到下次调用，
 * 不得调用 page_job_release()。上下文：持有该 job 的 app 任务或主机测试。 */
typedef void (*layout_placement_visitor_t)(uint16_t x, uint16_t y,
                                           uint16_t glyph_index, void *user_ctx);

/* 图片放置项访问：按页面从上到下的顺序回调；layout_image_t 结构及 bitmap 仅在回调期间有效，
 * 回调不能修改/释放；布局保证图片彼此/与文字不重叠。 */
typedef void (*layout_image_visitor_t)(const layout_image_t *image, void *user_ctx);

esp_err_t page_job_get_info(const page_job_t *job, page_job_info_t *out_info);
size_t page_job_glyph_count(const page_job_t *job);       /* 去重字形表长度，<= UINT16_MAX */
size_t page_job_placement_count(const page_job_t *job);   /* 字形放置项数量 */
esp_err_t page_job_visit(const page_job_t *job, layout_placement_visitor_t visitor, void *user_ctx);
/* 取 glyph_index 对应的字形度量与位图指针（借用，不复制；有效期到 page_job_release()）。 */
esp_err_t page_job_get_glyph(const page_job_t *job, uint16_t glyph_index, layout_glyph_t *out_glyph);

size_t page_job_image_count(const page_job_t *job);       /* 本页图片放置项数量（可为 0） */
esp_err_t page_job_visit_images(const page_job_t *job, layout_image_visitor_t visitor, void *user_ctx);

/* 归还 job 及其 PSRAM 槽；只能调用一次，NULL 安全。之后所有由 job 借出的字形/图片位图指针失效。
 * 上下文：拥有该 job 的 app 任务（通常在把字形与图片 blit 到画布之后、PRESENT 之前）。 */
void page_job_release(page_job_t *job);
```

**app 渲染顺序**（逻辑坐标，`gfx` 负责映射）：先清正文内容区为白；遍历 `page_job_visit()`，对每个放置项调用 `page_job_get_glyph(job, glyph_index, &g)`，再用 `gfx_blit_mask(canvas, x, y, &mask, GFX_COLOR_BLACK)` 绘制；遍历 `page_job_visit_images()`，对每张图用同一 `gfx_blit_mask` 以 `GFX_COLOR_BLACK` 绘制（图片位图已为 1=墨）。图文位置由 layout 保证不重叠，两次遍历的先后不影响可见结果。全部 blit 完后调用 `page_job_release(job)`，此后画布才是要提交的完整正文。页脚不在 job 内，由 app 用 `page_job_info_t` 自己画。

- `page_job_visit()` 的 `x,y` 已包含 `bearing_x/bearing_y` 的位图左上角；图片 `x,y` 由 layout 已居中计算。渲染器不需要再做基线/居中计算。
- job 数据由 reader 任务写、app 任务读，期间无写者；app 不可修改 job 内存（所有访问接口返回 `const`）。release 后 reader 才能复用该槽；图片/字形在 `image_decode_fit`/`font_provider_get_glyph` 写入 job 后即与源资源解耦，关闭 doc/storage 不影响本 job 的只读访问。
- 任何只读函数在 job/参数为空时返回 `ESP_ERR_INVALID_ARG` 而不崩溃；`page_job_get_glyph` 越界 glyph_index 返回 `ESP_ERR_NOT_FOUND`/`ESP_ERR_INVALID_ARG`。`page_job_visit_images` 可传 `visitor` 非空；无图片时 `page_job_image_count==0` 且不回调。

## 4. 分页索引缓存

```c
typedef struct page_index page_index_t; /* reader 任务独占；固定 PSRAM 索引缓冲，所有权归调用者 */

/* 从内部缓存目录加载匹配 book_id/content_version/layout_key 的页索引。缓存缺省/损坏/键不匹配
 * 一律返回空索引对象（ESP_OK），由 reader 重建；I/O/内存错误才返回错误。上下文：reader task。 */
esp_err_t page_index_load(const char *cache_dir, const book_id_t *book_id,
                          uint32_t content_version, const layout_key_t *key,
                          page_index_t **out_index);

uint32_t page_index_known_count(const page_index_t *index); /* 从头连续已知的页数；0=尚未建立 */
esp_err_t page_index_get(const page_index_t *index, uint32_t page_no,
                         doc_locator_t *out_start); /* 不存在返回 ESP_ERR_NOT_FOUND */
/* 顺序追加下一页起始定位符（page_no == known_count）；容量满返回 ESP_ERR_NO_MEM，不扩容。 */
esp_err_t page_index_append(page_index_t *index, doc_locator_t start);

/* 原子写回缓存（临时文件 → sync → rename；schema/键/校验见设计 §4.6.3）。
 * 失败返回 I/O/格式错误，内存索引仍有效；失败不得影响进度数据库。 */
esp_err_t page_index_save(const page_index_t *index, const char *cache_dir);
void page_index_destroy(page_index_t *index);
```

索引文件头至少包含：magic、schema、`book_id`、`content_version`、`layout_key`（其内已含图片渲染版本）、页数、CRC；数组元素为 `doc_locator_t` 的规范序列化字节（不要直接写带 padding 的结构体）。`page_index_load` 对任何键或校验不匹配的缓存返回空索引，不把坏缓存当作有效页数；缓存是可丢弃加速物，丢失/损坏不影响进度。后台增量构建和保存策略由 reader 服务负责，API 只暴露纯索引对象与文件操作。

## 5. 主机可测的不变量

- 同 `book_id+content_version+layout_key`、同一 EPUB/TXT、字体 face_id/font_version/字号与栅格/图片版本，分页、定位符、字形放置和图片放置必须逐项/逐字节一致（不得依赖堆地址或结构体未初始化 padding）。
- 对任意一页 `p`：`p.next` 作为 `paginator_build_page()` 起点得到下一页；从 `p.start` 重建该页，所有字形放置、图片放置、尺寸和 `next` 与原来相同（重放一致性；图片适配重算结果须与 `IMAGE_RENDER_VERSION=1` 的黄金位图一致）。
- 文本流：每个非空源文本块在页面输出中恰好出现一次（按规范块逻辑文本、忽略仅由排版引入的换行/空白比较）；图片块在页面输出中恰好出现一次或按占位块出现一次；缺字/图片失败不能改变其他块顺序和已定行宽。
- 图片：适配后保持宽高比、不超过源像素尺寸和内容框，位置居中；当页剩余高度不足时当前页以图片 locator 为 `next` 结束，下一页 `start` 为该图片 locator 且图片完整出现；图片不跨页拆分。
- 分页索引追加 N 页后保存、重载得到相同 `page_index_get()`；修改字体 face_id/font_version、布局参数、`FONT_RENDER_VERSION`、`LAYOUT_RULES_VERSION` 或 `IMAGE_RENDER_VERSION` 后旧缓存加载为空。
- `page_job_get_glyph()` 位图 `bitmap_bytes == bitmap_stride*height`（stride 按 `(width+7)/8`）；`page_job_visit_images()` 的每个图片宽度/高度/stride 满足输出约定且所有放置坐标在内容框内（不得进入页脚保留带）。
