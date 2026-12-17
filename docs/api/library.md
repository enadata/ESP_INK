# 书库与持久化 API：扫描、设置、进度

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/library/include/library.h`（公共基础类型在 `reader_types.h`，由 [api/README.md](README.md) 定义；文档元数据类型在 `document.h`）。
> 相关设计：[design.md](../design.md) §4.9、§4.5；相关需求：FR-LIB-001–007、FR-DOC-001/003/007、FR-FONT-003、FR-SET-001–003、FR-PROG-001–004、NFR-REL-001、NFR-REL-003。
> 角色：`app` 调用 `library_service_*` 并接收 `library_event_t`；`library_service` 在 library 任务中运行，独占书库扫描、NVS 写入和 LittleFS 进度双槽。扫描时可在 library 任务内创建临时的 `doc_reader` 读取 EPUB 元数据（依赖 `doc_manager_init()` 已按 [document.md](document.md) 完成，实例不共享）。扫描快照与进度记录的内存属于 library 任务。

## 1. 类型与常量

```c
#include "document.h"
#include "reader_types.h"
#include "storage.h"

#define LIBRARY_MAX_BOOKS     64u   /* 一次扫描/快照可容纳的书籍上限；超过返回 ESP_ERR_NO_MEM */
#define LIBRARY_TITLE_MAX     96u   /* UTF-8 标题最大字节数（含 NUL） */
#define LIBRARY_AUTHOR_MAX    64u   /* UTF-8 作者最大字节数（含 NUL） */
#define LIBRARY_PATH_MAX      STORAGE_PATH_MAX

typedef struct library_service library_service_t; /* 不透明；library 任务及回调 */

typedef struct {
    book_id_t book_id;            /* 文件大小 + 头/中/尾采样得到的稳定内容指纹 */
    uint32_t content_version;     /* 与 book_id 同源的版本号，文件内容变化即变化 */
    char format_id[DOC_FORMAT_ID_MAX]; /* "txt" / "epub"（来自文档适配器元数据） */
    char title[LIBRARY_TITLE_MAX];/* UTF-8：EPUB 取 OPF 标题，缺失/TXT 用去扩展名 basename；超长截断 */
    char author[LIBRARY_AUTHOR_MAX]; /* UTF-8：EPUB 取 OPF 作者，未知为空串 */
    char path[LIBRARY_PATH_MAX];  /* UTF-8，完整 VFS 路径 */
    bool readable;                /* false: .txt/.epub 仍列出但元数据/内容不可读/DRM，打开时返回明确错误 */
    bool has_progress;            /* 进度数据库中是否有该书的有效记录 */
    doc_locator_t progress_locator; /* has_progress 时有效；否则为 DOC_LOCATOR_ZERO */
} book_record_t;

typedef struct {
    const char *books_dir; /* 创建时复制的 UTF-8 路径，例如 "/sdcard/books"；不能为空 */
    const char *data_dir;  /* 内部可重建数据根目录，例如 "/littlefs/reader"；不能为空 */
} library_service_config_t;

typedef enum {
    LIBRARY_EVENT_SCAN_DONE = 0, /* 扫描完成；data.scan.books 仅在本次回调期间有效 */
    LIBRARY_EVENT_WRITE_DONE     /* 一批进度/设置写入持久化完成（成功或失败） */
} library_event_type_t;

typedef enum {
    LIBRARY_WRITE_PROGRESS = 0,
    LIBRARY_WRITE_SETTINGS
} library_write_kind_t;

typedef struct {
    library_event_type_t type;
    uint32_t request_id;  /* 对应请求；写入被合并时见 §3.2 */
    esp_err_t status;     /* 扫描/写入的最终结果；SCAN_DONE 可为 OK 或错误 */
    union {
        struct {
            const book_record_t *books; /* 只读借用：只在回调期间有效，app 必须复制 */
            size_t count;               /* 0..LIBRARY_MAX_BOOKS */
        } scan;
        struct {
            library_write_kind_t kind;
        } write;
    } data;
} library_event_t;

