# 阅读服务 API：打开、翻页、重排与异步事件

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/reader/include/reader.h`。
> 相关设计：[design.md](../design.md) §4.7、§4.5、§4.11；相关需求：FR-READ-001–007、FR-DOC-001/003/006/007、FR-IMG-001–005、FR-FONT-001–004、FR-SET-001–003、FR-PROG-001、NFR-PERF-001、NFR-REL-003。
> 角色：`app` 是客户端；`reader_service` 在 reader 任务中运行，独占 document（TXT/EPUB）、image、font、layout 和 `page_job` 池。低层 [document.md](document.md)、[image.md](image.md)、[font.md](font.md)、[layout.md](layout.md) 的 API 由该服务内部调用，app 不直接调用它们。

## 1. 类型与所有权

```c
#include "document.h"
#include "font.h"
#include "layout.h"
#include "reader_types.h"
#include "storage.h"

typedef struct reader_service reader_service_t; /* 不透明；reader 任务句柄 */

typedef struct {
    const char *font_dir;  /* 借用：创建时复制，例如 "/sdcard/fonts"；不能为空 */
    const char *cache_dir; /* 借用：创建时复制，例如 "/littlefs/reader/index"；不能为空 */
} reader_service_config_t;

/* open 请求：path 只在本次调用期间借用，服务在返回前复制。 */
typedef struct {
    const char *path;            /* 绝对 VFS 路径，UTF-8 */
    book_id_t book_id;
    uint32_t content_version;
    doc_locator_t start_locator; /* DOC_LOCATOR_ZERO 表示第一页；否则恢复到的定位符 */
    reader_settings_t settings;  /* 见 reader_types.h；必须通过 reader_settings_validate() */
} reader_open_request_t;

typedef enum {
    READER_EVENT_PAGE_READY = 0,   /* 一页已可渲染；data.page.job 所有权转交 app */
    READER_EVENT_INDEX_PROGRESS,   /* 后台索引进度；没有 page job */
    READER_EVENT_FONT_LIST,        /* scan_fonts 完成；data.fonts 描述符仅在本次回调期间有效 */
    READER_EVENT_CLOSED,           /* close_book 完成；没有 page job */
    READER_EVENT_ERROR             /* 请求失败；没有 page job，data.error.error 为原因 */
} reader_event_type_t;

typedef struct {
    reader_event_type_t type;
    uint32_t request_id;           /* 原样回传调用时参数 */
    uint32_t generation;           /* 原样回传；app 用它与当前会话比较 */
    union {
        struct { page_job_t *job; } page;          /* app 接管，必须 page_job_release() */
        struct { uint32_t pages_known; bool complete; } index;
        struct {
            const font_face_descriptor_t *faces; /* 回调期间有效；app 必须复制，不可保存指针 */
            size_t count;                         /* 0..FONT_CATALOG_MAX_FACES；0=目录无有效字体 */
        } fonts;
        struct { esp_err_t error; } error;
    } data;
} reader_event_t;

/* 在 reader 任务上下文调用；不可阻塞等待 app 任务、不可在回调里调用 reader_service_*。 */
typedef void (*reader_event_cb_t)(const reader_event_t *event, void *user_ctx);
```

**所有权规则**：

- `PAGE_READY.data.page.job` 由回调转交给 `app`：app 可以立即 blit 到画布，或把它放入自己的事件结构（指针值转移）；最终必须且只能调用一次 `page_job_release(job)`。若 `generation` 已过期，app 仍必须 release，不能只丢弃事件结构。`reader_service_t` 不保留对该 job 的引用，直到 app 释放后槽才回到池。
- `FONT_LIST.data.fonts.faces` 指向 reader 任务内的只读目录快照，只在回调期间有效；app 必须在回调里复制自己需要的值（UI 字体列表只需 `face_id` + `display_name`，可加 `font_version`；完整 `path` 描述符归 reader 服务内部目录，不要求 app 保存），不能保留该指针。其他事件不含需要释放的堆对象；`request_id/generation` 回传，不要求服务校验全局唯一。
- `PAGE_READY` 的页信息通过 `page_job_get_info(job, &info)` 取得（start/next/has_prev/has_next/page_index/page_count/layout_key）。`INDEX_PROGRESS` 的 `pages_known` 是从 0 开始连续已知的页数；`complete=true` 表示已到文档 EOF。
- `reader_service_create` 成功后产生一个独立 reader 任务；`reader_service_destroy` 只有在没有在途请求、已经关闭书后才允许（否则 `ESP_ERR_READER_BUSY`），它会停止任务、释放索引/字体/page_job 等所有池和队列。

## 2. 服务创建与销毁

```c
/* 上下文：app 启动阶段（任务已创建前）或 reader 初始化。成功才写 *out_service。
 * 失败：ESP_ERR_INVALID_ARG（config/font_dir/cache_dir/callback 为空）、ESP_ERR_NO_MEM（池/队列分配失败）、
 *       其它初始化错误。font_dir/cache_dir 字符串按值复制。 */
