# 动态字体 API：字体目录、字体面与按需栅格化

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/reader/include/font.h`。
> 相关设计：[design.md](../design.md) §4.5；相关需求：FR-FONT-001–004、FR-SET-001/003、FR-LAYOUT-004、NFR-MEM-002、NFR-PERF-001。
> 调用上下文：`font_catalog_*`、`font_provider_*`、`font_face_*` 都只在 **reader 服务任务**里使用，不跨任务共享；app 只通过 `reader_service` 的 `FONT_LIST` 事件读取目录描述符，不直接打开字体文件。library 任务不扫描字体。

## 1. 来源、格式与版本

- **正文来源**：`/sdcard/fonts/`（可配置的 `font_dir`）下的 `.ttf`/`.otf` 静态单字体文件。设备端字体引擎在运行时读取 SFNT/OpenType 表、取轮廓并按当前像素字号栅格化；**不内嵌正文字体**，不把整份 `.ttf`/`.otf` 或全部字形/表载入 RAM。
- **P0 支持**：TrueType（`.ttf`）与 OpenType（`.otf`）静态单字体；常见 Unicode cmap（BMP 优先，扩展平面按引擎能力）与拉丁/CJK 字形。**不支持** TTC 字体集合、可变字体、COLOUR/COLR/彩色字体、SVG-in-OpenType、彩色 emoji、网络字体；目录扫描跳过并记录。
- **栅格引擎**：实现自选并冻结（OQ-11，候选为裁剪后的 FreeType），通过自定义流回调随机读取 SD 字体表，使用**仅限 PSRAM 384 KiB 字体引擎池**的自定义分配器；任何引擎分配失败必须变 `ESP_ERR_NO_MEM`，不得回退到无界系统堆。引擎只按需读/缓存当前用到的表窗口，不加载全字形表。
- **渲染规则版本**：`FONT_RENDER_VERSION=1` 固定 hinting 开/关策略、字距取整和“8-bit 覆盖率→1-bit”阈值；它是 `layout_key` 的一部分。修改这些规则必须提升版本号并重跑字形黄金位图测试。
- **内置回退**：仅有编译进应用的界面/缺字回退字形（`ui_text_*` 与 `font_provider_get_builtin_face()` 共用只读表），覆盖全部界面文案、ASCII/数字/常用标点；不能替代完整 CJK 正文字体。无正文字体时界面仍可用，打开书返回 `ESP_ERR_READER_NO_FONT`。

## 2. 类型

```c
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "storage.h"
#include "esp_err.h"

#define FONT_CATALOG_MAX_FACES 16u /* 一次目录最多列出的有效字体数；按排序后取前 16 个 */
#define FONT_FACE_NAME_MAX     64u /* 显示名 UTF-8 最大字节数（含 NUL） */
#define FONT_PATH_MAX          STORAGE_PATH_MAX
#define FONT_RENDER_VERSION    1u  /* hinting/取整/阈值规则版本；进入 layout_key */

/* 只读字体描述符：由 font_catalog_scan() 生成，可被 app 复制；face_id 在所有扫描中稳定。 */
typedef struct {
    uint32_t face_id;          /* 稳定、非 0 的 32 位标识（内容指纹 + 规范化 family/style） */
    uint32_t font_version;     /* 字体文件内容版本指纹（大小 + 头/中/尾采样） */
    char display_name[FONT_FACE_NAME_MAX]; /* 名称表 family/style，失败用 basename；UTF-8 */
    char path[FONT_PATH_MAX];  /* UTF-8、NUL 结尾的 VFS 路径，如 /sdcard/fonts/noto.ttf */
} font_face_descriptor_t;

typedef struct font_catalog  font_catalog_t;  /* reader 任务独占；描述符数组 + 数量 */
typedef struct font_provider font_provider_t; /* reader 任务独占；字体引擎与有界缓存 */
typedef struct font_face     font_face_t;     /* 绑定一个描述符与本像素字号；含引擎状态 */

typedef struct {
    uint32_t face_id;
    uint32_t font_version;
    uint16_t pixel_size;       /* 本次打开时绑定的字号（18/22/26/30） */
    uint16_t ascent;           /* 行框顶到基线的像素数（向上取整，规则属 FONT_RENDER_VERSION） */
    uint16_t descent;          /* 基线到行框底的像素数 */
    uint16_t line_gap;         /* 推荐行间距（像素，可为 0） */
    uint16_t space_advance;    /* 空格的基线前进量（像素） */
    uint16_t missing_advance;  /* 全部回退都缺字时的占位前进量（像素） */
    uint32_t glyph_count;      /* 字体文件声明的 glyph 数（非 RAM 占用；仅诊断） */
} font_face_info_t;