/* 在 library 任务上下文调用；不能阻塞等待 app，不能在其内调用 library_service_*。 */
typedef void (*library_event_cb_t)(const library_event_t *event, void *user_ctx);
```

`reader_settings_t`/`book_id_t` 定义见 [api/README.md](README.md) §3。`LIBRARY_TITLE_MAX`、`LIBRARY_AUTHOR_MAX`、`LIBRARY_MAX_BOOKS` 是固定容量的一部分：超过上限的书籍不静默丢弃，`SCAN_DONE.status = ESP_ERR_NO_MEM`，app 显示容量提示；需要增加上限必须同时修改设计 §3.3 的 64 KiB 元数据池预算。标题/作者超过各自缓冲时在 UTF-8 码点边界截断并 NUL 结尾。

## 2. 设置的同步辅助与加载

这些函数在 app 启动阶段/设置菜单中同步调用，不涉及任务间共享状态；默认值实现为 22 px、140%、24 px、字体 `READER_SETTINGS_DEFAULT_FONT_FACE_ID`（=0 表示自动选择字体目录中首个有效字体）。**字体目录由 reader 服务按 `font_dir` 扫描（[reader.md](reader.md)、[font.md](font.md)），不属于 library 配置/扫描。**

```c
void reader_settings_defaults(reader_settings_t *out_settings);

/* 检查 font_size_px∈{18,22,26,30}、line_spacing_pct∈[120,200] 且为 10 的倍数、
 * margin_px∈{16,24,32}、reserved==0。font_face_id 可以是 0（自动）或任意非 0 字体 ID：
 * 本函数只校验结构，不访问字体目录；目录是否存在/匹配由 reader_service 的 FONT_LIST/打开/应用结果判断。
 * 合法返回 ESP_OK，否则 ESP_ERR_INVALID_ARG。 */
esp_err_t reader_settings_validate(const reader_settings_t *settings);

/* 启动时从 NVS（namespace "reader", key "settings"）加载设置。
 * - 无记录/校验失败/损坏：返回默认值，*out_loaded=false（若 out_loaded 非 NULL）；
 * - 有效记录：*out_loaded=true；
 * - 参数为空：ESP_ERR_INVALID_ARG。NVS 读错误也走默认回退并返回 ESP_OK，记录日志；
 *   不允许因为设置损坏而阻断启动。上下文：init/app 启动阶段，library 任务启动前。 */
esp_err_t library_settings_load(reader_settings_t *out_settings, bool *out_loaded);
```

- `library_settings_load()` 只读；写入只走 library 服务的异步 API，避免 app 任务直接写 NVS。
- 任何从 NVS 外取得的 `reader_settings_t`（UI 修改后）在传入服务前都必须通过 `reader_settings_validate()`；服务会再次校验。`library_settings_load()` 不会把“已保存 `font_face_id` 对应字体丢失”当作设置损坏：app 收到 `READER_EVENT_FONT_LIST` 后按 FR-FONT-003 处理（保存 ID 不在目录且目录非空 → 回退 0/首个有效字体并提示；目录为空 → 打开书返回 `ESP_ERR_READER_NO_FONT`）。

## 3. 服务 API

```c
/* 创建 library 服务并启动任务。config 字符串按值复制；event_cb 必填。
 * 创建时打开/初始化内部 data_dir（目录不存在可创建）并尝试加载现有进度数据库；不扫描 SD。
 * 失败：参数错误 ESP_ERR_INVALID_ARG、内部文件系统/内存错误等；失败不留下任务/句柄。
 * 上下文：app 启动阶段。 */
esp_err_t library_service_create(const library_service_config_t *config,
                                 library_event_cb_t event_cb, void *user_ctx,
                                 library_service_t **out_service);

/* 发起书库扫描（若 SD 未挂载先尝试 storage_sd_mount()）。
 * 接受后返回 ESP_OK；已有扫描在途立即返回 ESP_ERR_READER_BUSY，不排队。
 * 扫描只识别 .txt 与 .epub；对每个文件计算 book_id/content_version，并用临时 doc_reader 探测元数据
 * （EPUB 的 title/author/language；TXT 回退 basename）。仅元数据字段缺失时用回退值并保持
 * readable=true；EPUB 结构错误/TXT 不可读/DRM 文件仍列出但 readable=false，打开时由 reader 服务
 * 返回明确错误；库扫描不在扫描阶段尝试解密。
 * 完成：LIBRARY_EVENT_SCAN_DONE：
 *   - 成功：status=ESP_OK，携带 books/count 快照（仅回调期间有效）；
 *   - SD 未挂载且重试失败：status=ESP_ERR_NOT_FOUND；挂载后读取 I/O 失败：status=ESP_ERR_READER_IO；
 *     这两种错误下 scan.books=NULL/count=0；
 *   - 超过书数/内存上限：status=ESP_ERR_NO_MEM。
 * 上下文：app task。 */
