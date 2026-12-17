# ESP_INK API 文档入口与通用约定

> 状态：v1.2 **目标接口契约，尚未在代码中实现**。目标头文件路径为 `components/<模块>/include/*.h`。
> 目标平台：ESP32-S3-WROOM-1-N8R2；编译器：C11；基础错误类型：ESP-IDF `esp_err_t`。
> 相关文档：[需求文档](../requirements.md)、[设计文档](../design.md)。

## 1. API 分册索引

| 分册 | 头文件（目标路径） | 主要调用者 | 对应需求 |
| --- | --- | --- | --- |
| [platform.md](platform.md) | `bsp.h`、`input.h`、`storage.h`、`power.h` | `app`、display/reader/library 的初始化、驱动适配 | FR-INPUT、FR-PWR、FR-BOOT、NFR-MEM |
| [graphics.md](graphics.md) | `gfx.h` | `app`/UI 渲染、`display` 读取原生帧 | FR-UI、FR-DISP、FR-LAYOUT |
| [display.md](display.md) | `display.h` | `app` 提交画面；display 任务实现服务 | FR-DISP、FR-PWR |
| [document.md](document.md) | `document.h`、`doc_txt.h`、`doc_epub.h` | `reader`/metadata 探测任务及格式适配器实现者 | FR-DOC |
| [image.md](image.md) | `image.h` | `reader` 任务、`layout` 图片放置 | FR-IMG |
| [font.md](font.md) | `font.h` | `reader` 任务、动态字体目录/栅格化实现者 | FR-FONT |
| [layout.md](layout.md) | `layout.h` | `reader` 任务、`app` 渲染含文字/图片的 `page_job` | FR-LAYOUT、FR-IMG、FR-READ-002 |
| [reader.md](reader.md) | `reader.h` | `app` 作为客户端；reader 任务实现服务（含字体目录扫描/实时切换） | FR-READ、FR-SET、FR-PROG、FR-FONT |
| [library.md](library.md) | `library.h`、`reader_types.h` | `app` 客户端；library 任务实现扫描/持久化 | FR-LIB、FR-SET、FR-PROG |
| [app-ui.md](app-ui.md) | `app.h`、`ui.h` | 固件入口、屏幕实现者、app 路由 | FR-BOOT、FR-UI、FR-INPUT |

## 2. 通用错误约定

可失败操作统一用 `esp_err_t` 返回；不会失败的简单 getter/绘制操作按分册签名返回 `void` 或标量。ESP-IDF 标准错误直接复用，阅读器自定义错误定义在 `reader_errors.h`（不要在其他头里重复定义数值）：

| 错误码 | 含义 | 典型触发 |
| --- | --- | --- |
| `ESP_OK` | 成功 | — |
| `ESP_ERR_INVALID_ARG` | 参数为空/越界/非法组合 | 空指针、非法矩形、无效设置值 |
| `ESP_ERR_INVALID_STATE` | 当前生命周期状态不允许 | 在 PRESENT 在途时再次 PRESENT、已销毁的会话、无基线时的非法直接调用 |
| `ESP_ERR_INVALID_SIZE` | 调用者缓冲太小 | `doc_reader_next_block` 缓冲放不下一个 UTF-8 字符、字形位图缓冲不足 |
| `ESP_ERR_NO_MEM` | 固定池耗尽或内存分配失败 | 初始池分配失败、page_job 槽耗尽 |
| `ESP_ERR_NOT_FOUND` | 请求的对象/字形/书页不存在 | 字形面缺码点、页边界找不到、找不到资源 |
| `ESP_ERR_NOT_SUPPORTED` | 不支持的格式/编码/能力 | 非支持后缀/格式、未实现的图片编码、未实现的可选能力 |
| `ESP_ERR_TIMEOUT` | 等待超时 | 面板 BUSY、总线锁/刷新等待超时 |
| `ESP_ERR_READER_BUSY` | 队列满或有在途请求 | 单在途服务收到第二个请求、扫描进行中再次扫描 |
| `ESP_ERR_READER_CANCELLED` | 请求被新 generation / 关闭会话取消 | 旧请求结果被丢弃时 |
| `ESP_ERR_READER_IO` | 存储读写失败 | SD 拔卡/坏扇区/短读后无法继续 |
| `ESP_ERR_READER_FORMAT` | 文件结构损坏或版本/布局不合法 | 坏字体文件/SFNT 表、截断文档结构、非法索引 |
| `ESP_ERR_READER_ENCODING` | 文本编码不支持或字节非法 | 非法 UTF-8、UTF-16 TXT、无法按允许编码解码的文本 |
| `ESP_ERR_READER_DRM` | 文件含 DRM/加密，设备不处理也不绕过 | EPUB 加密条目、加密 `encryption.xml` |
| `ESP_ERR_READER_NO_FONT` | 找不到/无法加载当前正文字体 | 字体目录为空、所选字体文件缺失/损坏、face_id 不在字体目录 |
| `ESP_ERR_READER_OUT_OF_RANGE` | 请求超出首页/末页范围 | `reader_service_prev_page` 在首页、`next_page` 在末页 |

约定：函数失败时不保证修改输出参数（除文档明确“失败时保持原值”的字段外），调用者在成功后才读取 `out_*`；返回错误时由调用者负责归还其已拥有的缓冲/句柄，除非函数说明明确接管。