typedef struct {
    uint16_t width, height;        /* 1-bit 位图像素尺寸；>0 */
    int16_t bearing_x, bearing_y;  /* 位图左/顶部相对笔原点的像素偏移；bearing_y 向上为正 */
    uint16_t advance_x;            /* 笔前进量（像素，>=1） */
    uint16_t bitmap_stride;        /* 每行字节数 == (width+7)/8 */
    uint32_t bitmap_bytes;         /* == bitmap_stride * height */
} font_glyph_info_t;

typedef struct {
    font_glyph_info_t info;
    uint8_t *bitmap;               /* 指向调用者提供的 bitmap_buf；1=墨、0=背景、MSB 在左 */
} font_glyph_t;

typedef struct {
    uint32_t cache_bytes;          /* 已栅格化字形缓存预算；0 使用默认 256 KiB；超出允许范围返回 ESP_ERR_INVALID_ARG */
} font_provider_config_t;
```

> `face_id`/`font_version` 是非安全用途的 32 位指纹：相同内容（同一字体文件与规范化 family/style）在重启、移动路径后仍相同；重复 `face_id` 的字体在目录中去重。`display_name` 不保证唯一，UI 至少显示名称，重名时可按路径尾部/序号消歧。

## 3. 字体目录 API

```c
/* 扫描 font_dir（如 "/sdcard/fonts"）下的 *.ttf/*.otf，验证并读取名称表/基本度量，生成只读描述符：
 * - 忽略隐藏/临时文件、不支持的字体和损坏字体（记录计数/日志，不返回错误，不阻塞其余字体）；
 * - 目录不存在/为空：返回 ESP_OK + 空目录（count=0）；参数为空：INVALID_ARG；
 * - 真正 I/O 失败：ESP_ERR_READER_IO；内存不足：ESP_ERR_NO_MEM；
 * - 只读取头部/名称/必要表元数据，不栅格化字形、不载入完整字体；
 * - 结果按 display_name 再按 path 的 UTF-8 稳定排序，取前 FONT_CATALOG_MAX_FACES 个有效字体；
 * - 可重复调用替代旧目录；同一扫描期间不共享可变状态。上下文：reader task。 */
esp_err_t font_catalog_scan(const char *font_dir, font_catalog_t **out_catalog);
size_t font_catalog_count(const font_catalog_t *catalog); /* 0..FONT_CATALOG_MAX_FACES */
/* index 越界 → ESP_ERR_NOT_FOUND；描述符值复制到调用者结构。 */
esp_err_t font_catalog_get(const font_catalog_t *catalog, size_t index,
                           font_face_descriptor_t *out_face);
/* face_id 不在目录中 → ESP_ERR_NOT_FOUND；成功复制描述符。 */
esp_err_t font_catalog_find(const font_catalog_t *catalog, uint32_t face_id,
                            font_face_descriptor_t *out_face);
void font_catalog_destroy(font_catalog_t *catalog); /* NULL 安全 */
```

- 字体目录快照通过 `reader_service_scan_fonts()` 的 `READER_EVENT_FONT_LIST` 交给 app（[reader.md](reader.md)）；app 只存描述符副本，不调用上述 catalog API。
- 目录扫描不修改任何正在使用的 face；新目录在完整扫描成功后替换。`font_face_open()` 打开描述符时再次核对文件内容指纹与描述符的 `face_id/font_version`，不一致返回错误（文件在扫描后被替换，需重新扫描目录）。

## 4. 字体引擎/字体面 API

```c
/* 创建 engine/provider：一次性分配字体引擎池支持、缓存与状态；cfg==NULL 使用默认值。
 * cache_bytes 只可调小/在允许上限内；不得扩大总 PSRAM 预算。失败：INVALID_ARG/NO_MEM。 */
esp_err_t font_provider_create(const font_provider_config_t *config,
                               font_provider_t **out_provider);

/* 释放 provider；调用前必须关闭所有通过 font_face_open 打开的 face（内置借用 face 随 provider 释放）。 */
void font_provider_destroy(font_provider_t *provider);