esp_err_t library_service_scan(library_service_t *service, uint32_t request_id);

/* 非阻塞提交进度。服务按 book_id 合并/防抖（同一书的连续请求只保留最后定位符），
 * 接受返回 ESP_OK；内部队列满返回 ESP_ERR_READER_BUSY（app 可在下一帧重试）。
 * 不在 app 任务里写 LittleFS；持久化完成/失败通过 LIBRARY_EVENT_WRITE_DONE(kind=PROGRESS)
 * 回调（合并时 request_id 为该批最后一次被接受请求的 id）。上下文：app task。 */
esp_err_t library_service_save_progress(library_service_t *service, uint32_t request_id,
                                        book_id_t book_id, doc_locator_t locator);

/* 校验并异步保存设置到 NVS；完成通过 LIBRARY_EVENT_WRITE_DONE(kind=SETTINGS) 回调。
 * 接受返回 ESP_OK；非法 settings 同步返回 ESP_ERR_INVALID_ARG；队列满返回 BUSY。 */
esp_err_t library_service_save_settings(library_service_t *service, uint32_t request_id,
                                        const reader_settings_t *settings);

/* 等待所有已接受的进度/设置写请求落盘（不等待扫描的输入读取）。成功返回 ESP_OK；
 * 任一写失败返回第一个错误码；等待超时返回 ESP_ERR_TIMEOUT（仍有后台写）。上下文：app task。
 * flush 会跳过尚未到期的防抖等待，立即要求写入；不可以在 library 回调内调用（会自等）。 */
esp_err_t library_service_flush(library_service_t *service, TickType_t timeout_ticks);

/* 销毁服务：要求没有在途扫描、没有未 flush 的写请求（否则返回 ESP_ERR_READER_BUSY），
 * 关闭进度数据库/文件、停止任务并释放缓冲。上下文：app 关机/test。 */
