# 文档 API：文档源、定位符、格式适配器、TXT 与 EPUB

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/reader/include/document.h`、`doc_txt.h`、`doc_epub.h`。
> 相关设计：[design.md](../design.md) §4.4；相关需求：FR-DOC-001–007、FR-IMG-001/005、FR-LAYOUT-002/004/005、NFR-MEM-002。
> 调用上下文：`doc_manager_*` 在创建服务任务前初始化，注册表此后只读；每个 `doc_reader_t` 及其适配器/blob 实例是**单使用者**对象，只在创建它的任务里使用（正常阅读在 reader 任务；书库元数据探测在 library 任务，二者不共享实例）。文档层不依赖 `gfx`、`display` 或 FreeRTOS。

## 1. 定位符、数据模型与文档源

```c
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "storage.h"

typedef struct doc_reader doc_reader_t; /* 定义见 §3；每个实例只在创建它的任务里使用 */

#define DOC_TEXT_BUF_MIN 8u       /* next_block 的 text_cap 下限，至少能容纳一个 4 B UTF-8 字符 */
#define DOC_LOCATOR_RESERVED 0u

/* 阅读定位符。TXT 与 EPUB 的字段语义见 §1.1；reserved 必须为 0。 */
typedef struct {
    uint16_t resource_id;  /* TXT 为 0；EPUB 为 spine 内资源序号（0-based） */
    uint16_t reserved;     /* 必须为 0 */
    uint32_t block_offset; /* TXT：行首原始文件字节偏移；EPUB：解压后 XHTML 流中的块起始字节偏移 */
    uint32_t text_offset;  /* 块内 UTF-8 字节偏移（码点边界）；IMAGE 块为 0 */
} doc_locator_t;

#define DOC_LOCATOR_ZERO ((doc_locator_t){ 0, 0, 0, 0 })

static inline bool doc_locator_equal(doc_locator_t a, doc_locator_t b)
{
    return a.resource_id == b.resource_id && a.reserved == b.reserved &&
           a.block_offset == b.block_offset && a.text_offset == b.text_offset;
}

/* IMAGE 块引用的二进制资源的适配器私有引用；length==0 表示“到资源末尾/未知”。 */
typedef struct {
    uint16_t resource_id;  /* 适配器定义：EPUB 可为 manifest 资源编号；TXT 不使用 */
    uint16_t reserved;     /* 必须为 0 */
    uint32_t offset;       /* 资源内字节偏移（对已解压/解码后的资源字节流） */
    uint32_t length;       /* 0=未知；非 0=可用字节数，仅作提示，不用于分配 */
} doc_blob_ref_t;
```

`DOC_LOCATOR_ZERO` 对任何适配器都表示“文档开头”，`doc_reader_open()` 后的初始位置即它。定位符必须满足：

- 在相同 `book_id + content_version` 及相同文档映射规则版本下稳定；不得依赖内存地址、进程/重启或未持久化状态。
- `resource_id` 指向文本资源；`(block_offset, text_offset)` 对应确定的 UTF-8 字符位置，`text_offset` 必须落在码点边界。`block_offset` 是块起点，排版器可在同块内把 `text_offset` 增加已消耗的 UTF-8 字节数来构造下一页起点；块用完则采用下一块返回的 `locator`。
- 排版器不解释资源内容，只保存/比较定位符并调用 `seek()`。无效 `reserved`/越界偏移返回 `ESP_ERR_INVALID_ARG` 或 `ESP_ERR_READER_FORMAT`。

### 1.1 两种内置格式的定位符语义

| 字段 | TXT | EPUB |
| --- | --- | --- |
| `resource_id` | 恒 0 | 当前 spine 项序号（0-based；按 spine 阅读顺序） |
| `block_offset` | 去掉 UTF-8 BOM 后原文件中该行行首的字节偏移 | 当前 XHTML 文档**解压后字节流**中该块起始偏移（同一 spine 项的稳定流） |
| `text_offset` | 行内容内的 UTF-8 字节偏移；0=行首，行内容字节数=行尾 | 该块提取出的 UTF-8 文本内字节偏移；IMAGE/BREAK 块为 0 |
| `seek()` | 重新定位到该行的指定字节位置 | 重新打开该 spine 的 XHTML 并流式解析到 `block_offset`，再从 `text_offset` 对应的文本位置继续 |

EPUB 的 `block_offset` 是**适配器映射规则**的一部分：HTML 实体解码、忽略的隐藏节点等都会影响“解压流中的块起点”，但不会改变同一内容版本、同一映射规则下定位符的稳定性。改动 XHTML/CSS 映射规则必须提升 `rules_version` 并使旧页索引失效。

### 1.2 文档源（借用给适配器）

```c
#include "storage.h"