esp_err_t reader_service_create(const reader_service_config_t *config,
                                reader_event_cb_t event_cb, void *user_ctx,
                                reader_service_t **out_service);

/* 停止 reader 任务并释放其所有池/队列/索引；不允许有在途请求或已打开的书，
 * 否则返回 ESP_ERR_READER_BUSY。上下文：app 关机/test；成功返回后句柄失效。 */
esp_err_t reader_service_destroy(reader_service_t *service);
```

服务创建时一次性分配内部/PSRAM 池（设计 §3.3：page_job 双槽 2×96 KiB、动态字体引擎 384 KiB、已栅格化字形缓存 256 KiB、图片/EPUB 缓冲等）；创建失败清理全部已分配资源，不留下任务在运行。`event_cb` 在自己的任务里执行，回调里不得再调用任何 `reader_service_*` API，也不得 `page_job_release()` 之外的服务操作；推荐的 app 回调仅把事件（含转移的 job 指针/字体描述符副本）投递到 app 事件队列。

## 3. 请求函数

所有请求函数都只从 **app 任务**调用，并在接受请求后立刻返回（异步结果通过 `event_cb`）。服务采用**单在途命令**：已有在处理的请求时新的请求立即返回 `ESP_ERR_READER_BUSY`，不会排队或替换旧请求；app 侧负责把连续翻页按键合并为最新目标页（FR-READ-004）。

```c
/* 重新扫描 reader_service_config_t.font_dir 下的 .ttf/.otf，完成后回调 READER_EVENT_FONT_LIST
 * （目录为空也成功回调 count=0；目录/IO 错误回调 READER_EVENT_ERROR）。
 * 供 app 在启动、进入设置、刷新 SD 后调用；不重开当前书/不改变当前 font_face_id。
 * 单在途；上下文：app task。 */
esp_err_t reader_service_scan_fonts(reader_service_t *service, uint32_t request_id,
                                    uint32_t generation);

/* 打开书并生成 start_locator 所在页。接受返回 ESP_OK；后续 PAGE_READY 或 ERROR。
 * 同步失败：参数非法 ESP_ERR_INVALID_ARG；已有在途请求 ESP_ERR_READER_BUSY；
 *           已有打开的书但未 close 也返回 ESP_ERR_READER_BUSY（app 应先 close 或等待）。
 * request->settings.font_face_id==0 表示自动选择目录首个有效字体；非 0 必须命中当前字体目录，
 * 否则异步 ERROR ESP_ERR_READER_NO_FONT。app 应先用 FONT_LIST 目录把保存的缺失字体回退为 0/首个。 */
esp_err_t reader_service_open(reader_service_t *service, uint32_t request_id,
                              uint32_t generation, const reader_open_request_t *request);

/* 下一页/上一页。成功接受后等待 PAGE_READY 或 ERROR；
 * 边界（首页再 prev / 末页再 next）通过 ERROR 事件返回 ESP_ERR_READER_OUT_OF_RANGE，
 * 不改变当前页/定位符。上下文：app task。 */
esp_err_t reader_service_next_page(reader_service_t *service, uint32_t request_id,
                                   uint32_t generation);
esp_err_t reader_service_prev_page(reader_service_t *service, uint32_t request_id,
                                   uint32_t generation);

/* 对当前书应用新设置：以当前页第一个可见字符的 start 为锚点重排，返回包含锚点的新页。
 * 成功接受后等待 PAGE_READY（新设置只在成功后生效）或 ERROR（旧页/旧设置保持有效）。
 * 新 layout_key 含更新后的 face_id/font_version、font_render_version、rules_version、image_render_version；
 * 字形按新字体/字号重新栅格化，图文重排，旧索引/页缓存失效。
 * 上下文：app task；无打开的书/在途请求返回 ESP_ERR_INVALID_STATE/ESP_ERR_READER_BUSY。 */