/* 用目录描述符和像素字号打开正文字体面：
 * - pixel_size 必须是 18/22/26/30 之一（本版字号档位）；非法 → INVALID_ARG；
 * - 文件不存在/被移走/指纹不匹配 → ESP_ERR_READER_NO_FONT（app 应重新扫描目录并提示）；
 * - 结构损坏/表越界 → ESP_ERR_READER_FORMAT；不支持的封装 → ESP_ERR_NOT_SUPPORTED；
 * - 引擎池/资源不足 → ESP_ERR_NO_MEM；参数为空 → INVALID_ARG。
 * 不加载整份字体；只建立流、验证目录并绑定该字号。成功 *out_face 由 font_face_close() 释放。
 * 上下文：reader task。 */
esp_err_t font_face_open(font_provider_t *provider, const font_face_descriptor_t *descriptor,
                         uint16_t pixel_size, font_face_t **out_face);

/* 关闭正文 face；指针立即失效。NULL 安全；不要传内置借用 face。 */
void font_face_close(font_face_t *face);

/* 读取当前 face 的像素度量；info->pixel_size == 打开时字号，face_id/font_version 与描述符一致。 */
esp_err_t font_face_get_info(const font_face_t *face, font_face_info_t *out_info);

/* 取得同字号内置回退字形的借用 face（18/22/26/30 均提供）；不要对它调用 font_face_close()。
 * pixel_size 非法 → INVALID_ARG；无该档回退（实现缺陷）→ NOT_FOUND。 */
esp_err_t font_provider_get_builtin_face(font_provider_t *provider, uint16_t pixel_size,
                                         font_face_t **out_face);

/* 取一个码点的字形并栅格化到调用者缓冲：
 * - codepoint 必须是合法 Unicode 标量值（0..0x10FFFF 非代理区）；否则 INVALID_ARG；
 * - 用 face 绑定的 pixel_size 按 FONT_RENDER_VERSION 取轮廓、栅格化 8-bit 覆盖率、阈值化为 1-bit；
 * - bitmap_buf 至少容纳 bitmap_bytes；不足返回 ESP_ERR_INVALID_SIZE，不越界写；
 * - 成功：bitmap_buf 填 1=墨 位图，out_glyph->bitmap=bitmap_buf，info 填宽高/stride/bearing/advance；
 * - 本 face 没有该码点：ESP_ERR_NOT_FOUND（不修改 bitmap_buf），调用者按回退链换下一个 face；
 * - 引擎池不足/读字体表失败：ESP_ERR_NO_MEM/ESP_ERR_READER_IO；不把不完整字形当成功。
 * 不保留对内部缓存的引用；外层 page_job 独立拥有输出副本。上下文：reader task。 */
esp_err_t font_provider_get_glyph(font_provider_t *provider, font_face_t *face,
                                  uint32_t codepoint, uint8_t *bitmap_buf,
                                  size_t bitmap_cap, font_glyph_t *out_glyph);