esp_err_t library_service_destroy(library_service_t *service);
```

### 3.1 扫描结果和调用约定

- `SCAN_DONE` 的 `books` 指向 library 任务内的快照缓冲，只在回调期间有效；app 在自己的事件结构中复制 `book_record_t` 数组（≤64 项）后再计算/绘制，不可保存回调指针。若 app 的回调队列满，app 必须按自己的有界策略丢弃/合并旧扫描快照，不能让 library 任务阻塞。无合法后缀/隐藏/临时文件不进入列表；EPUB 的标题/作者来自 OPF，TXT 用 basename 和空作者；`format_id` 供 UI/诊断区分格式，不能用于在 UI 中另写解析分支。
- 扫描成功时 app 应整体替换书库列表，而不是与旧列表合并；扫描失败（SD 不可用等）不得清空仍可用的旧列表，除非错误明确说明原有内容失效（SD 不在时旧缓存仍可展示为“离线列表”由 app 决定）。
- 扫描结果排序由 library 固定（标题/文件名的稳定 UTF-8 比较）；进度通过 `book_id` 查询进度数据库填充 `has_progress/progress_locator`；没有对应书时旧进度保留。
- app 不需要、也不能直接访问进度数据库；打开书时用 `book_record_t` 的 `has_progress/progress_locator` 构造 `reader_open_request_t`（[reader.md](reader.md)）。

### 3.2 写入合并、事件与完成性

- **进度**：`library_service_save_progress()` 只入队。library 任务按 book_id 合并连续请求，取最后定位符，在一个短防抖窗口后写进度库。提交成功/失败后回调 `LIBRARY_EVENT_WRITE_DONE { kind=PROGRESS, status, request_id=批内最后一次入队的 request_id }`。多个进度合并成一个事件是预期行为，app 不应等待每个 id 的单独 OK。失败事件必须显示/记录，不能静默吞掉；下一次进度请求会再次尝试写入最新定位符。
- **设置**：`library_service_save_settings()` 单独作为请求处理（不与设置类请求合并；连续多次以任务顺序写入，最后成功者生效），每个请求完成回调一次 `WRITE_DONE{kind=SETTINGS}`；失败时 NVS 中仍是上一个有效设置，app 应提示并保留/回滚 UI 显示到已保存值（或被明确告知保存失败）。
- `library_service_flush()` 阻塞等待已接受的写请求全部有最终结果（成功/失败）后返回；超时不代表写取消。`app` 在退出阅读页/进入休眠前必须调用它，并根据返回值决定是否能安全休眠（FR-PWR-001/FR-PROG-001）。
- 调用 `library_service_destroy()` 前 app 必须先 `flush`；若仍有未完成写或扫描，destroy 返回 `ESP_ERR_READER_BUSY`，不得强杀任务导致半写。

### 3.3 持久化实现契约（不暴露额外 API，但影响成功语义）

| 数据 | 存储 | 一致性要求 |
| --- | --- | --- |
| 设置 | NVS `reader/settings`，带 schema_version + CRC32 的 blob | 坏记录/无记录回退默认；写入成功后返回 WRITE_DONE OK；NVS 提交失败返回错误且旧值仍有效 |
| 进度 | `/littlefs/reader/progress.a`、`progress.b` 双槽，序号 + CRC + 每条记录校验 | 总是选择最高有效 seq 的槽；写当前非活动槽后 sync；只有新槽完整写入才视为提交。读到旧槽/坏槽时不能覆盖唯一有效进度（FR-PROG-002，NFR-REL-001） |
| 书库列表 | app 内存快照（可重建，不跨重启持久化） | 每次启动/刷新重新扫描；扫描失败保留 app 已有列表（§3.1） |
| 页索引缓存 | `/littlefs/reader/index/`，reader 服务直接管理（[layout.md](layout.md) §4） | 按 book_id+content_version+layout_key+CRC 校验；损坏/不匹配时丢弃重建，不影响进度 |

进度写入时不得修改书籍文件或 SD 上的原文件；`storage_rename` 仅用于同一文件系统内的临时文件→正式文件原子替换；`fsync` 失败必须返回错误而非报告成功。权限/空间不足、LittleFS 写保护等错误映射为 `ESP_ERR_READER_IO` 并在 WRITE_DONE/FLUSH 中返回。

## 4. 最简调用流程（app）

```c
/* 启动 */
reader_settings_t settings;
bool loaded = false;
ESP_ERROR_CHECK(library_settings_load(&settings, &loaded));
if (!loaded) { /* 使用默认值，可记录/提示 */ }

library_service_config_t lcfg = { .books_dir = "/sdcard/books", .data_dir = "/littlefs/reader" };
library_service_t *library = NULL;
ESP_ERROR_CHECK(library_service_create(&lcfg, app_on_library_event, &app, &library));
ESP_ERROR_CHECK(library_service_scan(library, ++app.req_id));

/* app 收到 SCAN_DONE(OK)：复制快照到自己的书库状态，安排一次书库屏幕重绘 */
app.books_count = evt->data.scan.count;
if (app.books_count > LIBRARY_MAX_BOOKS) { /* 不应发生；事件已带 ESP_ERR_NO_MEM */ }
memcpy(app.books, evt->data.scan.books, app.books_count * sizeof(book_record_t));

/* 翻页完成、画布合成后：进度由 app 请求保存（防抖），不阻塞输入 */
library_service_save_progress(library, ++app.req_id, current_book.book_id, page_info.start);

/* 退出阅读/进入休眠：强制 flush，失败则不要静默断电 */
esp_err_t err = library_service_flush(library, pdMS_TO_TICKS(2000));
if (err != ESP_OK) { app_show_error(err); /* 按产品策略允许重试或取消休眠 */ }
```

`library_settings_load()` 的默认回退由函数自己填充 `out_settings`，app 无需先调用 `reader_settings_defaults()`；但删除设置/恢复默认时应调用 defaults + save_settings，并等待 WRITE_DONE。