## 3. 类型、所有权与生命周期

- **句柄**是不透明指针类型（`typedef struct foo foo_t;`），由 `*_create`/`*_open`/`*_init` 产出，由明确的 `*_destroy`/`*_close`/`*_deinit` 释放。除特别说明外，**工厂失败不产生半初始化对象**，`out_*` 置 `NULL`。
- **借用（borrowed）**：标 `const` 的指针或说明为“回调期间有效”；调用者必须保证其在函数调用/回调期间有效，不能保存。
- **转移（moved）**：`display_present()` 成功接管 `gfx_canvas_t*`；`DISPLAY_DONE` 回调把同一画布归还给调用者后才能再次写它。`PAGE_READY.page.job` 由 `app` 接管（页内字形与 1-bit 图片均借自该 job），必须在合成完成后调用 `page_job_release()`。扫描快照指针只在回调期间有效，app 要复制自己需要的字段。
- **字符串**：输入路径/书名是 UTF-8、NUL 结尾的借用字符串，除非说明会复制；输出路径缓冲需由调用者提供并带容量。任何长度参数以字节为单位（UTF-8 字符串不以字符数计）。
- **回调**：除特别说明外，回调在服务任务上下文中执行，不能阻塞等待 app 任务，也不能递归销毁/重启该服务；回调内的指针只在回调期间有效。调用者应尽快把事件复制/转移到 app 的事件队列。
- **像素约定**：画布/驱动数据 `1=白、0=黑`；动态栅格化字形、图片/位图掩码 `1=墨、0=背景`。逻辑坐标 480×800（x 向右、y 向下、矩形半开）；原生帧 800×480、行优先、每行 100 B。坐标映射只在 `gfx` 内部实现。

### 公共基础类型（`reader_types.h`）

```c
#define BOOK_ID_SIZE 16
typedef struct { uint8_t bytes[BOOK_ID_SIZE]; } book_id_t;

#define READER_SETTINGS_VERSION 2u /* v1.2：font_face_id 改为动态字体目录 ID（0=自动） */
#define READER_SETTINGS_DEFAULT_FONT_FACE_ID 0u /* 0=自动选择字体目录中首个有效字体 */
typedef struct {
    uint32_t font_face_id;       /* 0=自动；否则为 font_catalog 的稳定 face_id */
    uint16_t font_size_px;       /* 18 / 22 / 26 / 30 */
    uint16_t line_spacing_pct;   /* 120..200，步进 10 */
    uint16_t margin_px;          /* 16 / 24 / 32 */
    uint16_t reserved;           /* 必须置 0 */
} reader_settings_t;
```

`reader_settings_defaults()`、`reader_settings_validate()` 由 `library.h` 提供；`book_id_t` 在 `library` 扫描时生成，阅读/进度共用。

## 4. 调用上下文与线程安全

| 标记 | 含义 |
| --- | --- |
| `app task` | 只能在 app 事件循环任务里调用（或 app 在初始化阶段、其他任务都未启动前） |
| `reader task` | 只能在 reader 服务的命令处理/回调上下文调用（服务内部或 reader 单元测试） |
| `library task` | 只能在 library 服务任务及其回调上下文调用 |
| `display task` | 只能在显示服务任务及其回调上下文调用 |
| `any task` | 线程安全，可在任意非 ISR 任务调用；不能在 ISR 中调用 |
| `init` | 在创建相关服务任务之前由 `app_run()` 调用一次 |

API 表和函数注释必须标出上下文。除 `any task` 外，**不保证线程安全**；跨任务访问只能通过服务 API/队列。

## 5. 内存池与预算引用

公共 API 不暴露 `malloc`/`free` 钩子；模块内部使用设计文档 §3.3 的固定池：

- 内部 SRAM：主画布 48,000 B、窗口 scratch 8,000 B、热字形/行缓存 16,000 B、文档热缓冲 8,000 B、状态/队列 16,000 B、任务栈 28,000 B（≤160 KiB 总预算）。
- PSRAM：页面 LRU 96,000 B（2 页）、page_job 双槽 196,608 B（2×96 KiB）、动态字体引擎池 393,216 B、已栅格化字形缓存 262,144 B、EPUB/图片/文档/索引缓冲 786,432 B、书库元数据 65,536 B、余量 35,072 B（≤1.75 MiB 总预算）。
- 池在启动时分配、归模块私有持有；`font_provider_get_glyph()`、`image_decode_fit()`、`doc_reader_next_block()` 等把数据写入**调用者提供的缓冲**；`page_job_t` 槽（字形、图片位图）的释放由 `page_job_release()` 完成。没有“返回内部可写全局缓冲”的 API。

## 6. 文档状态与实现约定

- 目前只有现有 `epd_gdey0426t82.h` 是真实代码；本目录全部为待实现契约。实现后在各分册头部标注源码路径和最终版本。
- 命名：`<模块>_<动作>_<对象>`；句柄 `*_t`；宏全大写；所有公共符号带模块前缀。现有 `epd_gdey0426t82_*` 名称保持不变。
- 每个新模块至少包含：公共头、错误码映射、不依赖 IDF 的纯逻辑（若适用）、fake、主机单元测试。禁止在 ISR 中调用任何此目录 API。
- 新增/变更 API 时同步更新对应需求 ID、设计章节和本索引的所有权/错误表。