typedef struct {
    void *ctx;
    /* 从 offset 开始读最多 len 字节；成功时 *out_read 为 0..len（0=EOF）。 */
    esp_err_t (*read_at)(void *ctx, uint64_t offset, void *buf, size_t len, size_t *out_read);
    esp_err_t (*get_size)(void *ctx, uint64_t *out_size);
    /* 释放 ctx 并对底层 storage_file_t 调用 storage_close()；只调用一次。 */
    void (*close)(void *ctx);
} doc_source_t;

/* 用 storage_file_t 构造 source：成功接管 file 所有权，失败时 file 仍归调用者。 */
esp_err_t doc_source_from_storage_file(storage_file_t *file, doc_source_t *out_source);
```

| 项目 | 约定 |
| --- | --- |
| 构造 | `doc_source_from_storage_file(file, out_source)` 成功接管 `file`；`out_source` 非空；`ctx` 由实现持有，只能通过 `close(ctx)` 释放 |
| 读接口 | `read_at` 只做随机读取，不改变适配器可见位置；短读合法（`*out_read < len`）；`offset` ≥ 文件大小则 `*out_read=0, ESP_OK`；I/O 失败返回 `ESP_ERR_READER_IO` |
| 生命周期 | 适配器只借用 source；`doc_reader` 在适配器 `close()` 之后调用 `source->close(ctx)`。适配器不能在 reader 生命周期之外保存 `buf`/`ctx`；已打开的 blob 必须先关闭（§2.2） |
| 线程 | source/适配器只在创建它的任务使用；同一 `doc_reader_t` 不能并发访问 |

## 2. 块、元数据、二进制资源与格式适配器

```c
typedef enum {
    DOC_BLOCK_TEXT = 0,      /* 正文段落；可跨多个分块 */
    DOC_BLOCK_HEADING = 1,   /* 标题；heading_level 1..6，可跨多个分块 */
    DOC_BLOCK_BREAK = 2,     /* 强制换页；单块，text_len=0 */
    DOC_BLOCK_IMAGE = 3      /* 块级图片；单块，使用 blob/text(alt) */
} doc_block_kind_t;

#define DOC_BLOCK_FLAG_FIRST 0x01u /* 当前返回的是该逻辑块的第一块 */
#define DOC_BLOCK_FLAG_LAST  0x02u /* 当前返回的是该逻辑块的最后一块 */
#define DOC_STYLE_NONE       0x00u /* V1.0 必须为 0；P1 强调/对齐样式预留位 */

typedef struct {
    doc_block_kind_t kind;
    uint8_t flags;             /* FIRST | LAST 等 */
    uint8_t heading_level;     /* TEXT 为 0；HEADING 为 1..6；其它为 0 */
    uint8_t style_flags;       /* V1.0 必须为 DOC_STYLE_NONE；P1 保留 */
    doc_locator_t locator;     /* 本块/本分块在阅读流中的位置 */
    char *text;                /* 指向调用者 text_buf：TEXT/HEADING 的正文或 IMAGE 的 alt 文本 */
    uint32_t text_len;         /* 本分块 UTF-8 字节数；不保证 NUL 结尾；BREAK/无 alt 的 IMAGE 可为 0 */
    doc_blob_ref_t blob;       /* 仅 IMAGE 有效；其它 kind 必须清零 */
    uint16_t image_width_hint; /* 仅 IMAGE：源宽提示，0=未知；只用于占位布局，不可用于分配内存 */
    uint16_t image_height_hint;/* 仅 IMAGE：源高提示，0=未知；只用于占位布局，不可用于分配内存 */
} doc_block_t;