```

| 函数 | 失败后的状态 | 备注 |
| --- | --- | --- |
| `font_provider_create` | 不留下引擎/缓存/池泄漏 | 分配失败 `ESP_ERR_NO_MEM`；非法配置 `ESP_ERR_INVALID_ARG` |
| `font_provider_destroy` | provider 与其内置借用 face 失效 | 调用者有外部 face 未关属于调用者错误（实现可断言/记录） |
| `font_face_open` | 不留下半开流/face；保持之前有效 face 不受影响 | 失败不改变调用者目录/设置；app 按 FR-FONT-003 提示/回退 |
| `font_face_close(NULL)` | 无操作 | 禁止传内置借用 face |
| `font_provider_get_glyph` | `out_glyph` 未定义、失败不保证修改位图（但绝不越界）；调用者走回退/错误 | 缺字 `ESP_ERR_NOT_FOUND`；错误不应导致整本 session 被无条件破坏，由 reader 服务决定是否保留旧页 |

## 5. 回退、缓存与生命周期

回退顺序固定：

1. 当前正文字体面 `font_provider_get_glyph(face, cp, ...)`；
2. `ESP_ERR_NOT_FOUND` 时用同像素字号的内置回退面 `font_provider_get_builtin_face(provider, pixel_size, &fallback)` 再取；
3. 仍缺字：用内置回退面的替代字形（若内置也不覆盖该码点，由 layout 用 `missing_advance` 的确定占位方块/字符）；不得临时改变已定行宽。
4. 除 `ESP_ERR_NOT_FOUND` 外的错误（I/O、内存、格式）不得被静默当缺字处理成占位：设置/切换时把错误返回 reader 服务并保持上一有效页面/设置；渲染某页失败时 `PAGE_READY` 不得伪装成功。

缓存与引擎内存：

- provider 的已栅格化字形缓存由固定 256 KiB PSRAM 块池实现，键为 `(face_id, font_version, pixel_size, codepoint, FONT_RENDER_VERSION)`；LRU 淘汰只影响速度，不影响结果。
- 字体表窗口/face 状态/glyph slot/栅格工作区全在 384 KiB PSRAM 字体引擎池中；16 KiB 内部 SRAM 只做热索引/小字形临时缓冲。二者均有固定上限，不能按整页字形数/整本书/整个字体增长；字体引擎不能绕过预算调用通用 `malloc`。
- 输出位图复制的内存归调用者（`page_job` 槽/文本布局缓冲）；关闭 face、刷新字体目录或释放 provider 不能让已返回的 page_job 字形副本失效。

## 6. 最小调用序列（reader 服务内部）

```c
/* 1) 扫描字体目录，得到描述符；真实服务把描述符经 READER_EVENT_FONT_LIST 交给 app */
font_catalog_t *catalog = NULL;
ESP_ERROR_CHECK(font_catalog_scan("/sdcard/fonts", &catalog));
font_face_descriptor_t desc;
if (font_catalog_count(catalog) == 0 || font_catalog_get(catalog, 0, &desc) != ESP_OK) {
    /* 无正文字体：UI 可用；打开书返回 ESP_ERR_READER_NO_FONT */
}

/* 2) settings.font_face_id==0 选目录首项；非 0 用 font_catalog_find() 查找 */
font_provider_t *provider = NULL;
ESP_ERROR_CHECK(font_provider_create(NULL, &provider));
font_face_t *body = NULL;
esp_err_t err = font_face_open(provider, &desc, /*pixel_size=*/22, &body);
if (err != ESP_OK) { /* 按 FR-FONT-003：提示；保持旧页/旧设置或回退首个有效字体 */ }

font_face_t *fallback = NULL;
ESP_ERROR_CHECK(font_provider_get_builtin_face(provider, 22, &fallback));
font_face_info_t info;
ESP_ERROR_CHECK(font_face_get_info(body, &info)); /* 度量来自动态字体+该字号 */

uint8_t *glyph_buf = /* 本页 page_job 槽中的字形缓冲区 */;
size_t glyph_cap = /* 该缓冲区容量 */;
font_glyph_t glyph;
err = font_provider_get_glyph(provider, body, 0x4E2D /* 中 */, glyph_buf, glyph_cap, &glyph);
if (err == ESP_ERR_NOT_FOUND) {
    err = font_provider_get_glyph(provider, fallback, 0x4E2D, glyph_buf, glyph_cap, &glyph);
}
/* GET_OK: 把 glyph.info 与 glyph_buf 的字形位图交给 layout 生成放置项（不引用 provider 缓存） */

font_face_close(body);
font_provider_destroy(provider);
font_catalog_destroy(catalog);
```

**字体实时切换**：设置界面的字体循环/预览/取消/保存由 reader 服务与 app 按 [reader.md](reader.md) 和 [app-ui.md](app-ui.md) 的 `scan_fonts()`、`FONT_LIST`、`apply_settings()` 流程实现；每次 `apply_settings` 用新 `font_face_id` 选择目录描述符、用新字号打开 `font_face_t`、清相关字形缓存键并重排当前页（以当前页 `start` 为锚点）。不需要重新打开书/重启设备。源文件删除后 `font_face_open()` 返回错误，调用者保持旧页并提示；app 在下次打开/重新扫描后按 FR-FONT-003 回退到首个有效字体。

**实现约束**：字体引擎不能把整个字体文件读进 PSRAM，不能依赖 PC 端字形包或字体子集生成工具；P0 验证字体包括 2 个可再分发的测试 TTF/OTF（其中一个刻意缺字）和 1 个坏字体，黄金测试校验目录排序、`face_id` 稳定性、按字号栅格化的位图/度量以及错误回退（见设计 §7、AC-17）。