esp_err_t reader_service_apply_settings(reader_service_t *service, uint32_t request_id,
                                        uint32_t generation,
                                        const reader_settings_t *settings);

/* 关闭当前书并停止后台索引；成功后回调 READER_EVENT_CLOSED（携带该 request_id/generation）。
 * 无打开的书或已有在途请求返回 ESP_ERR_INVALID_STATE/ESP_ERR_READER_BUSY。 */
esp_err_t reader_service_close_book(reader_service_t *service, uint32_t request_id,
                                    uint32_t generation);
```

### 3.1 同步拒绝 vs 异步错误

| 情形 | 返回方式 | 结果 |
| --- | --- | --- |
| 空指针、非法 settings、不支持的参数组合 | 请求函数同步返回 `ESP_ERR_INVALID_ARG` | 请求未入队，无事件，当前会话不变 |
| 单在途冲突/已有打开书再次 open | 同步返回 `ESP_ERR_READER_BUSY` | 原请求继续执行，事件只对应最先接受的请求 |
| 没打开书却 next/prev/apply_settings/close | 同步返回 `ESP_ERR_INVALID_STATE` | 当前状态不变 |
| 打开/读取/字体/排版/索引失败 | 请求被接受，之后 `READER_EVENT_ERROR` | 错误码在 `data.error.error`；若发生在 open，不留下半开会话；若发生在 apply_settings，当前页/设置不变 |
| 翻到首/末页之外 | `READER_EVENT_ERROR`，`ESP_ERR_READER_OUT_OF_RANGE` | 当前页与保存的 start 不变，app 显示边界提示 |
| 旧 generation 的已接受请求 | 服务仍会按其生命周期执行并回调 | app 按 generation 丢弃（job 仍要 release）；服务不把旧结果写入 app 状态 |

处理错误时通知/保留旧状态的具体规则：`open` 失败 → 服务内部回到“无打开书”状态；`apply_settings` 失败 → 服务恢复旧字体/旧尺寸/旧索引并保持当前页可用；`next/prev` 失败 → 定位符不变；`close_book` 总会回调 CLOSED（释放成功）或 ERROR（内部清理失败）。实现不能因为一次字体文件损坏/目录为空就破坏当前有效会话。

## 4. 内部流程（服务实现约束）

- **scan_fonts**：`font_catalog_scan(font_dir, &new_catalog)` 完整扫描成功后替换服务内目录并回调 `READER_EVENT_FONT_LIST`（把描述符快照借用给回调；count 可为 0）；扫描/IO 失败保留旧目录并回调 ERROR。它不打开书、不改变设置或当前字体。
- **open**：校验 settings → 用字体目录解析字体（`font_face_id==0` 取首个有效描述符，否则 `font_catalog_find()`；未命中或目录为空 → `ESP_ERR_READER_NO_FONT`）→ `font_face_open(provider, &descriptor, font_size_px, &body)` 并按同字号取得内置回退面 → `doc_reader_open(path)`（`.txt`/`.epub`；EPUB 打开校验 ZIP/OPF/spine，加密/DRM → `ESP_ERR_READER_DRM`）→ 构造 `layout_key_inputs_t`（book_id/content_version、face_id/font_version/pixel_size、回退版本、`FONT_RENDER_VERSION`、`LAYOUT_RULES_VERSION`、`IMAGE_RENDER_VERSION` 等）→ `layout_key_compute()` → `paginator_create()` → `page_index_load(cache_dir, ...)`（坏缓存视为空索引）→ 从 `start_locator` 用 `paginator_build_page()` 生成页（按需解包 XHTML、解码/抖动图片、动态栅格化所需字形；缓存索引若已有页起点可用其总页数/页码）→ 回调 PAGE_READY，随后在命令队列空闲时增量构建索引（小时间片、优先交互请求，见设计 §4.6.3）。本服务不接受 PDF/MOBI/AZW3 等原生路径；这些输入须先由 PC 工具转为 EPUB。
- **next/prev**：优先使用当前页 `next` 定位符/已缓存索引的前一页起点；必要时后台补齐索引（不得阻塞过久，达到时间预算返回可用页）。翻页成功生成新 `page_job`（可能含 `layout_image_t` 图片放置项）；PAGE_READY 后服务记录新的当前页起点和页信息；下次 prev/next 以它为准。app 负责把 `page_job_info_t.start` 交给 library 保存进度；图片因空间不足移到下一页时 `next` 指向该图片块 locator，重试过程不视为错误。
- **apply_settings（含实时字体/字号/行距/页边距）**：保存当前页起点锚点 → 校验新设置 → 若 `font_face_id` 改变，从字体目录查新描述符；以新字号打开新正文字体面（`font_face_open(..., new_pixel_size)`）及同字号内置回退面 → 新 `layout_key`（含 face_id/font_version、`font_render_version`、`rules_version`、`image_render_version`）/`paginator` → 从锚点开始的索引安全起点重新分页（动态字形栅格化/缓存键切换、图片重新适配/抖动）并返回包含锚点的页。旧索引/页缓存因 `layout_key` 改变不会命中；旧页任务已发给 app 的仍由 app 管理，不得被服务提前回收。失败时关闭新打开的临时资源并继续使用旧会话（旧字体/字号/索引/缓存仍有效）；成功后释放旧会话资源（除已交出的 job）。
- **后台索引**：每个 `INDEX_PROGRESS` 事件携带 `pages_known` 与 `complete`；若缓存已经完整可用，打开后可直接以完整索引信息提供页数。构建时不得让交互 `next/prev` 的 P95 超出 NFR-PERF-001；队列中一有新的交互命令就中断/暂停索引切片。
- **close**：用 generation 作废旧请求；取消后台索引切片；在途请求若不能安全取消则等待其结束并丢弃结果后再释放会话；关闭正文字体面（provider/目录留待复用）；最后回调 CLOSED。之后可重新 open。
- **错误处理**：文档/字体/图片解码的致命错误按原值放入 ERROR 事件（图片解码失败例外：layout 捕获并以占位+alt 降级，见 [image.md](image.md)）；`ESP_ERR_READER_DRM` 仅用于加密/DRM EPUB；`ESP_ERR_NO_MEM` 例如 page_job 池用尽、缓冲超上限；不得无限重试或把部分页当成功返回。

## 5. 最小客户端流程（app 伪代码）

```c
static void on_reader_event(const reader_event_t *evt, void *ctx)
{
    /* 回调运行在 reader task。PAGE_READY 可转移 job 指针；其它事件复制值。 */
    if (evt->type == READER_EVENT_FONT_LIST) {
        /* faces 指针只在回调内有效：这里只复制 UI 需要的 id/显示名/版本到有界的 app 副本 */
        app_font_list_t list = { .count = evt->data.fonts.count };
        for (size_t i = 0; i < list.count; ++i) {
            list.items[i].face_id = evt->data.fonts.faces[i].face_id;
            list.items[i].font_version = evt->data.fonts.faces[i].font_version;
            copy_utf8_bounded(list.items[i].display_name, sizeof(list.items[i].display_name),
                              evt->data.fonts.faces[i].display_name);
        }
        app_queue_post_font_list(&g_app.queue, &list); /* 非阻塞/有界 */
        return;
    }
    app_event_t e = { .kind = APP_EVT_READER, .u.reader = *evt };
    if (!app_queue_post(&g_app.queue, &e) && evt->type == READER_EVENT_PAGE_READY) {
        page_job_release(evt->data.page.job); /* 投递失败也必须归还 job */
    }
}

/* app 发起打开（request_id 单调递增，generation 在切书时++） */
reader_open_request_t req = {
    .path = book->path, .book_id = book->book_id, .content_version = book->content_version,
    .start_locator = book->has_progress ? book->progress_locator : DOC_LOCATOR_ZERO,
    .settings = app.settings,
};
esp_err_t err = reader_service_open(app.reader, ++app.req_id, app.generation, &req);
if (err != ESP_OK) { app_show_error(err); }

/* app 收到 PAGE_READY（generation 匹配）后 */
page_job_t *job = evt->data.page.job;
page_job_info_t info;
ESP_ERROR_CHECK(page_job_get_info(job, &info));
app_draw_page_content(app.canvas, job); /* page_job_visit + page_job_visit_images → gfx_blit_mask(墨色) */
page_job_release(job);                 /* 字形/图片已写入画布，不再需要 job */
app_draw_footer(app.canvas, &info);
gfx_damage_mark_full(app.canvas);
display_present(app.display, app.canvas, DISPLAY_HINT_CONTENT, ++app.seq);

/* 过期事件 */
if (evt->generation != app.generation) {
    if (evt->type == READER_EVENT_PAGE_READY) page_job_release(evt->data.page.job);
    return;
}
```