#define DOC_FORMAT_ID_MAX     8u
#define DOC_METADATA_TITLE_MAX  128u
#define DOC_METADATA_AUTHOR_MAX 96u
#define DOC_METADATA_LANG_MAX   16u

typedef struct {
    char format_id[DOC_FORMAT_ID_MAX];     /* "txt" / "epub" */
    char title[DOC_METADATA_TITLE_MAX];    /* UTF-8，空串表示未知 */
    char author[DOC_METADATA_AUTHOR_MAX];  /* UTF-8，空串表示未知 */
    char language[DOC_METADATA_LANG_MAX];  /* BCP-47/OPF 语言码，空串表示未知 */
} doc_metadata_t;

typedef struct doc_blob_reader doc_blob_reader_t; /* 不透明；只能由 doc_blob_read/close 操作 */
```

### 2.1 `next_block()` 的分块语义（所有适配器必须遵守）

1. **TEXT/HEADING**：每次调用写一个完整 UTF-8 码点边界切出的分块到 `text_buf`（`text_cap >= DOC_TEXT_BUF_MIN`）；`out_block->text=text_buf`、`text_len>0`。逻辑块大于缓冲时拆成多个连续分块：第一块 `FIRST`、中间无标志、最后一块 `LAST`；单块同时有 `FIRST|LAST`。每个分块 `locator` 指向自己第一个字节；`kind/heading_level/style_flags` 在同一逻辑块内保持一致。正文不含结尾换行；空行/纯空白不产生空 TEXT 块。TEXT/HEADING 文本可包含 `'\n'`（U+000A）表示**段内强制换行**（如 EPUB `<br>`）：排版器在换行处开始新行但保持同一段落/缩进规则；TXT 适配器不产出正文 `'\n'`（TXT 换行是块分隔）。`DOC_BLOCK_BREAK` 专指强制换页，不等同于 `<br>`。
2. **BREAK**：`text_len=0`、`*out_has_block=true`、`flags=FIRST|LAST`、`text` 可等于 `text_buf`；不要求写入任何文本；`locator` 指向强制换页发生的位置（插在哪个块前由适配器定位符定义；排版器在此结束当前页）。
3. **IMAGE**：单个完整块，`flags=FIRST|LAST`、`text` 写入 alt 文本（可为空，最多 `text_cap` 字节，按 UTF-8 码点边界截断，`text_len` 为实际长度）、`blob` 为资源引用、`image_width_hint/image_height_hint` 可为 0。IMAGE 不拆分分块，调用一次后阅读位置到该图片之后；排版器若因页满延后到下一页，用 `locator` 重新 `seek()` 后再读一次本块（适配器必须支持）。
4. 到文档末尾且无更多块：返回 `ESP_OK`、`*out_has_block=false`，`out_block` 内容未定义；之后重复调用仍为 EOF，直到 `seek()`。参数非法/`text_cap < DOC_TEXT_BUF_MIN` 返回 `ESP_ERR_INVALID_ARG`/`ESP_ERR_INVALID_SIZE`，且不修改 reader 状态。
5. 适配器错误：编码错误 `ESP_ERR_READER_ENCODING`、结构损坏 `ESP_ERR_READER_FORMAT`、DRM/加密 `ESP_ERR_READER_DRM`、I/O `ESP_ERR_READER_IO`。错误后 reader 必须丢弃当前页任务让 app 显示错误；`seek()` 可重新尝试。错误不能以“部分成功块”返回。

### 2.2 二进制资源（blob）接口

```c
/* 当前 reader 的适配器打开 blob 指向的资源字节流。blob 为 IMAGE 块的资源引用或适配器可选资源；
 * 成功返回独立于阅读游标的只读 blob 句柄，必须用 doc_blob_close() 关闭。上下文：reader/library task。 */
esp_err_t doc_reader_open_blob(doc_reader_t *reader, doc_blob_ref_t blob, doc_blob_reader_t **out_blob);

/* 向前读最多 len 字节；成功时 *out_read 可为 0（EOF）或 1..len；不回退。 */
esp_err_t doc_blob_read(doc_blob_reader_t *blob, void *buf, size_t len, size_t *out_read);

/* 关闭 blob 并释放其状态（允许 NULL）。调用 doc_reader_close() 前必须关闭全部未关闭 blob。 */
void doc_blob_close(doc_blob_reader_t *blob);
```

- EPUB 的 blob 为 ZIP 条目解压后的原始图片字节；TXT 不产出 blob。blob 的读取只在当前任务串行进行；不能把一个 blob 句柄跨任务传递。
- 错误语义同文档读取：参数非法 `INVALID_ARG`、I/O 错误 `ESP_ERR_READER_IO`、加密/不支持 `ESP_ERR_READER_DRM`/`NOT_SUPPORTED`。`doc_blob_read` 读到 EOF 返回 `ESP_OK` 且 `*out_read=0`。
- blob 资源的大小不受 `text_cap` 限制；上层图片解码器（[image.md](image.md)）流式消费它，不能为了读取 blob 而把它全部复制进 RAM。
- `doc_reader_close()` 在有未关闭 blob 时是调用者错误（实现可拒绝/断言）；不会隐式释放它们。

### 2.3 格式适配器函数表

```c
typedef struct {
    const char *id;            /* 静态生命周期的格式 id："txt"、"epub" */
    /* 仅按路径/扩展名判断能否处理；不读文件。大小写不敏感。 */
    bool (*matches)(const char *path);
    /* 打开适配器状态。source 借用；成功后 *out_state 归 doc_reader 所有。
     * 必须填好元数据、初始阅读位置。 */
    esp_err_t (*open)(doc_source_t *source, void **out_state);
    /* 读取下一个块分块，语义见 §2.1。 */
    esp_err_t (*next_block)(void *state, char *text_buf, size_t text_cap,
                            doc_block_t *out_block, bool *out_has_block);
    /* 恢复到 locator；之后 next_block 从该位置开始读。 */
    esp_err_t (*seek)(void *state, doc_locator_t locator);
    /* 打开 blob 资源；成功返回由 doc_reader 统一关闭的 blob 句柄。 */
    esp_err_t (*open_blob)(void *state, doc_blob_ref_t blob, doc_blob_reader_t **out_blob);
    /* 读当前文档的元数据到调用者结构（UTF-8，空串=未知）。 */
    esp_err_t (*get_metadata)(void *state, doc_metadata_t *out_metadata);
    /* 只释放适配器状态，不关闭 source（所有 blob 必须已关闭）。 */
    void (*close)(void *state);
} doc_format_ops_t;
```

`doc_manager_init()` 自动注册 `doc_txt` 与 `doc_epub`（V1.0 的内置格式）；新适配器只需注册静态生命周期的 `doc_format_ops_t`（最多 4 个），不改 UI/显示/书库。`open_blob` 若格式没有二进制资源，可实现为返回 `ESP_ERR_NOT_SUPPORTED`；`get_metadata` 必须可调用且不改变阅读位置。

## 3. 文档管理器和读取器

```c
/* 初始化格式管理器（幂等）并注册内置 TXT/EPUB 适配器。上下文：init（任务启动前）。 */
esp_err_t doc_manager_init(void);
/* 注册一个静态生命周期的适配器表；最多 4 个；重复 id 返回 ESP_ERR_INVALID_STATE。
 * 上下文：init（任务启动前）。 */
esp_err_t doc_manager_register_format(const doc_format_ops_t *ops);

/* 打开一个书文件（storage_open READ → source → 第一个 matches 的适配器）。
 * 成功时 *out_reader 由调用者用 doc_reader_close() 释放。上下文：reader/library task（实例不共享）。 */
esp_err_t doc_reader_open(const char *path, doc_reader_t **out_reader);

/* 读当前文档元数据；不改变阅读位置。上下文：同 reader_open。 */
esp_err_t doc_reader_get_metadata(const doc_reader_t *reader, doc_metadata_t *out_metadata);

/* 移动到指定定位符；DOC_LOCATOR_ZERO 返回文档开头（不是当前 reader 的临时开头）。 */
esp_err_t doc_reader_seek(doc_reader_t *reader, doc_locator_t locator);

/* 从当前位置读下一个分块；text_buf 至少 DOC_TEXT_BUF_MIN。成功返回 ESP_OK；
 * *out_has_block=false 表示 EOF。上下文：创建该 reader 的任务。 */
esp_err_t doc_reader_next_block(doc_reader_t *reader, char *text_buf, size_t text_cap,
                                doc_block_t *out_block, bool *out_has_block);

/* 打开二进制资源/blob（见 §2.2）；blob 未关闭时不能关闭 reader。 */
esp_err_t doc_reader_open_blob(doc_reader_t *reader, doc_blob_ref_t blob, doc_blob_reader_t **out_blob);
esp_err_t doc_blob_read(doc_blob_reader_t *blob, void *buf, size_t len, size_t *out_read);
void doc_blob_close(doc_blob_reader_t *blob);

/* 关闭适配器状态与 source（包括 storage 文件句柄）；允许 NULL；必须先关闭所有 blob。 */
void doc_reader_close(doc_reader_t *reader);
```

错误约定：

- `doc_reader_open()`：文件不存在 `ESP_ERR_NOT_FOUND`，后缀非 `.txt/.epub` 或无适配器 `ESP_ERR_NOT_SUPPORTED`，DRM/加密 EPUB `ESP_ERR_READER_DRM`，损坏容器/OPF/XHTML `ESP_ERR_READER_FORMAT`，编码问题 `ESP_ERR_READER_ENCODING`，I/O `ESP_ERR_READER_IO`，内存不足 `ESP_ERR_NO_MEM`。打开失败不留下 reader/半开文件。
- `doc_reader_seek()`：非法 `reserved`/越界偏移 `ESP_ERR_INVALID_ARG` 或 `ESP_ERR_READER_FORMAT`；定位到非法 UTF-8 `ESP_ERR_READER_ENCODING`；成功后覆盖之前 EOF 状态。
- `doc_reader_close(NULL)` 安全；close 后任何调用都是调用者错误（实现可断言）。`doc_reader_get_metadata()` 不分配内存；结果在结构体内 NUL 结尾。

**格式识别不在 UI 层做**：扩展/探测规则由 `matches` 与适配器负责；新增格式只注册 `doc_format_ops_t`，不修改 reader 服务、library 或 UI。V1.0 内建 `matches` 仅接受大小写不敏感的 `.txt` 与 `.epub`。

## 4. TXT 适配器（`doc_txt.h` / `doc_txt.c`）

`doc_txt` 在 `doc_manager_init()` 自动注册；测试/白盒可使用：

```c
/* 返回内置 TXT 适配器的静态函数表。matches 只接受大小写不敏感的 ".txt"。 */
const doc_format_ops_t *doc_txt_format_ops(void);
```

| 项目 | 规则 |
| --- | --- |
| 接受编码 | UTF-8（开头可有 `EF BB BF` BOM，跳过且不计入 `block_offset`）与 GB18030/GBK。编码判定：打开时有 UTF-8 BOM → UTF-8；UTF-16/UTF-32 BOM → `ESP_ERR_READER_ENCODING`；无 BOM 时只校验有界前缀（`doc_txt.h` 的 `DOC_TXT_PROBE_BYTES`，初值 64 KiB）：严格 UTF-8 合法则锁定 UTF-8（纯 ASCII 视为 UTF-8），否则锁定 GB18030/GBK。锁定后整本不再切换编码；后续无法解码/字符中间截断 → `ESP_ERR_READER_ENCODING`。探测不得预读整本大文件 |
| 换行/段落 | 识别 LF、CRLF、CR，统一视为行分隔且不进入正文 `text`；每个内容非空行是一个 `DOC_BLOCK_TEXT`（空行跳过）；行首行尾普通空格保留，不做 Markdown 解析；不产出 HEADING/BREAK/IMAGE |
| 分块 | 长行按 UTF-8 码点边界切成多个 `DOC_BLOCK_TEXT` 分块，`FIRST/LAST` 标记段落边界；`heading_level=0, style_flags=0`，blob 清零，hints=0 |
| 定位符 | `resource_id=0, reserved=0`；`block_offset` = 该行首字节在去掉 BOM 后的原文件绝对偏移；`text_offset` = 行内容内已消耗 UTF-8 字节数（0=行首；行内容字节数=行尾）。`seek()` 重新从该行 `block_offset` 定位 |
| 元数据 | `format_id="txt"`，title/author/language 为空串（书库用 basename 回退） |
| 错误 | I/O 失败 `ESP_ERR_READER_IO`；非法序列或 UTF-8 多字节字符被截断 `ESP_ERR_READER_ENCODING`；GB18030 误判为合法 UTF-8 前缀的极少数文件由有界前缀规则固定为 UTF-8（转换工具说明中建议转成 UTF-8 以避免歧义） |
| 资源 | 只保存 source、小解码状态与按需读缓冲，不缓存整章/整书；内存与文档大小无关 |

**定位符例子**：行 `"你好"` 的 `block_offset=100`；`text_offset=0` 从“你”开始，`text_offset=3` 从“好”开始，`text_offset=6` 为行尾（下一次 `next_block` 返回下一非空行）。跨行的下一页定位符取下一非空块的 `block_offset`、`text_offset=0`。

## 5. EPUB 适配器（`doc_epub.h` / `doc_epub.c`）

`doc_epub` 在 `doc_manager_init()` 自动注册（`doc_epub_format_ops()` 供白盒/测试）。它实现 FR-DOC-001、003–006 与 IMAGE 块产出，不涉及设备端转换工具。

| 项目 | V1.0 规则 |
| --- | --- |
| 容器 | 只读 ZIP：中央目录、`stored`(0)/`deflate`(8)，不支持加密条目、ZIP64/多卷等无需支持；拒绝加密标志或 `META-INF/encryption.xml` 声明加密 → `ESP_ERR_READER_DRM` |
| 文本编码 | container/OPF/XHTML 按 XML 声明/BOM 接受 UTF-8 与 UTF-16，内部规范为 UTF-8；不支持的声明或非法字节 → `ESP_ERR_READER_ENCODING`；CSS 按 UTF-8（或 @charset 声明的受支持编码）解码，其它编码忽略/报可控错误 |
| 元数据/顺序 | `META-INF/container.xml` → OPF；读取 `dc:title`、`dc:creator/author`、`dc:language`、manifest、spine 阅读顺序；缺失/超长字段截断为空串/上限；`get_metadata` 用 `format_id="epub"`；不要求 NCX/nav 目录（P1） |
| XHTML → 块 | 流式 XML/XHTML 解析（不建 DOM）：`p/div/blockquote/li` 等 → `TEXT`；`h1`–`h6` → `HEADING` 对应 level；`br` 在 TEXT 文本中插入 `'\n'` 段内换行；`hr` 或强制换页 CSS → `BREAK`（强制换页）；`img` → `IMAGE`（alt 文本写入 `text`；`src` 解析为容器内资源，生成 `blob`；`width/height` 属性可填 hints）；未知标签透明展开；`head/script/style/noscript` 不产出正文；不执行脚本、不请求网络、不跟随外部实体 |
| 基础 CSS | 解析 `<style>`/内部/外部容器内 CSS 的简单选择器（标签、`.class`、`#id`，按特异性/后者覆盖，内联 `style` 优先）；P0 只让 `display:none` 与强制换页（`page-break-before/after: always` 等）影响输出；其它属性安全忽略且不丢正文；外部 URL、未知 at-rule、动态伪类忽略；`display:none` 子树完全不产出块 |
| 图片 | `img src` 仅解析到 EPUB 容器内 manifest 资源，不可访问外部 URL/`file:`/路径穿越；缺失/远程/不支持资源由图片管线形成占位+alt（FR-IMG-005）。IMAGE 的 `locator` 为块起点的阅读定位符；`blob` 指向解压后图片字节；`image_width_hint/height_hint` 来自属性或 0 |
| 限制/安全 | 条目数、路径长度、manifest/spine 数、单 XHTML 大小、压缩比/解压总量有固定上限（实现常量在 `doc_epub.h`）并返回受控错误；路径规范化拒绝 `..`/绝对路径；不开临时文件、不整本解压；解析失败资源必须回收 |
| 错误 | 加密/DRM → `ESP_ERR_READER_DRM`；缺 container/OPF、坏 CRC/压缩方法、越界、spine 指向不存在资源、坏 XHTML → `ESP_ERR_READER_FORMAT`；读/解压 I/O → `ESP_ERR_READER_IO`；不支持的 ZIP 变体/编码 → `ESP_ERR_NOT_SUPPORTED`/`ESP_ERR_READER_ENCODING`；错误不得返回半成功块 |
| 限制声明 | V1.0 不要求完整 EPUB3、固定版式（pre-paginated）、Media Overlays、音视频、脚本、远程资源、MathML、完整 CSS、目录/书签/链接跳转、DRM；这些能力不得隐含进 P0 验收 |

EPUB 的 `seek()` 在对应 spine 文档内重新流式解析到 `block_offset`；对已消费的阅读页重新取块时，IMAGE 块会再次返回同一个 `blob`（内容哈希/位置稳定）并由 layout 决定是否延后到下一页。`doc_reader_open_blob()` 返回的 blob 读取不会改变当前 XHTML 阅读游标，允许在正在排版某一页时打开图片。

**PC 导入转换（FR-DOC-007）不是设备 API**：`tools/ebook_import/` 在 PC 上把 DRM-free 的 PDF/MOBI/AZW3/FB2/HTML/Markdown 转为 EPUB 3，再交给 `doc_epub`。它不修改设备固件，输出 EPUB 必须通过 §5 的同一夹具；DRM/加密输入直接拒绝，不实现任何绕过。设备上的 `doc_format_ops_t` 不新增 PDF/MOBI 分支。

## 6. 错误与内存约定汇总

- **所有缓冲的生命周期**：`doc_block_t.text` 指向调用者传入的 `text_buf`，只在下一次 `doc_reader_*`/`doc_blob_*` 调用前有效；调用者立即复制/消费，不能把它存进 `page_job` 或异步事件。`doc_block_t.blob` 是值引用，可在之后用 `doc_reader_open_blob()` 打开；在 `doc_reader_close()` 前必须关闭所有 blob。`doc_metadata_t` 完全由调用者拥有。
- **资源释放**：适配器 `open()` 失败自行释放已分配状态；`doc_reader_open()` 失败负责关闭 source。`doc_reader_close()` 对 NULL 安全；关闭前未关的 blob 是调用者错误。`doc_blob_close(NULL)` 安全。
- **错误码映射**：编码错误 `ESP_ERR_READER_ENCODING`、格式损坏 `ESP_ERR_READER_FORMAT`、DRM/加密 `ESP_ERR_READER_DRM`、I/O `ESP_ERR_READER_IO`、不支持 `ESP_ERR_NOT_SUPPORTED`、缓冲太小 `ESP_ERR_INVALID_SIZE`；错误不会返回部分“成功”块，`out_has_block` 只在 `ESP_OK` 时有效。
- **内存上界**：文档适配器/压缩器只使用设计 §3.3 的 PSRAM 文档/图片工作池和调用者缓冲；不加载整本书/整个大文件到 RAM，不产生与资源大小线性增长的内部持久缓存。EPUB ZIP 目录/清单的固定上限属于实现常量并在主机单测覆盖。
- **格式安全边界**：不执行 EPUB/XHTML 脚本，不请求远程资源，不允许外部 DTD/实体扩展与路径穿越；不实现 DRM 解密；所有“未实现/不支持”返回明确错误或占位，不静默吞掉。
